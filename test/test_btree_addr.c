/*
 * test_btree_addr.c — unit test for the btree internal-node pointer-array
 * address fix (plan item A2).
 *
 * XFS_*_PTR_ADDR(block, index, maxrecs) places the pointer array AFTER a
 * full-capacity (maxrecs) key array.  The recovery code previously passed
 * the in-use record count `nrecs` as that argument, so on any non-full
 * internal node (nrecs < maxrecs) it read child pointers from the middle
 * of the key array — garbage child block numbers, silently walking the
 * wrong subtree.
 *
 * We craft a fake rmap internal-node block with a non-full node, lay the
 * pointers at the CORRECT (maxrecs-based) offset exactly as the on-disk
 * format requires, and assert:
 *   - XFS_RMAP_PTR_ADDR(block, i, maxrecs) reads back the placed pointer
 *   - XFS_RMAP_PTR_ADDR(block, i, nrecs) (the old buggy call) does NOT
 *
 * rmap is used as the representative: its PTR_ADDR takes no mount, so the
 * test needs no libxfs mount.  The same geometry rule applies to
 * inobt/allocbt/bmbt, exercised by the functional regression.
 */
#include "libxfs.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;
#define CHECK(cond, ...) do {						\
	if (!(cond)) {							\
		fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);	\
		fprintf(stderr, __VA_ARGS__);				\
		fprintf(stderr, "\n");					\
		failures++;						\
	}								\
} while (0)

#define BSIZE 4096

int main(void)
{
	char *buf = calloc(1, BSIZE);
	if (!buf) { perror("calloc"); return 1; }
	struct xfs_btree_block *block = (struct xfs_btree_block *)buf;

	int maxrecs = xfs_rmapbt_maxrecs(BSIZE, 0);
	CHECK(maxrecs > 4, "maxrecs too small (%d)", maxrecs);

	/* Non-full internal node: this is exactly the condition that exposed
	 * the bug (nrecs != maxrecs). */
	int nrecs = maxrecs / 2;
	CHECK(nrecs != maxrecs, "need nrecs != maxrecs to exercise the bug");

	/* Lay pointers at the CORRECT on-disk offset (maxrecs-based), each
	 * holding a distinct sentinel child block number. */
	for (int i = 1; i <= nrecs; i++) {
		xfs_rmap_ptr_t *pp = XFS_RMAP_PTR_ADDR(block, i, maxrecs);
		*pp = cpu_to_be32(0x1000 + i);
	}

	/* 1. Correct call (maxrecs) reads the placed pointers. */
	for (int i = 1; i <= nrecs; i++) {
		xfs_rmap_ptr_t *pp = XFS_RMAP_PTR_ADDR(block, i, maxrecs);
		uint32_t v = be32_to_cpu(*pp);
		CHECK(v == 0x1000 + i,
		      "maxrecs ptr[%d] = 0x%x, expected 0x%x", i, v, 0x1000 + i);
	}

	/* 2. Old buggy call (nrecs) reads from the wrong offset.  Because we
	 *    only placed pointers at the maxrecs offset, the nrecs offset
	 *    lands inside the (zeroed) key area, so it must NOT return any
	 *    sentinel.  This proves nrecs was the wrong argument. */
	int misread = 0;
	for (int i = 1; i <= nrecs; i++) {
		xfs_rmap_ptr_t *pp = XFS_RMAP_PTR_ADDR(block, i, nrecs);
		uint32_t v = be32_to_cpu(*pp);
		if (v == 0x1000 + i)
			misread++;
	}
	CHECK(misread == 0,
	      "nrecs-based PTR_ADDR coincidentally matched %d sentinels "
	      "(should be 0 — proves it reads the wrong offset)", misread);

	/* 3. The two base offsets must differ by exactly the gap between a
	 *    full and a half key array, confirming they are distinct. */
	char *base_correct = (char *)XFS_RMAP_PTR_ADDR(block, 1, maxrecs);
	char *base_buggy   = (char *)XFS_RMAP_PTR_ADDR(block, 1, nrecs);
	CHECK(base_correct != base_buggy,
	      "maxrecs and nrecs bases must differ for non-full node");
	CHECK((base_correct - base_buggy) ==
	      (maxrecs - nrecs) * 2 * (int)sizeof(struct xfs_rmap_key),
	      "base gap %ld != expected %ld",
	      (long)(base_correct - base_buggy),
	      (long)((maxrecs - nrecs) * 2 * sizeof(struct xfs_rmap_key)));

	free(buf);
	if (failures) {
		fprintf(stderr, "test_btree_addr: %d FAILURE(s)\n", failures);
		return 1;
	}
	printf("test_btree_addr: all PASS (maxrecs=%d nrecs=%d)\n",
	       maxrecs, nrecs);
	return 0;
}
