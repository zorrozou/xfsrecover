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
		/* di_big_nextents shares offset 76 with di_nextents (8 bytes). */
		__be64 big;
		memcpy(&big, &dip->di_nextents, sizeof(big));
		return be64_to_cpu(big);
	}

	return be32_to_cpu(dip->di_nextents);
}
