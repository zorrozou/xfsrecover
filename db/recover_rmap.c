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
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <fcntl.h>

/*
 * Walk the RMAP B+tree for one AG.
 */
static int
walk_rmap_tree(recovery_context_t *ctx, xfs_agnumber_t agno,
		xfs_agblock_t root, int nlevels, FILE *outfd)
{
	struct xfs_mount *mp = ctx->mp;
	struct xfs_btree_block *block;
	struct xfs_buf *bp;
	xfs_daddr_t daddr;
	int i, nrecs;
	uint64_t count = 0;

	if (root == 0 || nlevels == 0)
		return 0;

	daddr = XFS_AGB_TO_DADDR(mp, agno, root);
	bp = read_meta_buf(mp, daddr, XFS_FSS_TO_BB(mp, 1));
	if (!bp)
		return -1;

	block = bp->b_addr;

	if (be16_to_cpu(block->bb_level) == 0) {
		/* Leaf — decode rmap records */
		nrecs = be16_to_cpu(block->bb_numrecs);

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

			count++;
		}
	} else {
		/* Internal node — recurse into children */
		xfs_rmap_ptr_t *pp;

		nrecs = be16_to_cpu(block->bb_numrecs);
		pp = XFS_RMAP_PTR_ADDR(block, 1, nrecs);

		for (i = 0; i < nrecs; i++) {
			xfs_agblock_t child_blk;

			child_blk = be32_to_cpu(pp[i]);
			walk_rmap_tree(ctx, agno, child_blk,
					nlevels - 1, outfd);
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
	outfd = fopen(outpath, "w");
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

		if (root == 0 || nlevels == 0)
			continue;

		if (ctx->flags & RECOV_FLAG_VERBOSE)
			printf("  AG %u RMAP: root=%u levels=%d\n",
				agno, root, nlevels);

		n = walk_rmap_tree(ctx, agno, root, nlevels, outfd);
		if (n > 0) {
			total_records += n;
			if (ctx->flags & RECOV_FLAG_VERBOSE)
				printf("  C5: AG %u found %d rmap records\n",
					agno, n);
		}
	}

	fclose(outfd);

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
