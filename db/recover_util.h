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
 * Layout (see struct xfs_dinode in xfs_format.h):
 *   di_nextents  __be32  @ offset 76
 *   di_flags2    __be64  @ offset 120   (V3+ only)
 *
 * When di_flags2 has XFS_DIFLAG2_NREXT64 set, the 8-byte di_big_nextents
 * occupies the same location as di_nextents (offset 76) via a union; the
 * 32-bit di_nextents field then reads 0.  Without the flag, di_nextents
 * holds the count directly.
 *
 * The bundled libxfs (xfsprogs 6.6 / kernel 6.8) predates NREXT64, so real
 * inodes here never set the flag — but we handle it for forward
 * compatibility with images created by newer kernels.
 *
 * HISTORY: the previous implementation read di_flags2 from offset 200 and
 * di_big_nextents from offset 32 — both wrong (200 is past the inode core
 * into the fork area; 32 is di_atime).  That made roughly 1 in 16 inodes
 * spuriously enter the NREXT64 branch and return di_atime as the extent
 * count, causing bogus calloc sizes and heap over-reads of the inode chunk.
 */
uint64_t dinode_get_nextents(const struct xfs_dinode *dip);

#endif /* __RECOVER_UTIL_H__ */
