/*
 * C5: RMAP reverse-mapping btree walk (Pass 4)
 *
 * V5 filesystems with the rmapbt feature maintain a reverse-mapping
 * btree per AG.  Each record maps a physical block to its owner
 * (inode or metadata type) and logical offset.
 *
 * This pass walks the rmapbt and provides attribution for recovered
 * data blocks, linking them back to their original inodes.
 */
#include "libxfs.h"
#include "recover.h"
#include "recover_util.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <fcntl.h>

/*
 * Walk the RMAP B+tree for one AG.
 * outfd: dump file (always written)
 * orphan_dispatch: when nonzero, for INODE-owner records the function reads
 *   the underlying physical block and runs it through process_free_block-style
 *   magic dispatch (recover_bmbt_process / recover_dir_process / etc.).
 *   This catches blocks that BNO Pass 3 missed because they're still marked
 *   "allocated" but their owner inode has been freed/reclaimed (corruption
 *   or freed-but-not-yet-rebalanced state).
 */
static int
walk_rmap_tree(recovery_context_t *ctx, xfs_agnumber_t agno,
		xfs_agblock_t root, int nlevels, FILE *outfd,
		int orphan_dispatch)
{
	struct xfs_mount *mp = ctx->mp;
	struct xfs_btree_block *block;
	struct xfs_buf *bp;
	xfs_daddr_t daddr;
	int i, nrecs;
	uint64_t count = 0;

	if (!btree_agbino_in_ag(mp, root) || nlevels == 0)
		return 0;
	/* B3b: a corrupt AGF nlevels could drive pathological recursion. */
	if (nlevels < 0 || nlevels > RECOV_BTREE_MAXLEVEL)
		return 0;

	daddr = XFS_AGB_TO_DADDR(mp, agno, root);
	bp = read_meta_buf(mp, daddr, mp->m_bsize);
	if (!bp)
		return -1;

	block = bp->b_addr;
	if (be32_to_cpu(block->bb_magic) != XFS_RMAP_CRC_MAGIC ||
	    be16_to_cpu(block->bb_level) != nlevels - 1 ||
	    !recover_short_btree_valid(ctx, block, agno)) {
		libxfs_putbuf(bp); return -1;
	}

	if (be16_to_cpu(block->bb_level) == 0) {
		/* Leaf — decode rmap records */
		nrecs = be16_to_cpu(block->bb_numrecs);
		nrecs = btree_clamp_numrecs(nrecs,
			xfs_rmapbt_maxrecs(mp->m_sb.sb_blocksize, 1));
		/* Deletions shift records left without clearing the tail:
		 * slots past numrecs keep stale mappings of deleted files. */
		recover_rmap_records(ctx, block, agno, nrecs,
			xfs_rmapbt_maxrecs(mp->m_sb.sb_blocksize, 1), EV_RMAP_SLACK);

		for (i = 0; i < nrecs; i++) {
			struct xfs_rmap_rec *rec;
			uint32_t startblock;
			uint32_t blockcount;
			uint64_t owner;
			uint64_t offset;
			uint64_t fileoff;
			int is_attr, is_bmbt, is_unwritten;
			const char *owner_type;

			rec = XFS_RMAP_REC_ADDR(block, i + 1);
			startblock = be32_to_cpu(rec->rm_startblock);
			blockcount = be32_to_cpu(rec->rm_blockcount);
			owner = be64_to_cpu(rec->rm_owner);
			offset = be64_to_cpu(rec->rm_offset);

			is_attr = XFS_RMAP_IS_ATTR_FORK(offset);
			is_bmbt = XFS_RMAP_IS_BMBT_BLOCK(offset);
			is_unwritten = !!(offset & XFS_RMAP_OFF_UNWRITTEN);
			fileoff = XFS_RMAP_OFF(offset);

			/* Classify owner */
			if (owner == 0 || owner == XFS_RMAP_OWN_NULL)
				owner_type = "NULL";
			else if (owner == XFS_RMAP_OWN_AG)
				owner_type = "AG";
			else if (owner == XFS_RMAP_OWN_INOBT)
				owner_type = "INOBT";
			else if (owner == XFS_RMAP_OWN_INODES)
				owner_type = "INODES";
			else if (owner == XFS_RMAP_OWN_REFC)
				owner_type = "REFC";
			else if (owner == XFS_RMAP_OWN_COW)
				owner_type = "COW";
			else if (XFS_RMAP_NON_INODE_OWNER(owner))
				owner_type = "META";
			else
				owner_type = "INODE";

			count++;
			/* Live files are intact; listing their millions of
			 * records would bury the evidence that matters. */
			if (!XFS_RMAP_NON_INODE_OWNER(owner) &&
			    recover_is_live(ctx, owner, NULL))
				continue;
			fprintf(outfd,
				"  AG %u [%u]: start=%u len=%u "
				"owner=%llu(%s) off=%llu "
				"flags=%s%s%s\n",
				agno, i,
				startblock, blockcount,
				(unsigned long long)owner, owner_type,
				(unsigned long long)fileoff,
				is_attr ? "ATTR " : "",
				is_bmbt ? "BMBT " : "",
				is_unwritten ? "UNWRITTEN " : "");

			/* D5: collect data-fork rmap owners (real inode, not
			 * BMBT metadata, not attr fork) for the consistency
			 * cross-check at output time. */
			if (!XFS_RMAP_NON_INODE_OWNER(owner) && owner != 0 &&
			    !is_bmbt && !is_attr)
				rmap_owner_record(ctx, (xfs_ino_t)owner);

			/* M3/C5: orphan dispatch — the BMBT bit on rm_offset
			 * means the physical block IS a BMBT block (not a
			 * data extent).  Hand it to recover_bmbt_process so
			 * its bb_owner attribution kicks in.  This catches
			 * BMBT blocks that BNO/AGFL Pass 3 missed (still
			 * marked allocated). */
			if (orphan_dispatch && is_bmbt && !XFS_RMAP_NON_INODE_OWNER(owner)) {
				int bsize = mp->m_sb.sb_blocksize;
				void *pbuf;
				xfs_daddr_t bdaddr;
				bdaddr = XFS_AGB_TO_DADDR(mp, agno, startblock);
				pbuf = malloc(bsize);
				if (pbuf) {
					ssize_t n = pread(ctx->device_fd, pbuf,
						bsize, (off_t)bdaddr * BBSIZE);
					if (n == bsize) {
						/* read_inode_chunk-style */
						uint32_t blk_magic =
							be32_to_cpu(*(uint32_t *)pbuf);
						if (blk_magic == XFS_BMAP_CRC_MAGIC ||
						    blk_magic == XFS_BMAP_MAGIC)
							recover_bmbt_process(ctx,
								(struct xfs_btree_block *)pbuf,
								agno, startblock);
					}
					free(pbuf);
				}
			}
		}
	} else {
		/* Internal node — recurse into children */
		xfs_rmap_ptr_t *pp;

		nrecs = be16_to_cpu(block->bb_numrecs);
		nrecs = btree_clamp_numrecs(nrecs,
			xfs_rmapbt_maxrecs(mp->m_sb.sb_blocksize, 0));
		pp = XFS_RMAP_PTR_ADDR(block, 1,
				xfs_rmapbt_maxrecs(mp->m_sb.sb_blocksize, 0));

		for (i = 0; i < nrecs; i++) {
			xfs_agblock_t child_blk;

			child_blk = be32_to_cpu(pp[i]);
			/* B2: skip corrupt child pointers. */
			if (!btree_agbino_in_ag(mp, child_blk))
				continue;
			walk_rmap_tree(ctx, agno, child_blk,
					nlevels - 1, outfd, orphan_dispatch);
		}
	}

	libxfs_putbuf(bp);
	return (int)count;
}

/* ─── Public entry ─── */

int
recover_rmap_walk(recovery_context_t *ctx)
{
	struct xfs_mount *mp = ctx->mp;
	xfs_agnumber_t agno;
	char outpath[4096];
	FILE *outfd = NULL;
	int total_records = 0;

	if (!(ctx->flags & RECOV_FLAG_HAS_RMAPBT))
		return 0;

	if (ctx->flags & RECOV_FLAG_VERBOSE)
		printf("Pass 4: walking RMAP btrees (C5)\n");

	/* Open output file */
	snprintf(outpath, sizeof(outpath), "%s/rmap_dump.txt",
		ctx->output_dir);
	outfd = recover_fopen_output(outpath);
	if (!outfd) {
		perror("fopen rmap_dump");
		return -1;
	}

	fprintf(outfd, "# RMAP Btree Dump\n");
	fprintf(outfd, "# device: %s\n", ctx->device_path);

	for (agno = 0; agno < mp->m_sb.sb_agcount; agno++) {
		xfs_agblock_t root;
		int nlevels;
		struct xfs_buf *agf_bp;
		struct xfs_agf *agf;
		xfs_daddr_t daddr;
		int n;

		root = ctx->ag_info[agno].rmap_root;

		daddr = XFS_AG_DADDR(mp, agno, XFS_AGF_DADDR(mp));
		agf_bp = read_meta_buf(mp, daddr, XFS_FSS_TO_BB(mp, 1));
		if (!agf_bp)
			continue;
		agf = XFS_BUF_TO_AGF(agf_bp);
		nlevels = be32_to_cpu(agf->agf_levels[XFS_BTNUM_RMAP]);
		libxfs_putbuf(agf_bp);

		if (!btree_agbino_in_ag(mp, root) || nlevels == 0)
			continue;

		if (ctx->flags & RECOV_FLAG_VERBOSE)
			printf("  AG %u RMAP: root=%u levels=%d\n",
				agno, root, nlevels);

		n = walk_rmap_tree(ctx, agno, root, nlevels, outfd,
			/* orphan_dispatch */ 1);
		if (n > 0) {
			total_records += n;
			if (ctx->flags & RECOV_FLAG_VERBOSE)
				printf("  C5: AG %u found %d rmap records\n",
					agno, n);
		}
	}

	recover_fclose_output(outfd);

	/* Register in manifest */
	{
		char relpath[512];
		snprintf(relpath, sizeof(relpath), "rmap_dump.txt");
		manifest_add_file(ctx, RECOV_TYPE_C7, 0,
			"rmap_dump", relpath, 0);
	}

	ctx->stats.chan[CHAN_C5] = total_records;

	if (ctx->flags & RECOV_FLAG_VERBOSE)
		printf("  C5: total rmap records: %d\n", total_records);

	return 0;
}
