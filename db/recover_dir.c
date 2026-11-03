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
	ctx->dir_entries[ctx->dir_entry_count].deleted = 0;
	ctx->dir_entries[ctx->dir_entry_count].stale_blk = ctx->in_free_space;
	ctx->dir_entry_count++;
	uint64_t idx;
	/* A live name beats a harvested (deleted) one for the same inode. */
	if (!ino_lsn_map_lookup(&ctx->dir_index, ino, &idx) ||
	    ctx->dir_entries[idx - 1].deleted)
		ino_lsn_map_insert(&ctx->dir_index, ino, ctx->dir_entry_count);
	return 0;
}

int
recover_dir_add_deleted(recovery_context_t *ctx, xfs_ino_t ino,
			xfs_ino_t parent_ino, const char *name, int namelen)
{
	uint64_t idx;
	int had = ino_lsn_map_lookup(&ctx->dir_index, ino, &idx);
	if (recover_dir_add_entry(ctx, ino, parent_ino, name, namelen))
		return -1;
	ctx->dir_entries[ctx->dir_entry_count - 1].deleted = 1;
	if (had)   /* keep whatever name was indexed first */
		ino_lsn_map_insert(&ctx->dir_index, ino, idx);
	return 0;
}

/* A directory whose ".." is itself is the root.  Backup superblocks do not
 * record the root inode, so learn it from the live directory tree. */
void
recover_note_dotdot(recovery_context_t *ctx, xfs_ino_t dir, xfs_ino_t dotdot)
{
	struct xfs_sb *sb = &ctx->mp->m_sb;
	if (dir && dir == dotdot && !ctx->in_free_space && !ctx->cur_prev &&
	    (sb->sb_rootino == NULLFSINO || sb->sb_rootino == 0))
		sb->sb_rootino = dir;
}

/* Is the would-be entry at off inside the unused region [ustart, uend)
 * a deleted directory entry?  Deleting an entry turns it into free space:
 * the first 4 bytes become freetag 0xffff + length and the region's tag
 * is written at its end, but the name, ftype and (except for the region's
 * first entry) the full inode number survive.  Returns the entry size or 0
 * and sets *ino; *ino_partial when the high half of the inode number was
 * overwritten and the filesystem needs more than 32 bits for inodes. */
static int
dir_deleted_entry(struct xfs_mount *mp, const uint8_t *buf, int off,
		  int ustart, int uend, int has_ftype, xfs_ino_t *ino,
		  int *ino_partial)
{
	if (off + 12 > uend)
		return 0;
	int namelen = buf[off + 8];
	if (!namelen)
		return 0;
	int entsize = has_ftype ? dir3_data_entsize(namelen) : dir2_data_entsize(namelen);
	if (off + entsize > uend)
		return 0;
	for (int i = 0; i < namelen; i++) {
		uint8_t c = buf[off + 9 + i];
		if (c < 0x20 || c == '/' || c == 0x7f)
			return 0;
	}
	if ((namelen == 1 && buf[off + 9] == '.') ||
	    (namelen == 2 && buf[off + 9] == '.' && buf[off + 10] == '.'))
		return 0;
	if (has_ftype) {
		uint8_t ft = buf[off + 9 + namelen];
		if (ft < 1 || ft > 7)
			return 0;
	}
	uint16_t tag = get_unaligned_be16((void *)(buf + off + entsize - 2));
	if (tag != off && tag != ustart)
		return 0;
	uint64_t v = get_unaligned_be64((void *)(buf + off));
	*ino_partial = 0;
	if (off == ustart) {
		v &= 0xffffffffULL;
		*ino_partial = ((uint64_t)mp->m_sb.sb_agcount <<
			(mp->m_sb.sb_agblklog + mp->m_sb.sb_inopblog)) > (1ULL << 32);
	}
	*ino = v;
	return entsize;
}

/* Collect deleted entries from one unused region of a data block. */
static int
dir_harvest_unused(recovery_context_t *ctx, const uint8_t *buf, int ustart,
		   int uend, int has_ftype, xfs_ino_t parent_ino)
{
	int found = 0;
	for (int off = ustart; off + 12 <= uend; ) {
		xfs_ino_t ino;
		int partial;
		int sz = dir_deleted_entry(ctx->mp, buf, off, ustart, uend,
					   has_ftype, &ino, &partial);
		if (!sz) {
			off += XFS_DIR2_DATA_ALIGN;
			continue;
		}
		if (!partial && ino) {
			recover_dir_add_deleted(ctx, ino, parent_ino,
				(const char *)buf + off + 9, buf[off + 8]);
			found++;
		}
		off += sz;
	}
	return found;
}

/* Process a directory data or block block of len bytes (one directory
 * block: sb_blocksize << sb_dirblklog). */
int
recover_dir_process_len(recovery_context_t *ctx, void *buf, int len,
			xfs_agnumber_t agno, xfs_agblock_t agbno)
{
	struct xfs_mount *mp = ctx->mp;
	uint32_t magic = be32_to_cpu(*(uint32_t *)buf);
	int hdr_size, offset, end;
	int has_ftype;
	int count = 0, deleted = 0;
	xfs_ino_t parent_ino = 0;

	switch (magic) {
	case XFS_DIR3_DATA_MAGIC:
	case XFS_DIR3_BLOCK_MAGIC:
		if ((ctx->flags & RECOV_FLAG_STRICT_VERIFY) &&
		    (memcmp(&((struct xfs_dir3_data_hdr *)buf)->hdr.uuid, &mp->m_sb.sb_meta_uuid, sizeof(uuid_t)) ||
		     !xfs_verify_cksum(buf, len, XFS_DIR3_DATA_CRC_OFF))) return 0;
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
	has_ftype = xfs_sb_version_hasftype(&mp->m_sb) ||
		magic == XFS_DIR3_DATA_MAGIC || magic == XFS_DIR3_BLOCK_MAGIC;

	end = len;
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
			deleted += dir_harvest_unused(ctx, buf, offset,
				offset + flen, has_ftype, parent_ino);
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

		/* V4 data blocks carry no owner, but block 0 of a directory
		 * starts with ".": its inode is the directory itself. */
		if (!parent_ino && entry->namelen == 1 && entry->name[0] == '.')
			parent_ino = be64_to_cpu(entry->inumber);
		if (parent_ino && entry->namelen == 2 && !memcmp(entry->name, "..", 2))
			recover_note_dotdot(ctx, parent_ino, be64_to_cpu(entry->inumber));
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
	if (ctx->flags & RECOV_FLAG_VERBOSE && (count > 0 || deleted > 0))
		printf("  C3: dir block ag=%u agbno=%u entries=%d deleted=%d parent=%llu\n",
			agno, agbno, count, deleted, (unsigned long long)parent_ino);

	return 0;
}

int
recover_dir_process(recovery_context_t *ctx, void *buf,
		    xfs_agnumber_t agno, xfs_agblock_t agbno)
{
	return recover_dir_process_len(ctx, buf, ctx->mp->m_sb.sb_blocksize, agno, agbno);
}

/* Names from a directory block reconstructed out of a journal buffer item
 * (have_hdr: the first 128 bytes, with magic and owner, were logged).
 * Live and deleted entries are both found by their self-describing shape
 * (tag == own offset); all are recorded as historical names. */
void
recover_dir_harvest_logged(recovery_context_t *ctx, const void *buf, int bsize,
			   int have_hdr)
{
	const uint8_t *b = buf;
	int start = 0;
	xfs_ino_t owner = 0;
	if (have_hdr) {
		switch (get_unaligned_be32((void *)b)) {
		case XFS_DIR3_DATA_MAGIC:
		case XFS_DIR3_BLOCK_MAGIC:
			owner = get_unaligned_be64((void *)(b + 40));   /* dir3_blk_hdr.owner */
			start = sizeof(struct xfs_dir3_data_hdr);
			break;
		case XFS_DIR2_DATA_MAGIC:
		case XFS_DIR2_BLOCK_MAGIC:
			start = sizeof(xfs_dir2_data_hdr_t);
			break;
		default:
			return;
		}
	}
	int has_ftype = xfs_sb_version_hasftype(&ctx->mp->m_sb);
	/* V4 blocks carry no owner, but block 0 starts with "." = itself */
	if (have_hdr && !owner && start + 10 <= bsize && b[start + 8] == 1 &&
	    b[start + 9] == '.')
		owner = get_unaligned_be64((void *)(b + start));
	for (int off = start; off + 12 <= bsize; ) {
		xfs_ino_t ino;
		int partial;
		/* ustart -1: no entry here is the head of a free region */
		int sz = dir_deleted_entry(ctx->mp, b, off, -1, bsize, has_ftype,
					   &ino, &partial);
		if (!sz) {
			off += XFS_DIR2_DATA_ALIGN;
			continue;
		}
		if (ino && !partial && !(ino >> 56))
			recover_dir_add_deleted(ctx, ino, owner,
				(const char *)b + off + 9, b[off + 8]);
		off += sz;
	}
}
