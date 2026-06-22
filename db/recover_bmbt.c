/*
 * C2: Orphan BMBT block recovery
 *
 * BMBT (Block Map B+tree) blocks found in free space belong to
 * deleted files whose inodes are gone but extent map blocks remain.
 * We extract extent records and recover the data blocks they reference.
 */
#include "libxfs.h"
#include "recover.h"
#include "recover_util.h"
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>

static int process_bmbt_leaf(recovery_context_t *ctx,
			      struct xfs_btree_block *block,
			      xfs_agnumber_t agno,
			      xfs_agblock_t agbno,
			      xfs_ino_t owner_ino);
static int walk_bmbt_children(recovery_context_t *ctx,
			       struct xfs_btree_block *block,
			       xfs_agnumber_t agno, int level,
			       int depth,
			       xfs_ino_t owner_ino);

/* Write recovered data blocks from an extent record */
static int
recover_bmbt_extent(recovery_context_t *ctx,
		     xfs_bmbt_irec_t *irec,
		     xfs_agnumber_t agno,
		     xfs_agblock_t agbno,
		     int ext_seq,
		     xfs_ino_t owner_ino)
{
	struct xfs_mount *mp = ctx->mp;
	char outpath[4096];
	char *buf;
	int bsize = mp->m_sb.sb_blocksize;
	int outfd;
	uint64_t total;

	/* Output file name carries owner inode if known — that gives M3
	 * a much cleaner cross-reference than the old "bmb_<ag>_<agbno>" form. */
	if (owner_ino)
		snprintf(outpath, sizeof(outpath),
			"%s/files/bmb_ino%llu_ext%d.recovered",
			ctx->output_dir,
			(unsigned long long)owner_ino, ext_seq);
	else
		snprintf(outpath, sizeof(outpath),
			"%s/files/bmb_%u_%u_ext%d.recovered",
			ctx->output_dir, agno, agbno, ext_seq);

	outfd = open(outpath, O_CREAT | O_WRONLY | O_TRUNC | O_LARGEFILE, 0644);
	if (outfd < 0) {
		perror("open bmbt output");
		return -1;
	}

	buf = malloc(bsize);
	if (!buf) {
		close(outfd);
		return -1;
	}

	total = 0;
	for (uint64_t blk = 0; blk < irec->br_blockcount; blk++) {
		uint64_t dev_blk = irec->br_startblock + blk;
		ssize_t nread;

		if (lseek(ctx->device_fd, (off_t)dev_blk * bsize, SEEK_SET) < 0)
			break;

		nread = read(ctx->device_fd, buf, bsize);
		if (nread != bsize)
			break;

		ssize_t remaining = bsize;
		ssize_t written = 0;
		while (remaining > 0) {
			ssize_t nw = write(outfd, buf + written, remaining);
			if (nw < 0)
				break;
			written += nw;
			remaining -= nw;
		}
		total += bsize;
	}

	close(outfd);
	free(buf);

	ctx->stats.chan[CHAN_C2]++;
	ctx->stats.blocks_recovered += irec->br_blockcount;
	ctx->stats.bytes_recovered += total;
	ctx->stats.extents_recovered++;

	/* Register in unified manifest */
	{
		char relpath[512];
		char mname[256];
		if (owner_ino) {
			snprintf(relpath, sizeof(relpath),
				"files/bmb_ino%llu_ext%d.recovered",
				(unsigned long long)owner_ino, ext_seq);
			snprintf(mname, sizeof(mname),
				"bmb_ino%llu_ext%d",
				(unsigned long long)owner_ino, ext_seq);
		} else {
			snprintf(relpath, sizeof(relpath),
				"files/bmb_%u_%u_ext%d.recovered",
				agno, agbno, ext_seq);
			snprintf(mname, sizeof(mname),
				"bmb_%u_%u_ext%d",
				agno, agbno, ext_seq);
		}
		manifest_add_file(ctx, RECOV_TYPE_C2, owner_ino, mname, relpath, total);
	}

	if (ctx->flags & RECOV_FLAG_VERBOSE)
		printf("  C2: recovered ag=%u agbno=%u start=%llu len=%llu -> %s\n",
			agno, agbno,
			(unsigned long long)irec->br_startblock,
			(unsigned long long)irec->br_blockcount,
			outpath);

	return 0;
}

/* Process a BMBT leaf block — extract extent records.
 * owner_ino: inode that owns this BMBT block (from bb_u.l.bb_owner),
 *            0 if unknown. */
static int
process_bmbt_leaf(recovery_context_t *ctx,
		   struct xfs_btree_block *block,
		   xfs_agnumber_t agno,
		   xfs_agblock_t agbno,
		   xfs_ino_t owner_ino)
{
	struct xfs_mount *mp = ctx->mp;
	xfs_bmbt_rec_t *rec;
	int i, nrecs;
	static int ext_seq = 0;

	nrecs = be16_to_cpu(block->bb_numrecs);
	/* B3: a corrupt numrecs would index past the block's rec array. */
	nrecs = btree_clamp_numrecs(nrecs,
			xfs_bmbt_maxrecs(mp, mp->m_sb.sb_blocksize, 1));
	rec = XFS_BMBT_REC_ADDR(mp, block, 1);

	for (i = 0; i < nrecs; i++) {
		xfs_bmbt_irec_t irec;

		libxfs_bmbt_disk_get_all(&rec[i], &irec);

		if (irec.br_blockcount == 0)
			continue;

		/* M6 dedup: skip if region was already claimed by C1
		 * (the inode whose BMBT this is may have been picked up
		 * by Pass 2). */
		if (!recover_claim_extent(ctx, irec.br_startblock,
					   irec.br_blockcount, owner_ino)) {
			if (ctx->flags & RECOV_FLAG_VERBOSE)
				printf("  C2: skip (already claimed) "
					"start=%llu len=%llu\n",
					(unsigned long long)irec.br_startblock,
					(unsigned long long)irec.br_blockcount);
			continue;
		}

		recover_bmbt_extent(ctx, &irec, agno, agbno,
			ext_seq++, owner_ino);
	}

	return 0;
}

/* Walk BMBT internal nodes recursively.
 * B3: depth guards the stack against corrupt/cyclic pointers — even if a
 * child pointer loops back, depth bottoms out at 0 long before the C stack
 * is exhausted.  nrecs is clamped to the block's ptr capacity. */
static int
walk_bmbt_children(recovery_context_t *ctx,
		    struct xfs_btree_block *block,
		    xfs_agnumber_t agno,
		    int level,
		    int depth,
		    xfs_ino_t owner_ino)
{
	struct xfs_mount *mp = ctx->mp;
	xfs_bmbt_ptr_t *pp;
	int i, nrecs;

	if (depth > RECOV_BTREE_MAXLEVEL)
		return 0;

	nrecs = be16_to_cpu(block->bb_numrecs);
	nrecs = btree_clamp_numrecs(nrecs,
			xfs_bmbt_maxrecs(mp, mp->m_sb.sb_blocksize, 0));
	pp = XFS_BMBT_PTR_ADDR(mp, block, 1,
			xfs_bmbt_maxrecs(mp, mp->m_sb.sb_blocksize, 0));

	for (i = 0; i < nrecs; i++) {
		struct xfs_buf *bp;
		xfs_fsblock_t fsbno;
		xfs_daddr_t daddr;

		fsbno = be64_to_cpu(pp[i]);
		/* B2: skip corrupt child pointers. */
		if (!btree_fsbno_valid(mp, fsbno))
			continue;
		daddr = XFS_FSB_TO_DADDR(mp, fsbno);

		bp = read_meta_buf(mp, daddr, mp->m_bsize);
		if (!bp)
			continue;

		struct xfs_btree_block *child = bp->b_addr;
		if (level == 1) {
			process_bmbt_leaf(ctx, child, agno, 0, owner_ino);
		} else {
			walk_bmbt_children(ctx, child, agno, level - 1,
				depth + 1, owner_ino);
		}
		libxfs_putbuf(bp);
	}

	return 0;
}

/* ─── Public entry point ─── */

int
recover_bmbt_process(recovery_context_t *ctx,
		      struct xfs_btree_block *block,
		      xfs_agnumber_t agno,
		      xfs_agblock_t agbno)
{
	(void)ctx->mp;
	uint32_t magic;
	int level;
	xfs_ino_t owner_ino = 0;

	magic = be32_to_cpu(block->bb_magic);
	if (magic != XFS_BMAP_CRC_MAGIC && magic != XFS_BMAP_MAGIC)
		return 0;

	level = be16_to_cpu(block->bb_level);
	/* B3: a corrupt bb_level could drive pathological recursion.  Real
	 * BMBTs are a few levels deep; anything past the cap is corruption. */
	if (level < 0 || level > RECOV_BTREE_MAXLEVEL)
		return 0;

	/* M3/C1: V5 BMBT blocks self-identify the owning inode in their
	 * long-form header (bb_u.l.bb_owner).  This lets the recovered
	 * extents be cross-referenced to a specific inode without
	 * Correlator guessing. */
	if (magic == XFS_BMAP_CRC_MAGIC)
		owner_ino = be64_to_cpu(block->bb_u.l.bb_owner);

	if (ctx->flags & RECOV_FLAG_VERBOSE)
		printf("  C2: BMBT block at ag=%u agbno=%u level=%d "
			"numrecs=%u owner=%llu\n",
			agno, agbno, level,
			be16_to_cpu(block->bb_numrecs),
			(unsigned long long)owner_ino);

	if (level == 0) {
		process_bmbt_leaf(ctx, block, agno, agbno, owner_ino);
	} else {
		walk_bmbt_children(ctx, block, agno, level, 0, owner_ino);
	}

	return 0;
}
