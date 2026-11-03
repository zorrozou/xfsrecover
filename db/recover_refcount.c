/*
 * M7/D2 — Refcount btree walk and reflink-aware output
 *
 * V5 filesystems with the reflink feature maintain a refcount btree
 * per AG.  Each record maps a contiguous range of physical blocks to
 * the number of inodes that reference it (refcount).  Records with
 * rc_startblock & XFS_REFC_COW_START describe COW staging extents
 * (data written under copy-on-write but not yet committed to any
 * inode's bmap).
 *
 * This pass walks the refcountbt and emits two artifacts:
 *   1. RECOVER/refcount_dump.txt — summary of (ag, start, len, refcount, kind)
 *   2. RECOVER/cow_blocks/cow_<ag>_<start>_<len>.bin — raw bytes of any
 *      CoW staging extent.  These are user data partially written and
 *      not yet visible through any inode's extent map; recovering them
 *      is otherwise impossible because they're not in any inode and
 *      are excluded from the BNO free tree.
 */
#include "libxfs.h"
#include "recover.h"
#include "recover_util.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <fcntl.h>

#ifndef XFS_REFC_CRC_MAGIC
#define XFS_REFC_CRC_MAGIC 0x52334643  /* 'R3FC' */
#endif
#ifndef XFS_REFC_COW_START
#define XFS_REFC_COW_START ((xfs_agblock_t)(1U << 31))
#endif

static int dump_cow_extent(recovery_context_t *ctx,
			    xfs_agnumber_t agno,
			    xfs_agblock_t agbno,
			    uint32_t blockcount);

static int
walk_refcount_tree(recovery_context_t *ctx, xfs_agnumber_t agno,
		   xfs_agblock_t root, int nlevels, FILE *outfd)
{
	struct xfs_mount *mp = ctx->mp;
	struct xfs_btree_block *block;
	struct xfs_buf *bp;
	xfs_daddr_t daddr;
	int i, nrecs;
	int total = 0;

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
	if (be32_to_cpu(block->bb_magic) != XFS_REFC_CRC_MAGIC ||
	    be16_to_cpu(block->bb_level) != nlevels - 1 ||
	    !recover_short_btree_valid(ctx, block, agno)) {
		libxfs_putbuf(bp); return -1;
	}

	if (be16_to_cpu(block->bb_level) == 0) {
		/* Leaf — decode refcount records */
		nrecs = be16_to_cpu(block->bb_numrecs);
		nrecs = btree_clamp_numrecs(nrecs,
			xfs_refcountbt_maxrecs(mp->m_sb.sb_blocksize, true));
		for (i = 0; i < nrecs; i++) {
			struct xfs_refcount_rec *rec;
			uint32_t startblock_raw;
			xfs_agblock_t startblock;
			uint32_t blockcount, refcount;
			int is_cow;

			rec = XFS_REFCOUNT_REC_ADDR(block, i + 1);
			startblock_raw = be32_to_cpu(rec->rc_startblock);
			blockcount     = be32_to_cpu(rec->rc_blockcount);
			refcount       = be32_to_cpu(rec->rc_refcount);

			is_cow     = !!(startblock_raw & XFS_REFC_COW_START);
			startblock = startblock_raw & ~XFS_REFC_COW_START;

			fprintf(outfd,
				"  AG %u [%u]: start=%u len=%u refcount=%u %s\n",
				agno, i,
				startblock, blockcount, refcount,
				is_cow ? "[COW]" : "");
			total++;

			/* M7/E3 — dump CoW staging extent contents.
			 * These are user data that's been written but not
			 * yet exposed through any inode (mid-CoW).  Save
			 * the raw bytes for forensic recovery. */
			if (is_cow && blockcount > 0)
				dump_cow_extent(ctx, agno, startblock, blockcount);
		}
	} else {
		/* Internal node — recurse */
		xfs_refcount_ptr_t *pp;
		int max;
		nrecs = be16_to_cpu(block->bb_numrecs);
		max = xfs_refcountbt_maxrecs(mp->m_sb.sb_blocksize, false);
		nrecs = btree_clamp_numrecs(nrecs, max);
		pp = XFS_REFCOUNT_PTR_ADDR(block, 1, max);
		for (i = 0; i < nrecs; i++) {
			xfs_agblock_t child = be32_to_cpu(pp[i]);
			/* B2: skip corrupt child pointers. */
			if (!btree_agbino_in_ag(mp, child))
				continue;
			total += walk_refcount_tree(ctx, agno, child,
				nlevels - 1, outfd);
		}
	}

	libxfs_putbuf(bp);
	return total;
}

static int
dump_cow_extent(recovery_context_t *ctx, xfs_agnumber_t agno,
		xfs_agblock_t agbno, uint32_t blockcount)
{
	struct xfs_mount *mp = ctx->mp;
	int bsize = mp->m_sb.sb_blocksize;
	char outpath[4096];
	char relpath[512];
	int outfd;
	void *buf;
	uint64_t total_bytes = 0;
	uint64_t cap, linear;
	if (recover_quota_exceeded(ctx) ||
	    !recover_extent_device_block(mp, XFS_AGB_TO_FSB(mp, agno, agbno),
		blockcount, 0, &linear)) return 0;

	/* Cap CoW dump per extent at 64 MB to avoid pathological cases. */
	cap = blockcount;
	if (cap > (uint64_t)(64ULL * 1024 * 1024 / bsize))
		cap = 64ULL * 1024 * 1024 / bsize;

	snprintf(outpath, sizeof(outpath),
		"%s/cow_blocks/cow_%u_%u_%u.bin",
		ctx->output_dir, agno, agbno, blockcount);
	snprintf(relpath, sizeof(relpath),
		"cow_blocks/cow_%u_%u_%u.bin",
		agno, agbno, blockcount);

	/* Ensure dir exists */
	{
		char d[4096];
		snprintf(d, sizeof(d), "%s/cow_blocks", ctx->output_dir);
		mkdir(d, 0755);
	}

	outfd = recover_open_output(outpath, 0644);
	if (outfd < 0) {
		perror("open cow output");
		return -1;
	}

	buf = malloc(bsize);
	if (!buf) {
		close(outfd);
		return -1;
	}

	for (uint64_t b = 0; b < cap; b++) {
		off_t off = (off_t)(((uint64_t)agno * mp->m_sb.sb_agblocks)
			+ agbno + b) * bsize;
		ssize_t got = pread(ctx->device_fd, buf, bsize, off);
		if (got != bsize) break;
		size_t want = bsize;
		if (ctx->max_output_bytes) {
			uint64_t left = ctx->max_output_bytes - ctx->stats.bytes_recovered - total_bytes;
			if (!left) break;
			want = min((uint64_t)want, left);
		}
		if (write_all(outfd, buf, want) < 0) break;
		total_bytes += want;
	}

	close(outfd);
	free(buf);

	manifest_add_file(ctx, RECOV_TYPE_C7, 0, "cow_extent",
		relpath, total_bytes);
	if (ctx->file_tail) ctx->file_tail->partial = total_bytes < (uint64_t)blockcount * bsize;
	ctx->stats.bytes_recovered += total_bytes;

	if (ctx->flags & RECOV_FLAG_VERBOSE)
		printf("  E3: dumped CoW extent ag=%u agbno=%u len=%u (%llu bytes)\n",
			agno, agbno, blockcount,
			(unsigned long long)total_bytes);
	return 0;
}

int
recover_refcount_walk(recovery_context_t *ctx)
{
	struct xfs_mount *mp = ctx->mp;
	xfs_agnumber_t agno;
	char outpath[4096];
	FILE *outfd = NULL;
	int total = 0;

	if (!(ctx->flags & RECOV_FLAG_HAS_REFLINK))
		return 0;

	if (ctx->flags & RECOV_FLAG_VERBOSE)
		printf("Pass 4.5: walking refcount btrees (D2/E3)\n");

	snprintf(outpath, sizeof(outpath), "%s/refcount_dump.txt",
		ctx->output_dir);
	outfd = recover_fopen_output(outpath);
	if (!outfd) {
		perror("fopen refcount_dump");
		return -1;
	}

	fprintf(outfd, "# Refcount Btree Dump\n");
	fprintf(outfd, "# device: %s\n", ctx->device_path);
	fprintf(outfd, "# columns: AG [idx] start=N len=N refcount=N [COW]\n\n");

	for (agno = 0; agno < mp->m_sb.sb_agcount; agno++) {
		xfs_agblock_t root = ctx->ag_info[agno].refc_root;
		int nlevels = ctx->ag_info[agno].refc_levels;
		int n;

		if (!btree_agbino_in_ag(mp, root) || nlevels == 0)
			continue;
		if (ctx->flags & RECOV_FLAG_VERBOSE)
			printf("  AG %u REFC: root=%u levels=%d\n",
				agno, root, nlevels);
		n = walk_refcount_tree(ctx, agno, root, nlevels, outfd);
		if (n > 0) total += n;
	}

	recover_fclose_output(outfd);

	{
		char relpath[512];
		snprintf(relpath, sizeof(relpath), "refcount_dump.txt");
		manifest_add_file(ctx, RECOV_TYPE_C7, 0,
			"refcount_dump", relpath, 0);
	}

	if (ctx->flags & RECOV_FLAG_VERBOSE)
		printf("  D2: total refcount records: %d\n", total);

	return 0;
}
