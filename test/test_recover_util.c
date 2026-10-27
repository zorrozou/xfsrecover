/*
 * test_recover_util.c — unit tests for the pure helpers in recover_util.c.
 *
 * These run as a meson test (`meson test`) and are compiled with the same
 * coverage flags as the main binary, so gcovr attributes coverage of
 * recover_util.c to this run.
 *
 * The tests craft raw xfs_dinode bytes in memory and assert on
 * dinode_get_nextents(), covering every branch:
 *   - NULL input
 *   - V1/V2 inode (no di_flags2)
 *   - V3 inode without NREXT64
 *   - V3 inode with NREXT64 (8-byte di_big_nextents)
 *   - regression: garbage at the OLD (wrong) di_flags2 offset 200 must
 *     NOT trigger the NREXT64 branch
 */
#include "recover_util.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static int failures = 0;

#define CHECK(cond, ...)							\
	do {								\
		if (!(cond)) {						\
			fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
			fprintf(stderr, __VA_ARGS__);			\
			fprintf(stderr, "\n");				\
			failures++;					\
		}							\
	} while (0)

/* Build a zeroed dinode buffer big enough for the full V3 core. */
static struct xfs_dinode *make_dinode(void)
{
	struct xfs_dinode *dip = calloc(1, 256);	/* >= max inode size */
	if (!dip) { perror("calloc"); exit(1); }
	dip->di_magic = cpu_to_be16(XFS_DINODE_MAGIC);
	return dip;
}

static void test_null(void)
{
	CHECK(dinode_get_nextents(NULL) == 0, "NULL should return 0");
}

static void test_v1_inode(void)
{
	struct xfs_dinode *dip = make_dinode();
	dip->di_version = 1;
	dip->di_nextents = cpu_to_be32(42);
	/* Stash garbage where a buggy reader might look for flags2; V1 has
	 * no di_flags2 so the result must come solely from di_nextents. */
	((uint8_t *)dip)[200] = 0x10;
	CHECK(dinode_get_nextents(dip) == 42, "v1 nextents=42, got %llu",
	      (unsigned long long)dinode_get_nextents(dip));
	free(dip);
}

static void test_v3_no_flag(void)
{
	struct xfs_dinode *dip = make_dinode();
	dip->di_version = 3;
	dip->di_flags2 = cpu_to_be64(0);	/* no NREXT64 */
	dip->di_nextents = cpu_to_be32(100);
	CHECK(dinode_get_nextents(dip) == 100, "v3 no-flag nextents=100, got %llu",
	      (unsigned long long)dinode_get_nextents(dip));
	free(dip);
}

static void test_v3_nrext64(void)
{
	struct xfs_dinode *dip = make_dinode();
	dip->di_version = 3;
	dip->di_flags2 = cpu_to_be64(1ULL << 4);	/* NREXT64 */
	/* The 32-bit di_nextents slot reads 0 in the wide layout; the real
	 * count lives in the 8-byte di_big_nextents union at the offset 24,
	 * stored big-endian on disk. */
	dip->di_nextents = cpu_to_be32(19); /* poison large attr count */
	uint64_t big = 0x100000000ULL;	/* > 32-bit range, forces wide path */
	__be64 bebig = cpu_to_be64(big);
	memcpy((uint8_t *)dip + 24, &bebig, sizeof(bebig));

	uint64_t got = dinode_get_nextents(dip);
	CHECK(got == 0x100000000ULL,
	      "v3 NREXT64 big=0x100000000, got 0x%llx",
	      (unsigned long long)got);
	free(dip);
}

static void test_v3_nrext64_small(void)
{
	/* NREXT64 set but count fits in 32 bits — still must read the 64-bit
	 * field (which may differ from the zeroed 32-bit slot). */
	struct xfs_dinode *dip = make_dinode();
	dip->di_version = 3;
	dip->di_flags2 = cpu_to_be64(1ULL << 4);
	dip->di_nextents = cpu_to_be32(19); /* poison large attr count */
	uint64_t big = 7;
	__be64 bebig = cpu_to_be64(big);
	memcpy((uint8_t *)dip + 24, &bebig, sizeof(bebig));
	CHECK(dinode_get_nextents(dip) == 7, "v3 NREXT64 big=7, got %llu",
	      (unsigned long long)dinode_get_nextents(dip));
	free(dip);
}

static void test_regression_old_offset200(void)
{
	/* The OLD buggy code read di_flags2 from offset 200.  Put the NREXT64
	 * bit ONLY at offset 200 (where the bug looked) and leave the real
	 * di_flags2 (offset 120) clear.  A correct implementation must NOT
	 * enter the NREXT64 branch and must return di_nextents. */
	struct xfs_dinode *dip = make_dinode();
	dip->di_version = 3;
	dip->di_flags2 = cpu_to_be64(0);	/* real flags2 clear */
	dip->di_nextents = cpu_to_be32(12345);
	/* poison offset 200 with the NREXT64 bit to fool the old code */
	((uint8_t *)dip)[200] = 0x10;
	CHECK(dinode_get_nextents(dip) == 12345,
	      "regression offset200: expected 12345, got %llu",
	      (unsigned long long)dinode_get_nextents(dip));
	free(dip);
}

static void test_regression_old_offset32(void)
{
	/* The OLD buggy code read di_big_nextents from offset 32 (di_atime).
	 * With NREXT64 genuinely set, the correct big_nextents is at offset 24,
	 * NOT 32.  Put a distinct value at offset 32 to ensure we don't read
	 * it. */
	struct xfs_dinode *dip = make_dinode();
	dip->di_version = 3;
	dip->di_flags2 = cpu_to_be64(1ULL << 4);	/* NREXT64 genuinely set */
	/* real big_nextents at offset 24 = 999 (big-endian on disk) */
	uint64_t big = 999;
	__be64 bebig = cpu_to_be64(big);
	memcpy((uint8_t *)dip + 24, &bebig, sizeof(bebig));
	/* poison offset 32 (di_atime) with a different value the old code
	 * would have returned */
	uint64_t poison = 0xdeadbeef;
	__be64 bepoison = cpu_to_be64(poison);
	memcpy((uint8_t *)dip + 32, &bepoison, sizeof(bepoison));
	CHECK(dinode_get_nextents(dip) == 999,
	      "regression offset32: expected 999, got 0x%llx",
	      (unsigned long long)dinode_get_nextents(dip));
	free(dip);
}

int main(void)
{
	test_null();
	test_v1_inode();
	test_v3_no_flag();
	test_v3_nrext64();
	test_v3_nrext64_small();
	test_regression_old_offset200();
	test_regression_old_offset32();

	if (failures) {
		fprintf(stderr, "test_recover_util: %d FAILURE(s)\n", failures);
		return 1;
	}
	printf("test_recover_util: all PASS\n");
	return 0;
}
