/*
 * G4 — Continuous non-zero segment aggregation (Pass 8)
 *
 * The structured passes (1-7) extract recoverable items by walking XFS
 * metadata or by matching specific signatures.  But XFS doesn't zero data
 * extents on rm (only the inode core), so the deleted file's actual bytes
 * remain on disk until the allocator reuses them.
 *
 * Pass 8 takes the most pragmatic approach: read the entire device with
 * bulk sequential I/O, track runs of non-zero blocks, and emit each run
 * as a single raw segment file.  No format/magic filtering — whatever
 * the user might be able to pull out of it.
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
 *   SEG_ZERO_GAP      16      — consecutive zero blocks to break a segment
 *                               (lets sparse-file holes stay inside the segment)
 *   SEG_MIN_BLOCKS    1       — minimum segment size (4 KB)
 *   SEG_MAX_BLOCKS    0       — 0 = unlimited (zero-gap detection splits
 *                               segments naturally; see B6)
 *
 * Skipping policy:
 *   - First few blocks of each AG (sb/AGF/AGI/AGFL/inobt root etc) are
 *     metadata in current allocations, but Pass 8 doesn't bother filtering
 *     them — those will appear as small segments and the user can ignore.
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
#define SEG_ZERO_GAP      16
#define SEG_MIN_BLOCKS    1
/* No max-blocks cap by default — let zero-gap detection split segments
 * naturally.  This gives 4G+ files a chance to live in a single segment.
 * Set to a finite value (e.g. 2*1024*1024 for 8GB) if disk-output size is
 * a concern. */
#define SEG_MAX_BLOCKS    0   /* 0 = unlimited */

/* Quick all-zero check using 64-bit comparisons */
static int
block_is_zero(const void *buf, int bsize)
{
	const uint64_t *p = (const uint64_t *)buf;
	int n = bsize / sizeof(uint64_t);
	int i;
	for (i = 0; i < n; i++)
		if (p[i] != 0) return 0;
	return 1;
}

/* Emit a segment to RECOVER/raw/seg_AG{n}_off{startblk}_len{N}.bin
 * Reads the data again from device — caller passes only metadata. */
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

	char outpath[4096];
	snprintf(outpath, sizeof(outpath),
		"%s/raw/seg_AG%u_off%u_len%llu.bin",
		ctx->output_dir, agno, agbno,
		(unsigned long long)nblocks);

	int outfd = recover_open_output(outpath, 0644);
	if (outfd < 0) return -1;

	void *buf = malloc(SEG_BUF_SIZE);
	if (!buf) {
		close(outfd);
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
		if (got <= 0) break;
		ssize_t w = 0, total = 0;
		while (total < got) {
			w = write(outfd, (char *)buf + total, got - total);
			if (w <= 0) break;
			total += w;
		}
		if (total != got) break;
		pos += got;
		bytes_left -= got;
	}
	free(buf);
	close(outfd);

	/* Manifest entry */
	char relpath[512];
	char mname[256];
	snprintf(relpath, sizeof(relpath),
		"raw/seg_AG%u_off%u_len%llu.bin",
		agno, agbno, (unsigned long long)nblocks);
	snprintf(mname, sizeof(mname), "seg_AG%u_off%u",
		agno, agbno);
	manifest_add_file(ctx, RECOV_TYPE_C6, 0, mname, relpath,
		intended - bytes_left);
	if (ctx->file_tail) ctx->file_tail->partial = intended - bytes_left < nblocks * (uint64_t)bsize;

	ctx->stats.chan[CHAN_C6]++;
	ctx->stats.bytes_recovered += intended - bytes_left;  /* B5: quota */
	(*seg_count)++;
	return 0;
}

int
recover_seg_scan(recovery_context_t *ctx)
{
	struct xfs_mount *mp = ctx->mp;
	int bsize = mp->m_sb.sb_blocksize;
	uint64_t total_blocks = mp->m_sb.sb_dblocks;
	uint64_t total_bytes = total_blocks * (uint64_t)bsize;
	int blocks_per_buf = SEG_BUF_SIZE / bsize;
	char *buf;
	int seg_count = 0;
	uint64_t total_seg_bytes = 0;

	if (bsize <= 0 || SEG_BUF_SIZE % bsize != 0)
		return 0;

	/* Create output dir */
	char dirpath[4096];
	snprintf(dirpath, sizeof(dirpath), "%s/raw", ctx->output_dir);
	if (mkdir(dirpath, 0755) < 0 && errno != EEXIST) {
		perror("mkdir raw");
		return -1;
	}

	buf = malloc(SEG_BUF_SIZE);
	if (!buf) return -1;

	/* C4: hint the kernel this is a large sequential scan — aggressive
	 * readahead cuts the per-pread latency on spinning disks and lets the
	 * kernel drop pages behind us (POSIX_FADV_SEQUENTIAL). */
	posix_fadvise(ctx->device_fd, 0, 0, POSIX_FADV_SEQUENTIAL);

	if (ctx->flags & RECOV_FLAG_VERBOSE)
		printf("Pass 8/G4: scanning %llu GB for non-zero segments\n",
		       (unsigned long long)(total_bytes >> 30));

	/* Segment tracking state.  seg_start = fsb of first non-zero block in
	 * the current run; seg_end_excl = exclusive end (next block after last
	 * non-zero).  zero_run = count of consecutive zero blocks since last
	 * non-zero (segment break trigger). */
	uint64_t seg_start = 0;
	uint64_t seg_end_excl = 0;
	int seg_active = 0;
	int zero_run = 0;
	uint64_t reported_gb = 0;

	uint64_t fsb = 0;
	while (fsb < total_blocks) {
		uint64_t want_blocks = blocks_per_buf;
		if (fsb + want_blocks > total_blocks)
			want_blocks = total_blocks - fsb;

		ssize_t got = pread(ctx->device_fd, buf,
			want_blocks * (size_t)bsize,
			(off_t)fsb * bsize);
		if (got <= 0) {
			/* I/O error: treat this chunk as zero, advance */
			fsb += want_blocks;
			continue;
		}
		uint64_t got_blocks = got / bsize;
		/* Short read (0 < got < bsize, e.g. a truncated/corrupt image
		 * whose device is smaller than sb_dblocks*bsize) yields
		 * got_blocks = 0; advancing fsb by 0 would loop forever on the
		 * same partial block.  Skip the unreadable chunk instead. */
		if (got_blocks == 0) {
			fsb += want_blocks;
			continue;
		}

		for (uint64_t i = 0; i < got_blocks; i++) {
			void *blk = (char *)buf + i * bsize;
			uint64_t cur_fsb = fsb + i;
			int is_zero = block_is_zero(blk, bsize);

			if (!is_zero) {
				if (!seg_active) {
					seg_start = cur_fsb;
					seg_active = 1;
				}
				seg_end_excl = cur_fsb + 1;
				zero_run = 0;

				/* Cap segment at SEG_MAX_BLOCKS (if non-zero) */
				if (SEG_MAX_BLOCKS > 0 &&
				    seg_end_excl - seg_start >= SEG_MAX_BLOCKS) {
					emit_segment(ctx, seg_start,
						seg_end_excl - seg_start,
						bsize, &seg_count);
					total_seg_bytes +=
						(seg_end_excl - seg_start) * (uint64_t)bsize;
					seg_active = 0;
					zero_run = 0;
				}
			} else {
				if (seg_active) {
					zero_run++;
					if (zero_run >= SEG_ZERO_GAP) {
						/* Segment break */
						emit_segment(ctx, seg_start,
							seg_end_excl - seg_start,
							bsize, &seg_count);
						total_seg_bytes +=
							(seg_end_excl - seg_start) * (uint64_t)bsize;
						seg_active = 0;
						zero_run = 0;
					}
				}
			}
		}

		fsb += got_blocks;

		uint64_t cur_gb = (fsb * bsize) >> 30;
		if (cur_gb > reported_gb) {
			recover_progress(ctx,
				"Pass 8: G4 seg-scan @%llu GB / %llu GB (%d segs, %.1f GB)",
				(unsigned long long)cur_gb,
				(unsigned long long)(total_bytes >> 30),
				seg_count,
				(double)total_seg_bytes / (1024.0*1024.0*1024.0));
			reported_gb = cur_gb;
		}
	}

	/* Flush trailing segment */
	if (seg_active) {
		emit_segment(ctx, seg_start,
			seg_end_excl - seg_start, bsize, &seg_count);
		total_seg_bytes += (seg_end_excl - seg_start) * (uint64_t)bsize;
	}

	free(buf);

	if (ctx->flags & RECOV_FLAG_VERBOSE)
		printf("Pass 8/G4: %d segments, total %.2f GB\n",
		       seg_count,
		       (double)total_seg_bytes / (1024.0*1024.0*1024.0));

	return seg_count;
}
