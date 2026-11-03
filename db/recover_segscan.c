/*
 * G4 — Continuous non-zero segment aggregation (Pass 8)
 *
 * The structured passes (1-7) extract recoverable items by walking XFS
 * metadata or by matching specific signatures.  But XFS doesn't zero data
 * extents on rm (only the inode core), so the deleted file's actual bytes
 * remain on disk until the allocator reuses them.
 *
 * Pass 8 takes the most pragmatic approach: the Pass 3 sweep records runs
 * of non-zero blocks inside free space (the whole device in raw mode);
 * here each run, minus blocks another channel already recovered, becomes
 * a raw segment file.  No format/magic filtering — whatever the user might
 * be able to pull out of it.  Live files are never part of free space.
 *
 * Key XFS observations that make this useful:
 *   - allocsize defaults to 16 MB → small/medium files in single extent
 *   - delayed allocation batches dirty pages → contiguous allocation
 *   - near-allocation policy → consecutive extents tend to be adjacent
 *   - even fragmented large files often have just a few large segments
 *
 * Output:
 *   RECOVER/raw/seg_AG{n}_off{startblk}_len{N}.bin
 *
 * Tunables:
 *   SEG_BUF_SIZE      4 MB    — pread chunk
 *   SEG_ZERO_GAP      16      — (recover_scan.c) consecutive zero blocks that
 *                               break a segment, so sparse holes stay inside
 *   SEG_MIN_BLOCKS    1       — minimum segment size (one block)
 *
 * Caveats:
 *   - A "segment" may span multiple deleted files glued together.
 *   - May include slack space, alignment padding, mostly-zero blocks
 *     that happen to have one nonzero byte.
 *   - Output volume can be large (potentially device size).
 */
#include "libxfs.h"
#include "recover.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/types.h>
#include <sys/stat.h>

#define SEG_BUF_SIZE      (4 * 1024 * 1024)
#define SEG_MIN_BLOCKS    1

/* Emit a segment to RECOVER/raw/seg_AG{n}_off{startblk}_len{N}.bin */
static int
emit_segment(recovery_context_t *ctx, uint64_t fsb_start,
	     uint64_t nblocks, int bsize, int *seg_count)
{
	struct xfs_mount *mp = ctx->mp;
	uint32_t agno = (uint32_t)(fsb_start / mp->m_sb.sb_agblocks);
	uint32_t agbno = (uint32_t)(fsb_start % mp->m_sb.sb_agblocks);

	if (nblocks < SEG_MIN_BLOCKS)
		return 0;

	/* B5: respect the output quota — stop emitting raw segments. */
	if (recover_quota_exceeded(ctx))
		return 0;

	char relpath[512];
	char outpath[4096];
	snprintf(relpath, sizeof(relpath), "raw/seg_AG%u_off%u_len%llu.bin",
		agno, agbno, (unsigned long long)nblocks);
	snprintf(outpath, sizeof(outpath), "%s/%s", ctx->output_dir, relpath);

	int outfd = recover_open_output(outpath, 0644);
	if (outfd < 0) return -1;

	void *buf = malloc(SEG_BUF_SIZE);
	if (!buf) {
		close(outfd);
		unlink(outpath);
		return -1;
	}

	uint64_t bytes_left = nblocks * (uint64_t)bsize;
	if (ctx->max_output_bytes)
		bytes_left = min(bytes_left, ctx->max_output_bytes - ctx->stats.bytes_recovered);
	uint64_t intended = bytes_left;
	off_t pos = (off_t)fsb_start * bsize;
	while (bytes_left > 0) {
		size_t want = bytes_left > SEG_BUF_SIZE ? SEG_BUF_SIZE : bytes_left;
		ssize_t got = pread(ctx->device_fd, buf, want, pos);
		if (got <= 0 || write_all(outfd, buf, got) < 0)
			break;
		pos += got;
		bytes_left -= got;
	}
	free(buf);
	if (close(outfd) < 0)
		bytes_left = intended ? bytes_left | 1 : 0;

	char mname[256];
	snprintf(mname, sizeof(mname), "seg_AG%u_off%u", agno, agbno);
	if (!manifest_add_file(ctx, RECOV_TYPE_C6, 0, mname, relpath,
			intended - bytes_left))
		ctx->file_tail->partial = intended - bytes_left < nblocks * (uint64_t)bsize;

	ctx->stats.chan[CHAN_C6]++;
	ctx->stats.bytes_recovered += intended - bytes_left;  /* B5: quota */
	recover_claim_force(ctx, fsb_start, nblocks);
	(*seg_count)++;
	return 0;
}

int
recover_seg_scan(recovery_context_t *ctx)
{
	struct xfs_mount *mp = ctx->mp;
	int bsize = mp->m_sb.sb_blocksize;
	int seg_count = 0;
	uint64_t total_seg_blocks = 0;

	char dirpath[4096];
	snprintf(dirpath, sizeof(dirpath), "%s/raw", ctx->output_dir);
	if (mkdir(dirpath, 0755) < 0 && errno != EEXIST) {
		perror("mkdir raw");
		return -1;
	}

	/* Segments come from the Pass 3 sweep of free space; blocks already
	 * written out by another channel are cut out, so G4 only returns
	 * residue that no structured or signature path explained. */
	for (size_t i = 0; i < ctx->segments.n; i++) {
		uint64_t blk = ctx->segments.r[i].start;
		uint64_t end = blk + ctx->segments.r[i].len;
		while (blk < end) {
			while (blk < end && recover_block_claimed(ctx, blk))
				blk++;
			uint64_t run = blk;
			while (run < end && !recover_block_claimed(ctx, run))
				run++;
			if (run > blk) {
				emit_segment(ctx, blk, run - blk, bsize, &seg_count);
				total_seg_blocks += run - blk;
			}
			blk = run;
		}
		recover_progress(ctx, "  G4 segment %zu / %zu (%d emitted)",
			i + 1, ctx->segments.n, seg_count);
	}

	if (ctx->flags & RECOV_FLAG_VERBOSE)
		printf("Pass 8/G4: %d segments, total %.2f GB\n", seg_count,
		       (double)total_seg_blocks * bsize / (1024.0 * 1024.0 * 1024.0));
	return seg_count;
}
