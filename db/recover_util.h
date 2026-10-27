/*
 * recover_util.h — pure, side-effect-free helpers extracted from the
 * recovery modules so they can be unit-tested in isolation.
 *
 * These functions touch only on-disk structures (struct xfs_dinode etc.)
 * and CPU-endian swap macros; they call no libxfs runtime functions, so a
 * unit test can compile recover_util.c with just the include paths and
 * libc — no need to link libxfs/libfrog.
 */
#ifndef __RECOVER_UTIL_H__
#define __RECOVER_UTIL_H__

#include "libxfs.h"

/*
 * Return the data-fork extent count of an on-disk inode, honouring the
 * NREXT64 (large extent count) layout on V5 filesystems.
 *
 * Linux v6.10 xfs_format.h: di_big_nextents occupies bytes 24..31,
 * the old di_pad/di_flushiter area.  Offset 76 instead holds the large
 * ATTRIBUTE extent count.  The bundled older struct lacks this union.
 */
uint64_t dinode_get_nextents(const struct xfs_dinode *dip);

/* Memory safety is mandatory even in salvage mode; -s adds identity checks. */
int recover_dinode_fork_valid(struct xfs_mount *mp,
			     const struct xfs_dinode *dip);

/* Validate a contiguous extent and translate its encoded fsblock into a
 * linear device block. Realtime BMBT records already use linear fs blocks.
 * Reject AG padding, cross-AG extents and the shorter final AG. */
int recover_extent_device_block(struct xfs_mount *mp, uint64_t start,
		uint64_t count, int realtime, uint64_t *device_block);

/*
 * B3 — btree hardening helpers.
 *
 * On-disk btree blocks are untrusted: a corrupt bb_numrecs can drive an
 * out-of-bounds scan over recs/ptrs, and a corrupt bb_level (or a cyclic
 * child pointer) can drive unbounded recursion and exhaust the stack.
 * These helpers cap both.
 */

/* Absolute ceiling on btree recursion depth.  Real XFS btrees never exceed
 * a handful of levels (the inode BMBT is capped at XFS_BM_MAXLEVELS, AG
 * btrees likewise); 32 is far above any legitimate depth while keeping the
 * C stack safe.  Callers reject or clamp any block whose level exceeds it. */
#define RECOV_BTREE_MAXLEVEL	32

/* Clamp an on-disk record/pointer count to the block's geometric maximum.
 * maxrecs is the per-block capacity (e.g. xfs_bmbt_maxrecs(...)).  A
 * numrecs above that cannot be legitimate and would index past the end of
 * the block's rec/ptr array.  Returns the clamped count (>= 0). */
static inline int
btree_clamp_numrecs(int nrecs, int maxrecs)
{
	if (nrecs < 0 || maxrecs <= 0)
		return 0;
	if (nrecs > maxrecs)
		return maxrecs;
	return nrecs;
}

/* B2: validate an on-disk btree child pointer before following it.
 *
 * agbno-based btrees (inobt/bno/rmap/refcount) store child pointers as AG
 * block numbers.  A corrupt pointer (0, or >= sb_agblocks) would otherwise
 * be fed to XFS_AGB_TO_DADDR and read_meta_buf, producing a garbage or
 * out-of-range device read.  Returns 1 if agbno is a plausible block
 * within the AG (1..sb_agblocks-1; 0 is the superblock area). */
static inline int
btree_agbino_in_ag(struct xfs_mount *mp, xfs_agblock_t agbno)
{
	return agbno != 0 && agbno < mp->m_sb.sb_agblocks;
}

/* B2: validate an on-disk BMBT child pointer (filesystem block number).
 * Decodes fsbno to (agno, agbno) and checks both halves are in range.
 * Returns 1 if the fsbno is a plausible on-disk block. */
static inline int
btree_fsbno_valid(struct xfs_mount *mp, xfs_fsblock_t fsbno)
{
	uint64_t linear;
	return XFS_FSB_TO_AGBNO(mp, fsbno) != 0 &&
		recover_extent_device_block(mp, fsbno, 1, 0, &linear);
}

#endif /* __RECOVER_UTIL_H__ */
