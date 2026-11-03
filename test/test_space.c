/* Unit tests for recover_space.c (claims bitmap + range lists). */
#include "recover.h"
#include <assert.h>
#include <stdio.h>

int main(void)
{
	struct block_bitmap bm;
	struct range_list rl = { 0 };

	/* empty bitmap: nothing allocated, nothing claimed */
	assert(bitmap_init(&bm, 0) == 0 && bm.nchunks == 0);
	assert(!bitmap_test_any(&bm, 0, 10));
	assert(bitmap_set(&bm, 0, 10) == 0);
	bitmap_free(&bm);

	/* span three chunks, partial words at both ends */
	uint64_t n = 3 * CLAIM_CHUNK_BLOCKS + 100;
	assert(bitmap_init(&bm, n) == 0 && bm.nchunks == 4);
	assert(!bitmap_test_any(&bm, 0, n));
	assert(bitmap_set(&bm, CLAIM_CHUNK_BLOCKS - 3, 70) == 0);
	assert(bm.chunks[0] && bm.chunks[1] && !bm.chunks[2]);
	assert(bitmap_test_any(&bm, CLAIM_CHUNK_BLOCKS - 3, 1));
	assert(bitmap_test_any(&bm, CLAIM_CHUNK_BLOCKS + 66, 1));
	assert(!bitmap_test_any(&bm, CLAIM_CHUNK_BLOCKS + 67, 1000));
	assert(!bitmap_test_any(&bm, 0, CLAIM_CHUNK_BLOCKS - 3));
	assert(bitmap_test_any(&bm, 0, CLAIM_CHUNK_BLOCKS));
	/* whole-word masks */
	assert(bitmap_set(&bm, 2 * CLAIM_CHUNK_BLOCKS, 128) == 0);
	assert(bitmap_test_any(&bm, 2 * CLAIM_CHUNK_BLOCKS + 127, 1));
	bitmap_clear(&bm, 2 * CLAIM_CHUNK_BLOCKS + 64, 64);
	assert(!bitmap_test_any(&bm, 2 * CLAIM_CHUNK_BLOCKS + 64, 64));
	assert(bitmap_test_any(&bm, 2 * CLAIM_CHUNK_BLOCKS + 63, 1));
	/* clear on an unallocated chunk and out-of-range requests are no-ops */
	bitmap_clear(&bm, 3 * CLAIM_CHUNK_BLOCKS, 10);
	assert(!bm.chunks[3]);
	assert(!bitmap_test_any(&bm, n, 5));
	assert(bitmap_set(&bm, n + 1, 5) == 0);
	/* clipping at the end of the device */
	assert(bitmap_set(&bm, n - 2, 50) == 0);
	assert(bitmap_test_any(&bm, n - 1, 1));
	bitmap_free(&bm);
	assert(bm.chunks == NULL && bm.nchunks == 0);

	/* range lists: zero-length ignored, sort, merge overlap + adjacency */
	assert(range_list_add(&rl, 5, 0) == 0 && rl.n == 0);
	range_list_normalize(&rl);
	for (int i = 0; i < 600; i++)
		assert(range_list_add(&rl, 10000 - i * 10, 5) == 0);
	assert(range_list_add(&rl, 4000, 100) == 0);   /* covers several */
	assert(range_list_add(&rl, 20000, 10) == 0);
	assert(range_list_add(&rl, 20010, 10) == 0);   /* adjacent */
	assert(range_list_add(&rl, 20005, 2) == 0);    /* contained */
	range_list_normalize(&rl);
	for (size_t i = 1; i < rl.n; i++)
		assert(rl.r[i - 1].start + rl.r[i - 1].len < rl.r[i].start);
	assert(rl.r[rl.n - 1].start == 20000 && rl.r[rl.n - 1].len == 20);
	int found = 0;
	for (size_t i = 0; i < rl.n; i++)
		if (rl.r[i].start == 4000 && rl.r[i].len == 105) found = 1;
	assert(found);
	range_list_free(&rl);
	assert(rl.r == NULL && rl.n == 0);
	puts("space: bitmap + range list: PASS");
	return 0;
}
