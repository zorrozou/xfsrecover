/* Copy a recovered inode using XFS logical extent semantics. */
#include "recover.h"
#include "recover_util.h"
#include <errno.h>
#include <unistd.h>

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
	buf = malloc(bsize);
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
			size_t len = min(bsize, length - copied);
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
			do {
				got = pread(ri->is_rt ? ctx->rtdev_fd : ctx->device_fd,
					buf, len, linear * bsize + copied);
			} while (got < 0 && errno == EINTR);
			if (got != (ssize_t)len) { partial = 1; break; }
			if (write_all(fd, buf, len) < 0) {
				free(buf);
				return -1;
			}
			ctx->stats.bytes_recovered += len;
			ctx->stats.blocks_recovered++;
			copied += len;
		}
	}
	free(buf);
	if (ftruncate(fd, ri->di_size) < 0) return -1;
	if (partial) errno = EIO;
	return partial ? -1 : 0;
}
