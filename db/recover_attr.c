/*
 * C7: Symlink + xattr recovery (Pass 3 magic dispatch)
 *
 * Handles three magic types found in free space:
 *   XFS_SYMLINK_MAGIC     — remote symlink target path
 *   XFS_ATTR_LEAF_MAGIC   — V4 xattr leaf block (name+value pairs)
 *   XFS_ATTR3_LEAF_MAGIC  — V5 xattr leaf block
 *   XFS_ATTR3_RMT_MAGIC   — remote xattr value block
 */
#include "libxfs.h"
#include "recover.h"
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>

/* ─── Symlink processing ─── */

int
recover_symlink_process(recovery_context_t *ctx, void *buf,
			 xfs_agnumber_t agno, xfs_agblock_t agbno)
{
	struct xfs_mount *mp = ctx->mp;
	int bsize = mp->m_sb.sb_blocksize;
	uint32_t magic;
	char *path;
	int path_offset, path_len;
	int v5;
	char outpath[4096];
	int outfd;

	magic = be32_to_cpu(*(uint32_t *)buf);
	if (magic != XFS_SYMLINK_MAGIC)
		return 0;

	v5 = xfs_sb_version_hascrc(&mp->m_sb);

	if (v5) {
		struct xfs_dsymlink_hdr *hdr = (struct xfs_dsymlink_hdr *)buf;
		if ((ctx->flags & RECOV_FLAG_STRICT_VERIFY) &&
		    (memcmp(&hdr->sl_uuid, &mp->m_sb.sb_meta_uuid, sizeof(uuid_t)) ||
		     !xfs_verify_cksum(buf, bsize, XFS_SYMLINK_CRC_OFF))) return 0;
		path_offset = sizeof(struct xfs_dsymlink_hdr);
		path_len = be32_to_cpu(hdr->sl_bytes);
		if (path_len > XFS_SYMLINK_MAXLEN || path_len > bsize - path_offset)
			path_len = bsize - path_offset;
	} else {
		path_offset = 0;
		path_len = bsize;
		/* Find null terminator or end of block */
		for (int i = 0; i < bsize; i++) {
			if (((char *)buf)[i] == '\0') {
				path_len = i;
				break;
			}
		}
		if (path_len > XFS_SYMLINK_MAXLEN)
			path_len = XFS_SYMLINK_MAXLEN;
	}

	if (path_len <= 0)
		return 0;

	if (ctx->max_output_bytes && (ctx->stats.bytes_recovered >= ctx->max_output_bytes ||
	    (uint64_t)path_len + 1 > ctx->max_output_bytes - ctx->stats.bytes_recovered)) return 0;
	path = strndup((char *)buf + path_offset, path_len);
	if (!path) return -1;

	snprintf(outpath, sizeof(outpath),
		"%s/symlinks/symlink_%u_%u.txt",
		ctx->output_dir, agno, agbno);

	outfd = recover_open_output(outpath, 0644);
	if (outfd < 0) {
		free(path);
		return 0;
	}
	size_t emitted = strlen(path) + 1;
	int failed = write_all(outfd, path, emitted - 1) < 0 || write_all(outfd, "\n", 1) < 0;
	if (close(outfd) < 0) failed = 1;
	if (failed) { free(path); unlink(outpath); return -1; }
	ctx->stats.bytes_recovered += emitted;

	free(path);

	ctx->stats.chan[CHAN_C7]++;

		/* Register in unified manifest */
		{
			char relpath[512];
			char mname[256];
			snprintf(relpath, sizeof(relpath), "symlinks/symlink_%u_%u.txt",
				agno, agbno);
			snprintf(mname, sizeof(mname), "symlink_%u_%u", agno, agbno);
			manifest_add_file(ctx, RECOV_TYPE_C7, 0, mname, relpath, emitted);
		}

	if (ctx->flags & RECOV_FLAG_VERBOSE)
		printf("  C7: symlink at ag=%u agbno=%u -> %s\n",
			agno, agbno, outpath);

	return 1;
}

/* ─── Xattr leaf processing ─── */

int
recover_attr_leaf_process(recovery_context_t *ctx, void *buf,
			   xfs_agnumber_t agno, xfs_agblock_t agbno)
{
	struct xfs_mount *mp = ctx->mp;
	int bsize = mp->m_sb.sb_blocksize;
	uint16_t magic;
	int v5, hdr_size;
	int count, i;
	char outpath[4096];
	int outfd;
	int entries_out = 0;
	xfs_ino_t owner_ino = 0;

	magic = be16_to_cpu(*(uint16_t *)((char *)buf + 8));

	switch (magic) {
	case XFS_ATTR3_LEAF_MAGIC:  v5 = 1; break;
	case XFS_ATTR_LEAF_MAGIC:   v5 = 0; break;
	default: return 0;
	}

	if (v5) {
		struct xfs_attr3_leafblock *leaf = buf;
		if ((ctx->flags & RECOV_FLAG_STRICT_VERIFY) &&
		    (memcmp(&leaf->hdr.info.uuid, &mp->m_sb.sb_meta_uuid, sizeof(uuid_t)) ||
		     !xfs_verify_cksum(buf, bsize, XFS_ATTR3_LEAF_CRC_OFF))) return 0;
		count = be16_to_cpu(leaf->hdr.count);
		hdr_size = sizeof(struct xfs_attr3_leaf_hdr);
		/* M3/C1: V5 attr leaf carries owner in da3_blkinfo (offset 48) */
		owner_ino = be64_to_cpu(leaf->hdr.info.owner);
	} else {
		xfs_attr_leafblock_t *leaf = buf;
		count = be16_to_cpu(leaf->hdr.count);
		hdr_size = sizeof(xfs_attr_leaf_hdr_t);
	}

	if (count == 0 || count > (bsize - hdr_size) / sizeof(xfs_attr_leaf_entry_t))
		return 0;

	snprintf(outpath, sizeof(outpath),
		"%s/xattr/attr_%u_%u.txt",
		ctx->output_dir, agno, agbno);

	outfd = recover_open_output(outpath, 0644);
	if (outfd < 0)
		return 0;

	for (i = 0; i < count; i++) {
		xfs_attr_leaf_entry_t *entry;
		int nameidx;
		int flags;
		char *name;
		int namelen;

		entry = (xfs_attr_leaf_entry_t *)((char *)buf + hdr_size) + i;
		nameidx = be16_to_cpu(entry->nameidx);
		flags = entry->flags;

		if (nameidx >= bsize || nameidx < hdr_size + count * sizeof(*entry))
			continue;

		if (flags & XFS_ATTR_LOCAL) {
			/* Local — name and value inline, growing from bottom */
			xfs_attr_leaf_name_local_t *local;
			if (bsize - nameidx < offsetof(xfs_attr_leaf_name_local_t, nameval)) continue;
			local = (xfs_attr_leaf_name_local_t *)((char *)buf + nameidx);
			namelen = local->namelen;
			if (namelen == 0 || nameidx + offsetof(xfs_attr_leaf_name_local_t, nameval) + namelen + be16_to_cpu(local->valuelen) > bsize)
				continue;

			name = strndup((char *)local->nameval, namelen);
			if (!name) continue;
			dprintf(outfd, "[%d] %s (local, %u bytes)\n",
				i, name, be16_to_cpu(local->valuelen));
			free(name);
		} else {
			/* Remote — name inline, value in separate block */
			xfs_attr_leaf_name_remote_t *remote;
			if (bsize - nameidx < offsetof(xfs_attr_leaf_name_remote_t, name)) continue;
			remote = (xfs_attr_leaf_name_remote_t *)((char *)buf + nameidx);
			namelen = remote->namelen;
			if (namelen == 0 || nameidx + offsetof(xfs_attr_leaf_name_remote_t, name) + namelen > bsize)
				continue;

			name = strndup((char *)remote->name, namelen);
			if (!name) continue;
			dprintf(outfd, "[%d] %s (remote at blk %u, %u bytes)\n",
				i, name,
				be32_to_cpu(remote->valueblk),
				be32_to_cpu(remote->valuelen));
			free(name);
		}
		entries_out++;
	}

	close(outfd);

	ctx->stats.chan[CHAN_C7]++;

		/* Register in unified manifest with owner attribution (M3/C1) */
		{
			char relpath[512];
			snprintf(relpath, sizeof(relpath), "xattr/attr_%u_%u.txt",
				agno, agbno);
			manifest_add_file(ctx, RECOV_TYPE_C7, owner_ino,
				"xattr_leaf", relpath, 0);
		}

	if (ctx->flags & RECOV_FLAG_VERBOSE)
		printf("  C7: xattr leaf at ag=%u agbno=%u entries=%d owner=%llu\n",
			agno, agbno, entries_out,
			(unsigned long long)owner_ino);

	return 1;
}

/* ─── Remote xattr value ─── */

int
recover_attr_remote_process(recovery_context_t *ctx, void *buf,
			     xfs_agnumber_t agno, xfs_agblock_t agbno)
{
	struct xfs_mount *mp = ctx->mp;
	int bsize = mp->m_sb.sb_blocksize;
	uint32_t magic;
	char outpath[4096];
	int outfd;
	int v5;
	int data_offset;

	magic = be32_to_cpu(*(uint32_t *)buf);
	if (magic != XFS_ATTR3_RMT_MAGIC)
		return 0;

	v5 = xfs_sb_version_hascrc(&mp->m_sb);
	if (!v5) return 0;
	data_offset = sizeof(struct xfs_attr3_rmt_hdr);
	struct xfs_attr3_rmt_hdr *hdr = buf;
	if ((ctx->flags & RECOV_FLAG_STRICT_VERIFY) &&
	    (memcmp(&hdr->rm_uuid, &mp->m_sb.sb_meta_uuid, sizeof(uuid_t)) ||
	     !xfs_verify_cksum(buf, bsize, XFS_ATTR3_RMT_CRC_OFF))) return 0;
	uint32_t bytes = be32_to_cpu(hdr->rm_bytes);
	if (!bytes || bytes > bsize - data_offset) return 0;
	if (ctx->max_output_bytes && (ctx->stats.bytes_recovered >= ctx->max_output_bytes ||
	    bytes > ctx->max_output_bytes - ctx->stats.bytes_recovered)) return 0;
	snprintf(outpath, sizeof(outpath), "%s/xattr/rmt_%u_%u.bin", ctx->output_dir, agno, agbno);
	outfd = recover_open_output(outpath, 0644);
	if (outfd < 0) return -1;
	int failed = write_all(outfd, (char *)buf + data_offset, bytes) < 0;
	if (close(outfd) < 0) failed = 1;
	if (failed) { unlink(outpath); return -1; }
	ctx->stats.bytes_recovered += bytes;
	ctx->stats.chan[CHAN_C7]++;
	char relpath[512], name[128];
	snprintf(relpath, sizeof(relpath), "xattr/rmt_%u_%u.bin", agno, agbno);
	snprintf(name, sizeof(name), "xattr_fragment_offset_%u", be32_to_cpu(hdr->rm_offset));
	manifest_add_file(ctx, RECOV_TYPE_C7, be64_to_cpu(hdr->rm_owner), name, relpath, bytes);
	return 1;
}
