/*
 * C3: Orphan directory block recovery
 *
 * Directory blocks found in free space belong to deleted directories.
 * We extract directory entries (inode + filename) for correlation
 * with recovered inodes from C1/C2.
 */
#include "libxfs.h"
#include "recover.h"
#include <stdlib.h>
#include <string.h>
#include <stddef.h>

/* Round up to alignment (must be power of 2) */
static inline int
dir_round_up(int x, int align)
{
	return (x + align - 1) & ~(align - 1);
}

/* Compute directory data entry size for V4 (no filetype) */
static int
dir2_data_entsize(int namelen)
{
	return dir_round_up(offsetof(struct xfs_dir2_data_entry, name[0]) +
			namelen + sizeof(xfs_dir2_data_off_t),
			XFS_DIR2_DATA_ALIGN);
}

/* Compute directory data entry size for V5 (with filetype byte) */
static int
dir3_data_entsize(int namelen)
{
	return dir_round_up(offsetof(struct xfs_dir2_data_entry, name[0]) +
			namelen + sizeof(xfs_dir2_data_off_t) + sizeof(uint8_t),
			XFS_DIR2_DATA_ALIGN);
}

/* Store a name mapping for later correlation.
 * parent_ino: the dir inode that owned this block (V5 dir3 / short-form),
 * 0 if unknown (V4 / no owner).  The first name seen for an inode stays the
 * indexed one; later names are kept for completeness. */
int
recover_dir_add_entry(recovery_context_t *ctx, xfs_ino_t ino,
		      xfs_ino_t parent_ino, const char *name, int namelen)
{
	if (ctx->dir_entry_count >= ctx->dir_entry_cap) {
		int newcap = ctx->dir_entry_cap ? ctx->dir_entry_cap * 2 : 256;
		void *p = realloc(ctx->dir_entries,
				  newcap * sizeof(*ctx->dir_entries));
		if (!p)
			return -1;
		ctx->dir_entries = p;
		ctx->dir_entry_cap = newcap;
	}

	char *copy = malloc(namelen + 1);
	if (!copy)
		return -1;
	memcpy(copy, name, namelen);
	copy[namelen] = '\0';
	ctx->dir_entries[ctx->dir_entry_count].ino = ino;
	ctx->dir_entries[ctx->dir_entry_count].parent_ino = parent_ino;
	ctx->dir_entries[ctx->dir_entry_count].name = copy;
	ctx->dir_entry_count++;
	if (!ino_lsn_map_lookup(&ctx->dir_index, ino, NULL))
		ino_lsn_map_insert(&ctx->dir_index, ino, ctx->dir_entry_count);
	return 0;
}

/* Process a directory data or block block */
int
recover_dir_process(recovery_context_t *ctx, void *buf,
		     xfs_agnumber_t agno, xfs_agblock_t agbno)
{
	struct xfs_mount *mp = ctx->mp;
	uint32_t magic = be32_to_cpu(*(uint32_t *)buf);
	int hdr_size, offset, end;
	int has_ftype;
	int count = 0;
	xfs_ino_t parent_ino = 0;

	switch (magic) {
	case XFS_DIR3_DATA_MAGIC:
	case XFS_DIR3_BLOCK_MAGIC:
		if ((ctx->flags & RECOV_FLAG_STRICT_VERIFY) &&
		    (memcmp(&((struct xfs_dir3_data_hdr *)buf)->hdr.uuid, &mp->m_sb.sb_meta_uuid, sizeof(uuid_t)) ||
		     !xfs_verify_cksum(buf, mp->m_sb.sb_blocksize, XFS_DIR3_DATA_CRC_OFF))) return 0;
		hdr_size = sizeof(struct xfs_dir3_data_hdr);
		/* M3/C1: owner inode at xfs_dir3_blk_hdr.owner */
		parent_ino = be64_to_cpu(
			((struct xfs_dir3_data_hdr *)buf)->hdr.owner);
		break;
	case XFS_DIR2_DATA_MAGIC:
	case XFS_DIR2_BLOCK_MAGIC:
		hdr_size = sizeof(xfs_dir2_data_hdr_t);
		break;
	default:
		return 0;
	}

	/* R3: the per-entry filetype byte is gated on the sb FTYPE feature,
	 * NOT on CRC/V5.  A V4 fs formatted with ftype=1 (mkfs default) has
	 * dir2 magic BUT filetype-bearing entries — sizing entries by v5
	 * mis-parses the directory. */
	has_ftype = xfs_sb_version_hasftype(&mp->m_sb);

	end = mp->m_sb.sb_blocksize;
	if (magic == XFS_DIR2_BLOCK_MAGIC || magic == XFS_DIR3_BLOCK_MAGIC) {
		struct xfs_dir2_block_tail *tail = (void *)((char *)buf + end - sizeof(*tail));
		uint32_t leaf_count = be32_to_cpu(tail->count);
		if (leaf_count > (end - hdr_size - sizeof(*tail)) / sizeof(struct xfs_dir2_leaf_entry))
			return 0;
		end -= sizeof(*tail) + leaf_count * sizeof(struct xfs_dir2_leaf_entry);
	}
	offset = hdr_size;

	while (offset < end - 8) {
		xfs_dir2_data_entry_t *entry;
		xfs_dir2_data_unused_t *freeent;
		int entsize;

		/* Check for free/unused entry */
		if (be16_to_cpu(*(uint16_t *)((char *)buf + offset)) == 0xffff) {
			uint16_t flen;
			freeent = (xfs_dir2_data_unused_t *)((char *)buf + offset);
			flen = be16_to_cpu(freeent->length);
			/* Guard: a zero or undersized length never advances
			 * offset -> infinite loop; an overflowing length runs
			 * past the block.  xfs_dir2_data_unused_t is 6 bytes
			 * (freetag + length + tag).  Stop on corruption. */
			if (flen < 8 || (flen & 7) || offset + flen > end)
				break;
			offset += flen;
			continue;
		}

		entry = (xfs_dir2_data_entry_t *)((char *)buf + offset);

		/* Sanity check namelen */
		if (entry->namelen == 0 || entry->namelen > 255)
			break;

		entsize = has_ftype
			? dir3_data_entsize(entry->namelen)
			: dir2_data_entsize(entry->namelen);

		if (offset + entsize > end)
			break;

		/* Skip . and .. */
		if (!(entry->namelen == 1 && entry->name[0] == '.') &&
		    !(entry->namelen == 2 && !memcmp(entry->name, "..", 2)) &&
		    !memchr(entry->name, '/', entry->namelen) &&
		    !memchr(entry->name, 0, entry->namelen)) {
			xfs_ino_t ino = be64_to_cpu(entry->inumber);
			if (ino > 0) {
				recover_dir_add_entry(ctx, ino, parent_ino,
					(char *)entry->name, entry->namelen);
				count++;
			}
		}

		offset += entsize;
	}

	ctx->stats.chan[CHAN_C3]++;
	if (ctx->flags & RECOV_FLAG_VERBOSE && count > 0)
		printf("  C3: dir block ag=%u agbno=%u entries=%d parent=%llu\n",
			agno, agbno, count, (unsigned long long)parent_ino);

	return 0;
}
