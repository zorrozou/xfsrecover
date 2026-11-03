/*
 * recover_space.c — block sets used to deduplicate output and to describe
 * the device regions the physical channels examine.
 *
 * libc only: unit tests link this file without the libxfs runtime.
 */
#include "recover.h"
#include <stdlib.h>
#include <string.h>

int
bitmap_init(struct block_bitmap *bm, uint64_t nblocks)
{
	memset(bm, 0, sizeof(*bm));
	bm->nblocks = nblocks;
	bm->nchunks = (nblocks + CLAIM_CHUNK_BLOCKS - 1) >> CLAIM_CHUNK_SHIFT;
	if (!bm->nchunks)
		return 0;
	bm->chunks = calloc(bm->nchunks, sizeof(*bm->chunks));
	if (!bm->chunks) {
		bm->nchunks = 0;
		return -1;
	}
	return 0;
}

void
bitmap_free(struct block_bitmap *bm)
{
	for (size_t i = 0; i < bm->nchunks; i++)
		free(bm->chunks[i]);
	free(bm->chunks);
	memset(bm, 0, sizeof(*bm));
}

/* Visit [start, start+len) clipped to the bitmap, one chunk-local word
 * span at a time.  op: 0 = test, 1 = set, 2 = clear.  Returns 1 when a
 * test finds a set bit, -1 when a set cannot allocate, else 0. */
static int
bitmap_walk(struct block_bitmap *bm, uint64_t start, uint64_t len, int op)
{
	if (start >= bm->nblocks)
		return 0;
	if (len > bm->nblocks - start)
		len = bm->nblocks - start;
	while (len) {
		size_t c = start >> CLAIM_CHUNK_SHIFT;
		uint64_t off = start & (CLAIM_CHUNK_BLOCKS - 1);
		uint64_t n = CLAIM_CHUNK_BLOCKS - off;
		if (n > len)
			n = len;
		uint64_t *words = bm->chunks[c];
		if (!words) {
			if (op != 1)
				goto next;
			words = calloc(CLAIM_CHUNK_BLOCKS / 64, sizeof(uint64_t));
			if (!words)
				return -1;
			bm->chunks[c] = words;
		}
		for (uint64_t b = off; b < off + n; ) {
			uint64_t w = b >> 6, bit = b & 63;
			uint64_t take = 64 - bit;
			if (take > off + n - b)
				take = off + n - b;
			uint64_t mask = (take == 64 ? ~0ULL : ((1ULL << take) - 1)) << bit;
			if (op == 0 && (words[w] & mask))
				return 1;
			if (op == 1)
				words[w] |= mask;
			else if (op == 2)
				words[w] &= ~mask;
			b += take;
		}
next:
		start += n;
		len -= n;
	}
	return 0;
}

int
bitmap_test_any(const struct block_bitmap *bm, uint64_t start, uint64_t len)
{
	return bitmap_walk((struct block_bitmap *)bm, start, len, 0) == 1;
}

int
bitmap_set(struct block_bitmap *bm, uint64_t start, uint64_t len)
{
	return bitmap_walk(bm, start, len, 1) < 0 ? -1 : 0;
}

void
bitmap_clear(struct block_bitmap *bm, uint64_t start, uint64_t len)
{
	bitmap_walk(bm, start, len, 2);
}

int
range_list_add(struct range_list *rl, uint64_t start, uint64_t len)
{
	if (!len)
		return 0;
	if (rl->n == rl->cap) {
		size_t cap = rl->cap ? rl->cap * 2 : 256;
		void *p = realloc(rl->r, cap * sizeof(*rl->r));
		if (!p)
			return -1;
		rl->r = p;
		rl->cap = cap;
	}
	rl->r[rl->n++] = (struct block_range){ start, len };
	return 0;
}

static int
range_cmp(const void *a, const void *b)
{
	const struct block_range *x = a, *y = b;
	return x->start < y->start ? -1 : x->start > y->start;
}

void
range_list_normalize(struct range_list *rl)
{
	size_t out = 0;
	if (rl->n < 2)
		return;
	qsort(rl->r, rl->n, sizeof(*rl->r), range_cmp);
	for (size_t i = 1; i < rl->n; i++) {
		struct block_range *cur = &rl->r[out];
		uint64_t end = cur->start + cur->len;
		if (rl->r[i].start <= end) {
			uint64_t e2 = rl->r[i].start + rl->r[i].len;
			if (e2 > end)
				cur->len = e2 - cur->start;
		} else {
			rl->r[++out] = rl->r[i];
		}
	}
	rl->n = out + 1;
}

void
range_list_free(struct range_list *rl)
{
	free(rl->r);
	memset(rl, 0, sizeof(*rl));
}
