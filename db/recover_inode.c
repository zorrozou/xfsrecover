/*
 * C1: Inode-based recovery
 *
 * Multi-tier deletion classification:
 *   DEL_UNLINKED  — on per-AG unlinked list (almost certainly deleted)
 *   DEL_HIGH      — di_nlink == 0 && di_mode != 0
 *   DEL_MEDIUM    — di_mode == 0 but still has extent info
 *   DEL_LOW       — di_atime zero on noatime filesystem
 *   DEL_NONE      — appears to be live, skip
 *
 * For deleted inodes, extracts extent maps and recovers data blocks
 * to the output directory.
 */
#include "libxfs.h"
#include "recover.h"
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/stat.h>

/* ─── Deletion classification ─── */

static int
classify_inode(struct xfs_dinode *dip)
{
	uint16_t di_mode = be16_to_cpu(dip->di_mode);
	uint64_t di_nlink = be32_to_cpu(dip->di_nlink);
	uint32_t di_nextents = be32_to_cpu(dip->di_nextents);

	/*
	 * Multi-tier approach:
	 * 1. Check unlinked list first — strongest signal
	 * 2. nlink == 0 but mode is set — file was unlinked
	 * 3. mode == 0 but extents remain — inode freed, data orphaned
	 * 4. atime zero — weak signal (noatime mount)
	 */

	/* Tier 1: On unlinked list — almost certainly deleted */
	if (dip->di_next_unlinked != 0 &&
	    be32_to_cpu(dip->di_next_unlinked) != ((xfs_agino_t)-1))
		return DEL_UNLINKED;

	/* Tier 2: di_nlink == 0, di_mode != 0 — unlinked */
	if (di_nlink == 0 && di_mode != 0)
		return DEL_HIGH;

	/* Tier 3: di_mode == 0 but extents remain — orphaned data */
	if (di_mode == 0 && di_nextents > 0)
		return DEL_MEDIUM;

	/* Tier 4: atime zero — weak signal */
	if (dip->di_atime.t_sec == 0 || dip->di_atime.t_nsec == 0)
		return DEL_LOW;

	return DEL_NONE;
}

/* ─── Extent walking (EXTENTS format) ─── */

/*
 * Walk inline extent list (XFS_DINODE_FMT_EXTENTS).
 * Extents are stored in di_u.di_bmbt starting at di_u offset.
 */
static int
walk_extents_inline(recovery_context_t *ctx,
		    recovered_inode_t *ri,
		    struct xfs_dinode *dip)
{
	struct xfs_mount *mp = ctx->mp;
	xfs_bmbt_rec_t *rec;
	int i, nrecs;

	nrecs = ri->nextents;
	if (nrecs > XFS_DFORK_MAXEXT(dip, mp, XFS_DATA_FORK))
		nrecs = XFS_DFORK_MAXEXT(dip, mp, XFS_DATA_FORK);

	if (nrecs <= 0)
		return 0;

	ri->extents = calloc(nrecs, sizeof(*ri->extents));
	if (!ri->extents)
		return -1;

	rec = (xfs_bmbt_rec_t *)XFS_DFORK_PTR(dip, XFS_DATA_FORK);

	for (i = 0; i < nrecs; i++) {
		xfs_bmbt_irec_t irec;

		libxfs_bmbt_disk_get_all(&rec[i], &irec);

		ri->extents[i].startoff = irec.br_startoff;
		ri->extents[i].startblock = irec.br_startblock;
		ri->extents[i].blockcount = irec.br_blockcount;
		ri->extents[i].flag = irec.br_state;
		ri->n_extents++;
	}

	return 0;
}

/*
 * Walk extent B+tree (XFS_DINODE_FMT_BTREE).
 * Root is in di_u.di_bmbt.
 */
static int
walk_extents_btree_block(recovery_context_t *ctx,
			 recovered_inode_t *ri,
			 struct xfs_btree_block *block,
			 int level);

static int
walk_extents_btree(recovery_context_t *ctx,
		   recovered_inode_t *ri,
		   struct xfs_dinode *dip)
{
	struct xfs_mount *mp = ctx->mp;
	struct xfs_bmdr_block *root;
	struct xfs_buf *bp;
	xfs_fsblock_t fsbno;

	root = (struct xfs_bmdr_block *)XFS_DFORK_PTR(dip, XFS_DATA_FORK);

	/* Read the first btree block */
	if (be16_to_cpu(root->bb_level) == 0) {
		/* Root is a leaf — extents are embedded after root header */
		xfs_bmbt_rec_t *rec;
		int i, nrecs;

		nrecs = be16_to_cpu(root->bb_numrecs);
		rec = (xfs_bmbt_rec_t *)((char *)root + sizeof(*root));

		ri->extents = calloc(nrecs, sizeof(*ri->extents));
		if (!ri->extents)
			return -1;

		for (i = 0; i < nrecs; i++) {
			xfs_bmbt_irec_t irec;

			/* Convert bmdr (disk format in inode) to bmbt rec */
			{
				struct xfs_bmbt_rec tmp;
				memcpy(&tmp, &rec[i], sizeof(tmp));
				libxfs_bmbt_disk_get_all(&tmp, &irec);
			}

			ri->extents[i].startoff = irec.br_startoff;
			ri->extents[i].startblock = irec.br_startblock;
			ri->extents[i].blockcount = irec.br_blockcount;
			ri->extents[i].flag = irec.br_state;
			ri->n_extents++;
		}
		return 0;
	}

	/* Root is internal node — read children */
	{
		xfs_bmbt_ptr_t *pp;
		int i, nrecs;

		nrecs = be16_to_cpu(root->bb_numrecs);
		pp = (xfs_bmbt_ptr_t *)((char *)root + sizeof(*root) +
			nrecs * sizeof(xfs_bmbt_key_t));

		for (i = 0; i < nrecs; i++) {
			fsbno = be64_to_cpu(pp[i]);

			bp = read_meta_buf(mp,
				XFS_FSB_TO_DADDR(mp, fsbno),
				mp->m_bsize >> BBSHIFT);
			if (!bp)
				continue;

			walk_extents_btree_block(ctx, ri,
				(struct xfs_btree_block *)bp->b_addr,
				be16_to_cpu(root->bb_level) - 1);
			libxfs_putbuf(bp);
		}
	}

	return 0;
}

static int
walk_extents_btree_block(recovery_context_t *ctx,
			 recovered_inode_t *ri,
			 struct xfs_btree_block *block,
			 int level)
{
	struct xfs_mount *mp = ctx->mp;

	if (level == 0) {
		/* Leaf — collect extent records */
		xfs_bmbt_rec_t *rec;
		int i, nrecs;

		nrecs = be16_to_cpu(block->bb_numrecs);
		rec = XFS_BMBT_REC_ADDR(mp, block, 1);

		/* Grow extent array */
		ri->extents = realloc(ri->extents,
			(ri->n_extents + nrecs) * sizeof(*ri->extents));
		if (!ri->extents)
			return -1;

		for (i = 0; i < nrecs; i++) {
			xfs_bmbt_irec_t irec;

			libxfs_bmbt_disk_get_all(&rec[i], &irec);

			ri->extents[ri->n_extents].startoff = irec.br_startoff;
			ri->extents[ri->n_extents].startblock = irec.br_startblock;
			ri->extents[ri->n_extents].blockcount = irec.br_blockcount;
			ri->extents[ri->n_extents].flag = irec.br_state;
			ri->n_extents++;
		}
	} else {
		/* Internal — recurse */
		xfs_bmbt_ptr_t *pp;
		int i, nrecs;

		nrecs = be16_to_cpu(block->bb_numrecs);
		pp = XFS_BMBT_PTR_ADDR(mp, block, 1,
			xfs_bmbt_maxrecs(mp, mp->m_bsize, 0));

		for (i = 0; i < nrecs; i++) {
			struct xfs_buf *bp;
			xfs_fsblock_t fsbno;
			xfs_daddr_t daddr;

			fsbno = be64_to_cpu(pp[i]);
			daddr = XFS_FSB_TO_DADDR(mp, fsbno);

			bp = read_meta_buf(mp, daddr, mp->m_bsize >> BBSHIFT);
			if (!bp)
				continue;

			walk_extents_btree_block(ctx, ri,
				(struct xfs_btree_block *)bp->b_addr,
				level - 1);
			libxfs_putbuf(bp);
		}
	}

	return 0;
}

/* ─── Public API ─── */

int
recover_inode_process(recovery_context_t *ctx,
		      struct xfs_dinode *dip,
		      xfs_ino_t ino,
		      xfs_agnumber_t agno,
		      uint32_t ag_offset,
		      uint32_t inode_index)
{
	recovered_inode_t *ri;
	int tier;
	uint16_t di_mode = be16_to_cpu(dip->di_mode);
	uint8_t di_fmt = dip->di_format;

	tier = classify_inode(dip);
	if (tier == DEL_NONE)
		return 0;

	ri = calloc(1, sizeof(*ri));
	if (!ri)
		return -1;

	ri->ino = ino;
	ri->agno = agno;
	ri->ag_offset = ag_offset;
	ri->inode_index = inode_index;
	ri->di_mode = di_mode;
	ri->di_size = be64_to_cpu(dip->di_size);
	ri->del_tier = tier;
	ri->fmt = di_fmt;
	ri->nextents = be32_to_cpu(dip->di_nextents);

	ctx->stats.inodes_deleted++;

	switch (tier) {
	case DEL_UNLINKED:
	case DEL_HIGH:
		ctx->stats.inodes_high_conf++;
		break;
	}

	if (ctx->flags & RECOV_FLAG_VERBOSE)
		printf("  C1: ino=%lu ag=%u off=%u idx=%u "
			"tier=%s mode=0%o size=%lu nextents=%d fmt=%d\n",
			(unsigned long)ino, agno, ag_offset, inode_index,
			del_tier_name(tier),
			(unsigned)di_mode,
			(unsigned long)ri->di_size,
			ri->nextents, di_fmt);

	/* Handle different data formats */
	switch (di_fmt) {
	case XFS_DINODE_FMT_EXTENTS:
		if (ri->nextents > 0) {
			walk_extents_inline(ctx, ri, dip);
			ctx->stats.inodes_recovered++;
			ctx->stats.chan[CHAN_C1]++;
		}
		break;

	case XFS_DINODE_FMT_BTREE:
		if (ri->nextents > 0) {
			walk_extents_btree(ctx, ri, dip);
			ctx->stats.inodes_recovered++;
			ctx->stats.chan[CHAN_C1]++;
		}
		break;

	case XFS_DINODE_FMT_LOCAL:
		/* Inline data — will be written separately */
		recover_inode_local(ctx, ri, dip);
		ctx->stats.inodes_recovered++;
		ctx->stats.chan[CHAN_C1]++;
		break;

	default:
		/* DEV format or unknown — nothing to recover */
		break;
	}

	ctx->stats.extents_recovered += ri->n_extents;

	/* Output to recovery file */
	recover_output_inode(ctx, ri);

	/* Cleanup */
	free(ri->extents);
	free(ri->local_data);
	free(ri->name);
	free(ri);

	return 0;
}

int
recover_inode_walk_extents(recovery_context_t *ctx,
			   recovered_inode_t *ri,
			   struct xfs_dinode *dip)
{
	/* Stub — extent walking is done inline in recover_inode_process */
	(void)ctx; (void)ri; (void)dip;
	return 0;
}

int
recover_inode_local(recovery_context_t *ctx,
		    recovered_inode_t *ri,
		    struct xfs_dinode *dip)
{
	struct xfs_mount *mp = ctx->mp;
	int fork_size;

	fork_size = XFS_DFORK_SIZE(dip, mp, XFS_DATA_FORK);
	if (fork_size <= 0)
		return 0;

	ri->local_data = malloc(fork_size);
	if (!ri->local_data)
		return -1;

	memcpy(ri->local_data, XFS_DFORK_PTR(dip, XFS_DATA_FORK), fork_size);
	ri->local_len = fork_size;

	return 0;
}
