/*
 * recover_util.c — implementation of the pure helpers declared in
 * recover_util.h.  See that header for rationale.
 */
#include "recover_util.h"
#include <string.h>

#ifndef XFS_DIFLAG2_NREXT64
#define XFS_DIFLAG2_NREXT64  (1ULL << 4)
#endif

uint64_t
dinode_get_nextents(const struct xfs_dinode *dip)
{
	if (dip == NULL)
		return 0;

	/* di_flags2 only exists on V3+ inodes (offset 120); for V1/V2 the
	 * extended dinode fields are absent, so di_nextents is the count. */
	if (dip->di_version >= 3 &&
	    (be64_to_cpu(dip->di_flags2) & XFS_DIFLAG2_NREXT64)) {
		/* New layout overlays the old padding at byte 24, not nextents. */
		__be64 big;
		memcpy(&big, (const char *)dip + 24, sizeof(big));
		return be64_to_cpu(big);
	}

	return be32_to_cpu(dip->di_nextents);
}

int
recover_dinode_fork_valid(struct xfs_mount *mp, const struct xfs_dinode *dip)
{
	if (dip->di_version < 1 || dip->di_version > 3 ||
	    mp->m_sb.sb_inodesize < xfs_dinode_size(dip->di_version))
		return 0;
	return !dip->di_forkoff ||
		XFS_DFORK_BOFF(dip) <= XFS_LITINO(mp, dip->di_version);
}

int
recover_extent_device_block(struct xfs_mount *mp, uint64_t start,
		uint64_t count, int realtime, uint64_t *device_block)
{
	uint64_t linear, limit;
	if (!count || !mp->m_sb.sb_blocksize)
		return 0;
	if (realtime) {
		linear = start;
		limit = mp->m_sb.sb_rblocks;
	} else {
		uint64_t agno, agbno;
		if (mp->m_sb.sb_agblklog > 32)
			return 0;
		agno = start >> mp->m_sb.sb_agblklog;
		agbno = start & ((1ULL << mp->m_sb.sb_agblklog) - 1);
		if (agno >= mp->m_sb.sb_agcount ||
		    agbno >= mp->m_sb.sb_agblocks ||
		    count > mp->m_sb.sb_agblocks - agbno)
			return 0;
		linear = agno * mp->m_sb.sb_agblocks + agbno;
		limit = mp->m_sb.sb_dblocks;
	}
	if (linear >= limit || count > limit - linear ||
	    linear > INT64_MAX / mp->m_sb.sb_blocksize ||
	    count > INT64_MAX / mp->m_sb.sb_blocksize - linear)
		return 0;
	*device_block = linear;
	return 1;
}
