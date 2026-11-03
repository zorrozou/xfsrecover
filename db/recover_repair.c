/*
 * M9/G1 — Reconstruct BMBT extent maps from RMAP records.
 *
 * Inspired by fs/xfs/scrub/bmap_repair.c.  When an inode core is gone
 * (zeroed by xfs_inode_uninit, or physically damaged) but the rmapbt
 * still carries (block, owner=ino, offset) tuples, we can rebuild
 * the file's extent map by:
 *   1. Walking the rmapbt across every AG, collecting all records
 *      whose owner is a regular inode (not a special metadata owner).
 *   2. Grouping by owner ino.
 *   3. For each ino, sorting the records by file offset (XFS_RMAP_OFF).
 *   4. Stitching them into a recovered_inode_t and pushing it through
 *      the standard recover_output_inode path so the data blocks get
 *      copied out exactly the same way as a Pass-2 inode discovery.
 *
 * Skips inos that have already been processed (Pass 2 inobt walk or
 * journal injection) — those have authoritative metadata.  This pass
 * is the last-resort backstop for inodes the upstream channels missed.
 *
 * Bounds:
 *  - Only inode-owner records are considered (owner != negative
 *    metadata sentinels).
 *  - Records flagged as BMBT block owners (rm_offset & BMBT_BLOCK)
 *    or attr-fork (rm_offset & ATTR_FORK) are skipped — those are
 *    metadata segments, not data extents.
 *  - We don't have the original di_size, so output is truncated to the
 *    maximum logical extent end × bsize.  Better to output a
 *    block-aligned superset than to lose tail bytes.
 *  - Anti-OOM: cap collected records per ino at 65536; cap unique
 *    inos at 65536.  Beyond either limit a warning is logged.
 */
#include "libxfs.h"
#include "recover.h"
#include "recover_util.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#define MAX_RMAP_PER_INO   65536
#define MAX_RMAP_INOS      65536

struct rmap_seg {
	uint64_t        startblock;     /* fsblock-style: agno-prefixed */
	uint32_t        blockcount;
	uint64_t        fileoff;        /* file logical offset (blocks) */
	uint32_t        flags;          /* unwritten etc. */
};

struct rmap_owner_bucket {
	xfs_ino_t       ino;
	int             nseg;
	int             incomplete;
	int             cap;
	struct rmap_seg *segs;
};

/* Single recovery invocation; fixed-size index bounds memory and avoids an
 * O(owners * records) linear search on large filesystems. */
static uint32_t owner_index[MAX_RMAP_INOS * 2];
static size_t collected_segments;
#define MAX_RMAP_SEGMENTS (4U * 1024 * 1024)

static int
seg_cmp(const void *a, const void *b)
{
	const struct rmap_seg *sa = a;
	const struct rmap_seg *sb = b;
	if (sa->fileoff < sb->fileoff) return -1;
	if (sa->fileoff > sb->fileoff) return  1;
	return 0;
}

static struct rmap_owner_bucket *
find_or_add_owner(struct rmap_owner_bucket *buckets, int *n, int max,
		  xfs_ino_t ino)
{
	uint64_t h = ino;
	h ^= h >> 33; h *= 0xff51afd7ed558ccdULL; h ^= h >> 33;
	size_t slot = h & (MAX_RMAP_INOS * 2 - 1);
	while (owner_index[slot]) {
		struct rmap_owner_bucket *b = &buckets[owner_index[slot] - 1];
		if (b->ino == ino) return b;
		slot = (slot + 1) & (MAX_RMAP_INOS * 2 - 1);
	}
	if (*n >= max) return NULL;
	buckets[*n].ino  = ino;
	buckets[*n].nseg = 0;
	buckets[*n].cap  = 0;
	buckets[*n].segs = NULL;
	owner_index[slot] = ++(*n);
	return &buckets[*n - 1];
}

/* Walk one AG's rmapbt, append qualifying inode records into buckets. */
static void
collect_rmap_inodes(recovery_context_t *ctx, xfs_agnumber_t agno,
		    xfs_agblock_t root, int nlevels,
		    struct rmap_owner_bucket *buckets, int *nb, int max_b)
{
	struct xfs_mount *mp = ctx->mp;
	struct xfs_btree_block *block;
	struct xfs_buf *bp;
	xfs_daddr_t daddr;
	int i, nrecs;

	if (!btree_agbino_in_ag(mp, root) || nlevels == 0)
		return;
	/* B3b: a corrupt AGF nlevels could drive pathological recursion. */
	if (nlevels < 0 || nlevels > RECOV_BTREE_MAXLEVEL)
		return;

	daddr = XFS_AGB_TO_DADDR(mp, agno, root);
	bp = read_meta_buf(mp, daddr, mp->m_bsize);
	if (!bp)
		return;
	block = bp->b_addr;
	if (be32_to_cpu(block->bb_magic) != XFS_RMAP_CRC_MAGIC ||
	    be16_to_cpu(block->bb_level) != nlevels - 1 ||
	    !recover_short_btree_valid(ctx, block, agno)) {
		libxfs_putbuf(bp); return;
	}

	if (be16_to_cpu(block->bb_level) == 0) {
		nrecs = be16_to_cpu(block->bb_numrecs);
		nrecs = btree_clamp_numrecs(nrecs,
			xfs_rmapbt_maxrecs(mp->m_sb.sb_blocksize, 1));
		for (i = 0; i < nrecs; i++) {
			struct xfs_rmap_rec *rec = XFS_RMAP_REC_ADDR(block, i + 1);
			uint32_t startblock = be32_to_cpu(rec->rm_startblock);
			uint32_t blockcount = be32_to_cpu(rec->rm_blockcount);
			uint64_t owner      = be64_to_cpu(rec->rm_owner);
			uint64_t offset     = be64_to_cpu(rec->rm_offset);

			uint64_t linear;
			if (!recover_extent_device_block(mp, XFS_AGB_TO_FSB(mp, agno, startblock),
				blockcount, 0, &linear) ||
			    XFS_RMAP_OFF(offset) > INT64_MAX / mp->m_sb.sb_blocksize ||
			    blockcount > INT64_MAX / mp->m_sb.sb_blocksize - XFS_RMAP_OFF(offset))
				continue;
			/* Skip metadata sentinels (high bit set) */
			if (XFS_RMAP_NON_INODE_OWNER(owner))
				continue;
			/* Skip BMBT block segments (those are metadata, not file data) */
			if (XFS_RMAP_IS_BMBT_BLOCK(offset))
				continue;
			/* Skip attr-fork data — we only reconstruct data fork */
			if (XFS_RMAP_IS_ATTR_FORK(offset))
				continue;

			struct rmap_owner_bucket *ob =
				find_or_add_owner(buckets, nb, max_b, owner);
			if (!ob) continue;  /* hit MAX_RMAP_INOS */
			if (ob->nseg >= MAX_RMAP_PER_INO || collected_segments >= MAX_RMAP_SEGMENTS) {
				ob->incomplete = 1; continue;
			}

			if (ob->nseg >= ob->cap) {
				int nc = ob->cap ? ob->cap * 2 : 8;
				struct rmap_seg *p = realloc(ob->segs,
					nc * sizeof(*p));
				if (!p) { ob->incomplete = 1; continue; }
				ob->segs = p;
				ob->cap = nc;
			}
			ob->segs[ob->nseg].startblock =
				XFS_AGB_TO_FSB(mp, agno, startblock);
			ob->segs[ob->nseg].blockcount = blockcount;
			ob->segs[ob->nseg].fileoff    = XFS_RMAP_OFF(offset);
			ob->segs[ob->nseg].flags      =
				(offset & XFS_RMAP_OFF_UNWRITTEN) ? 1 : 0;
			ob->nseg++;
			collected_segments++;
		}
	} else {
		xfs_rmap_ptr_t *pp;
		nrecs = be16_to_cpu(block->bb_numrecs);
		nrecs = btree_clamp_numrecs(nrecs,
			xfs_rmapbt_maxrecs(mp->m_sb.sb_blocksize, 0));
		pp = XFS_RMAP_PTR_ADDR(block, 1,
				xfs_rmapbt_maxrecs(mp->m_sb.sb_blocksize, 0));
		for (i = 0; i < nrecs; i++) {
			xfs_agblock_t child = be32_to_cpu(pp[i]);
			/* B2: skip corrupt child pointers. */
			if (!btree_agbino_in_ag(mp, child))
				continue;
			collect_rmap_inodes(ctx, agno, child, nlevels - 1,
				buckets, nb, max_b);
		}
	}
	libxfs_putbuf(bp);
}

/* Heuristic: did we already recover this inode through a more reliable
 * channel?  Check if the unified file_list has any entry with the same
 * ino.  This is O(N) per ino; with linked-list and N up to a few k, fine. */
static int
inode_already_recovered(recovery_context_t *ctx, xfs_ino_t ino)
{
	/* F3: O(1) hash-set lookup instead of O(file_count) list walk. */
	return recover_ino_already_output(ctx, ino);
}

int
recover_repair_rmap_to_bmbt(recovery_context_t *ctx)
{
	struct xfs_mount *mp = ctx->mp;
	xfs_agnumber_t agno;
	struct rmap_owner_bucket *buckets;
	int nb = 0;
	int rebuilt = 0;

	if (!(ctx->flags & RECOV_FLAG_HAS_RMAPBT))
		return 0;

	memset(owner_index, 0, sizeof(owner_index));
	collected_segments = 0;
	buckets = calloc(MAX_RMAP_INOS, sizeof(*buckets));
	if (!buckets) return -1;

	if (ctx->flags & RECOV_FLAG_VERBOSE)
		printf("Pass 6: M9/G1 RMAP→BMBT reconstruction\n");

	/* 1. Collect all inode-owner records from every AG. */
	for (agno = 0; agno < mp->m_sb.sb_agcount; agno++) {
		xfs_agblock_t root;
		int nlevels;
		struct xfs_buf *agf_bp;
		struct xfs_agf *agf;
		xfs_daddr_t daddr;

		daddr = XFS_AG_DADDR(mp, agno, XFS_AGF_DADDR(mp));
		agf_bp = read_meta_buf(mp, daddr, XFS_FSS_TO_BB(mp, 1));
		if (!agf_bp) continue;
		agf = XFS_BUF_TO_AGF(agf_bp);
		root    = be32_to_cpu(agf->agf_roots[XFS_BTNUM_RMAP]);
		nlevels = be32_to_cpu(agf->agf_levels[XFS_BTNUM_RMAP]);
		libxfs_putbuf(agf_bp);
		if (!btree_agbino_in_ag(mp, root) || nlevels == 0)
			continue;
		collect_rmap_inodes(ctx, agno, root, nlevels,
			buckets, &nb, MAX_RMAP_INOS);
	}

	if (ctx->flags & RECOV_FLAG_VERBOSE)
		printf("  G1: collected %d unique inode owners\n", nb);

	/* 2. For each owner not yet recovered, sort + emit. */
	for (int i = 0; i < nb; i++) {
		struct rmap_owner_bucket *ob = &buckets[i];
		if (ob->nseg == 0) continue;

		/* A live owner's data is reachable through its own inode; RMAP
		 * rebuilds are only for inodes that are gone or unreadable. */
		if (recover_is_live(ctx, ob->ino, NULL) ||
		    inode_already_recovered(ctx, ob->ino)) {
			if (ctx->flags & RECOV_FLAG_VERBOSE)
				printf("  G1: ino=%llu live or already recovered, skip\n",
					(unsigned long long)ob->ino);
			continue;
		}

		qsort(ob->segs, ob->nseg, sizeof(*ob->segs), seg_cmp);

		recovered_inode_t *ri = calloc(1, sizeof(*ri));
		if (!ri) continue;
		ri->ino       = ob->ino;
		ri->from_rmap = 1;
		ri->mapping_incomplete = ob->incomplete;
		ri->del_tier  = DEL_MEDIUM;     /* RMAP gives less metadata than C1/C4 */
		ri->fmt       = XFS_DINODE_FMT_EXTENTS;
		ri->n_extents = 0;
		ri->extents   = calloc(ob->nseg, sizeof(*ri->extents));
		if (!ri->extents) { free(ri); continue; }

		for (int s = 0; s < ob->nseg; s++) {
			ri->extents[ri->n_extents].startoff   = ob->segs[s].fileoff;
			ri->extents[ri->n_extents].startblock = ob->segs[s].startblock;
			ri->extents[ri->n_extents].blockcount = ob->segs[s].blockcount;
			ri->extents[ri->n_extents].flag       = ob->segs[s].flags;
			ri->n_extents++;
		}
		ri->nextents  = ri->n_extents;
		if (recover_mapping_is_metadata(ctx, ri)) {
			free(ri->extents);
			free(ri);
			continue;
		}
		/* No authoritative size from RMAP: bound it by the last non-zero
		 * byte of the written extents (manifest: size_estimated). */
		ri->di_size   = recover_estimate_eof(ctx, ri);
		ri->size_max  = recover_mapped_end(ctx, ri);

		if (ctx->flags & RECOV_FLAG_VERBOSE)
			printf("  G1: rebuilt ino=%llu nseg=%d size=%llu\n",
				(unsigned long long)ob->ino, ob->nseg,
				(unsigned long long)ri->di_size);

		recover_output_inode(ctx, ri);
		rebuilt++;

		free(ri->extents);
		free(ri);
	}

	/* Cleanup */
	for (int i = 0; i < nb; i++)
		free(buckets[i].segs);
	free(buckets);

	if (ctx->flags & RECOV_FLAG_VERBOSE)
		printf("  G1: rebuilt %d inodes from RMAP\n", rebuilt);

	return rebuilt;
}
