/* Copy a recovered inode using XFS logical extent semantics. */
#include "recover.h"
#include "recover_util.h"
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <string.h>

#define PREFETCH_BYTES (8U << 20)

/* Read one block again, bypassing the page cache.  A failed buffered read
 * fails the whole page-cache folio, which can be many blocks around one bad
 * sector, so good blocks next to a bad one read as errors.  The direct
 * descriptors are opened on first use and kept for the rest of the run. */
static ssize_t
pread_direct(recovery_context_t *ctx, int rt, char *dst, size_t n, off_t off)
{
	static int fds[2] = { -2, -2 };
	static char *aligned;
	const char *path = rt ? ctx->rtdevice_path : ctx->device_path;
	if (fds[rt] == -2)
		fds[rt] = path ? open(path, O_RDONLY | O_DIRECT) : -1;
	if (fds[rt] < 0 || n > 65536 || off % 512 ||
	    (!aligned && posix_memalign((void **)&aligned, 4096, 65536)))
		return -1;
	size_t len = (n + 511) & ~(size_t)511;
	ssize_t got = pread(fds[rt], aligned, len, off);
	if (got < (ssize_t)n)
		return -1;
	memcpy(dst, aligned, n);
	return n;
}

/* Ask the kernel to start reading the first data of a file that will be
 * copied soon (callers walk candidates in device order). */
void
recover_prefetch_inode(recovery_context_t *ctx, const recovered_inode_t *ri)
{
	uint64_t bsize = ctx->mp->m_sb.sb_blocksize, linear, budget = PREFETCH_BYTES;
	for (int i = 0; i < ri->n_extents && budget; i++) {
		const recovered_extent_t *ex = &ri->extents[i];
		if (ex->flag != XFS_EXT_NORM || (uint64_t)ex->startoff * bsize >= ri->di_size ||
		    !recover_extent_device_block(ctx->mp, ex->startblock, ex->blockcount,
						 ri->is_rt, &linear))
			continue;
		uint64_t n = min(ex->blockcount * bsize, budget);
		posix_fadvise(ri->is_rt ? ctx->rtdev_fd : ctx->device_fd, linear * bsize, n,
			      POSIX_FADV_WILLNEED);
		budget -= n;
	}
}

/* The caller supplies a new, empty output file. Return -1 for a partial
 * result (bad mapping, I/O failure or quota); never count unread bytes. */
int
recover_write_inode_data(recovery_context_t *ctx, recovered_inode_t *ri, int fd)
{
	uint64_t bsize = ctx->mp->m_sb.sb_blocksize, previous_end = 0;
	int partial = ri->mapping_incomplete;
	char *buf;
	if (!bsize || ri->di_size > INT64_MAX) {
		errno = EINVAL;
		return -1;
	}
	if (ri->fmt == XFS_DINODE_FMT_LOCAL) {
		uint64_t len = ri->di_size;
		if (len > ri->local_len || (len && !ri->local_data)) {
			errno = EINVAL;
			return -1;
		}
		if (ctx->max_output_bytes && (ctx->stats.bytes_recovered >=
		    ctx->max_output_bytes || len > ctx->max_output_bytes -
		    ctx->stats.bytes_recovered)) {
			errno = EDQUOT;
			return -1;
		}
		if (write_all(fd, ri->local_data, len) < 0)
			return -1;
		ctx->stats.bytes_recovered += len;
		return 0;
	}
	if (ri->is_rt && ctx->rtdev_fd < 0) {
		errno = ENODEV;
		return -1;
	}
	/* Contiguous extents are copied in large reads, not block by block. */
	uint64_t bufsz = bsize >= (1U << 20) ? bsize : (1U << 20) / bsize * bsize;
	buf = malloc(bufsz);
	if (!buf) return -1;
	for (int i = 0; i < ri->n_extents; i++) {
		recovered_extent_t *ex = &ri->extents[i];
		uint64_t linear, fileoff, length;
		if (!recover_extent_device_block(ctx->mp, ex->startblock,
				ex->blockcount, ri->is_rt, &linear) ||
		    ex->startoff > INT64_MAX / bsize ||
		    ex->blockcount > INT64_MAX / bsize - ex->startoff ||
		    ex->startoff < previous_end ||
		    (ex->flag != XFS_EXT_NORM && ex->flag != XFS_EXT_UNWRITTEN)) {
			partial = 1;
			continue;
		}
		previous_end = ex->startoff + ex->blockcount;
		fileoff = ex->startoff * bsize;
		if (fileoff >= ri->di_size) continue; /* speculative preallocation */
		length = min(ex->blockcount * bsize, ri->di_size - fileoff);
		/* Unwritten extents read as zero, regardless of old disk contents. */
		if (ex->flag == XFS_EXT_UNWRITTEN) continue;
		if (lseek(fd, fileoff, SEEK_SET) < 0) { partial = 1; break; }
		for (uint64_t copied = 0; copied < length; ) {
			size_t len = min(bufsz, length - copied);
			ssize_t got;
			if (ctx->max_output_bytes) {
				uint64_t used = ctx->stats.bytes_recovered;
				if (used >= ctx->max_output_bytes) {
					partial = 1;
					break;
				}
				if (len > ctx->max_output_bytes - used) {
					len = ctx->max_output_bytes - used;
					partial = 1;
				}
			}
			int dev = ri->is_rt ? ctx->rtdev_fd : ctx->device_fd;
			/* let the kernel fetch the next chunks while this one is
			 * written out (keeps several reads in flight) */
			if (copied + len < length)
				posix_fadvise(dev, linear * bsize + copied + len,
					min(length - copied - len, (uint64_t)PREFETCH_BYTES),
					POSIX_FADV_WILLNEED);
			do {
				got = pread(dev, buf, len, linear * bsize + copied);
			} while (got < 0 && errno == EINTR);
			size_t good = len;
			if (got != (ssize_t)len) {
				/* Salvage block by block; unreadable blocks stay holes
				 * and are not counted as recovered. */
				good = 0;
				for (size_t b = 0; b < len; b += bsize) {
					size_t n = min((size_t)bsize, len - b);
					off_t at = linear * bsize + copied + b;
					ssize_t r = pread(dev, buf + b, n, at);
					if (r != (ssize_t)n)
						r = pread_direct(ctx, ri->is_rt, buf + b, n, at);
					if (r < 0)
						recover_read_errors++;
					if (r == (ssize_t)n)
						good += n;
					else
						memset(buf + b, 0, n);
				}
				if (good != len)
					partial = 1;
			}
			if (write_all(fd, buf, len) < 0) {
				free(buf);
				return -1;
			}
			ctx->stats.bytes_recovered += good;
			ctx->stats.blocks_recovered += (good + bsize - 1) / bsize;
			copied += len;
		}
	}
	free(buf);
	if (ftruncate(fd, ri->di_size) < 0) return -1;
	/* Holes, unwritten extents and skipped ranges must stay holes even on
	 * output filesystems that preallocate around sequential writes. */
	uint64_t data_end = 0;
	for (int i = 0; i <= ri->n_extents; i++) {
		uint64_t start = i < ri->n_extents ? ri->extents[i].startoff * bsize : ri->di_size;
		if (i < ri->n_extents && (ri->extents[i].flag != XFS_EXT_NORM ||
					  ri->extents[i].startoff > INT64_MAX / bsize))
			continue;
		if (start > ri->di_size)
			start = ri->di_size;
		if (start > data_end)
			fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
				  data_end, start - data_end);
		if (i < ri->n_extents)
			data_end = max(data_end, min(ri->di_size,
				(ri->extents[i].startoff + ri->extents[i].blockcount) * bsize));
	}
	if (partial) errno = EIO;
	return partial ? -1 : 0;
}

/* Estimate EOF for a mapping without an authoritative size (RMAP rebuild,
 * reconstructed deleted files).  Unwritten and post-EOF preallocated space
 * reads as zero, and the page cache zero-fills the EOF block past i_size,
 * so the last non-zero byte of the last written blocks bounds the size.
 * Scans back at most 256 blocks; returns the end of the last written
 * extent if those are all zero (a file that genuinely ends in zeros). */
/* End of the last written extent: an estimated size can be at most this. */
uint64_t
recover_mapped_end(recovery_context_t *ctx, const recovered_inode_t *ri)
{
	uint64_t end = 0;
	for (int i = 0; i < ri->n_extents; i++)
		if (ri->extents[i].flag == XFS_EXT_NORM)
			end = max(end, (uint64_t)(ri->extents[i].startoff +
					ri->extents[i].blockcount));
	return end * ctx->mp->m_sb.sb_blocksize;
}

uint64_t
recover_estimate_eof(recovery_context_t *ctx, const recovered_inode_t *ri)
{
	uint64_t bsize = ctx->mp->m_sb.sb_blocksize, end = 0;
	for (int i = 0; i < ri->n_extents; i++)
		if (ri->extents[i].flag == XFS_EXT_NORM)
			end = max(end, (uint64_t)(ri->extents[i].startoff +
					ri->extents[i].blockcount));
	unsigned char *buf = end ? malloc(bsize) : NULL;
	if (!buf)
		return end * bsize;
	for (uint64_t fb = end, steps = 0; fb-- > 0 && steps < 256; steps++) {
		uint64_t linear = 0;
		int mapped = 0;
		for (int i = 0; i < ri->n_extents && !mapped; i++) {
			const recovered_extent_t *ex = &ri->extents[i];
			if (ex->flag == XFS_EXT_NORM && fb >= ex->startoff &&
			    fb < ex->startoff + ex->blockcount &&
			    recover_extent_device_block(ctx->mp, ex->startblock,
				ex->blockcount, ri->is_rt, &linear)) {
				linear += fb - ex->startoff;
				mapped = 1;
			}
		}
		if (!mapped || pread(ri->is_rt ? ctx->rtdev_fd : ctx->device_fd, buf,
				     bsize, linear * bsize) != (ssize_t)bsize)
			continue;
		uint64_t used = bsize;
		while (used && !buf[used - 1])
			used--;
		if (used) {
			free(buf);
			return fb * bsize + used;
		}
	}
	free(buf);
	return end * bsize;
}

/* Does a mapping without an inode belong to a directory or a remote
 * symlink rather than a regular file?  Directory forks keep leaf/free
 * blocks at XFS_DIR2_LEAF_OFFSET (32 GiB) and above; the first data block
 * of a directory or symlink starts with a known magic. */
int
recover_mapping_is_metadata(recovery_context_t *ctx, const recovered_inode_t *ri)
{
	uint64_t bsize = ctx->mp->m_sb.sb_blocksize;
	uint64_t leaf_blk = (32ULL << 30) / bsize;
	const recovered_extent_t *first = NULL;
	for (int i = 0; i < ri->n_extents; i++) {
		if (ri->extents[i].startoff >= leaf_blk)
			return 1;
		if (!first || ri->extents[i].startoff < first->startoff)
			first = &ri->extents[i];
	}
	uint64_t linear;
	char buf[8];
	if (!first || first->flag != XFS_EXT_NORM || first->startoff ||
	    !recover_extent_device_block(ctx->mp, first->startblock,
			first->blockcount, ri->is_rt, &linear) ||
	    pread(ri->is_rt ? ctx->rtdev_fd : ctx->device_fd, buf, sizeof(buf),
		  (off_t)(linear * bsize)) != sizeof(buf))
		return 0;
	switch (get_unaligned_be32(buf)) {
	case XFS_DIR2_BLOCK_MAGIC: case XFS_DIR3_BLOCK_MAGIC:
	case XFS_DIR2_DATA_MAGIC:  case XFS_DIR3_DATA_MAGIC:
	case XFS_SYMLINK_MAGIC:
		return 1;
	}
	return 0;
}
