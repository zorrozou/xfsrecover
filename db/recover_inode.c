/*
 * C1: Inode-based recovery
 *
 * Multi-tier deletion classification:
 *   DEL_UNLINKED  — on per-AG unlinked list (almost certainly deleted)
 *   DEL_HIGH      — di_nlink == 0 && di_mode != 0
 *   DEL_MEDIUM    — di_mode == 0 but still has extent info
 *   DEL_LOW       — stale dinode copy found by the physical scan (G2)
 *   DEL_NONE      — live (allocated, linked), registered and skipped
 *
 * For deleted inodes, extracts extent maps and recovers data blocks
 * to the output directory.
 */
#include "libxfs.h"
#include "recover.h"
#include "recover_util.h"
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/stat.h>

/* ─── Deletion classification ─── */

/*
 * Sanity-verify a buffer purports to be an XFS dinode.
 * Returns 1 if accepted, 0 if rejected.
 *
 * Mirrors the conservative checks of libxfs/xfs_inode_buf.c::xfs_dinode_verify
 * but tolerates "deleted" inodes (di_mode == 0, di_nlink == 0).
 *
 * For V5 filesystems we additionally verify the di_uuid matches the FS UUID
 * and the di_ino matches the slot we read it from — these alone reject the
 * vast majority of mis-identified blocks (mkfs residue, journal blocks,
 * BMBT/dir/attr blocks that happen to land in an "inode chunk").
 */
static int
dinode_verify_fast(struct xfs_mount *mp, struct xfs_dinode *dip,
		   xfs_ino_t expected_ino)
{
	uint16_t magic;
	uint8_t  fmt, afmt, ver;
	uint16_t mode;

	magic = be16_to_cpu(dip->di_magic);
	if (magic != XFS_DINODE_MAGIC)
		return 0;

	ver = dip->di_version;
	if (ver < 1 || ver > 3)
		return 0;

	fmt = dip->di_format;
	if (fmt > XFS_DINODE_FMT_UUID + 2) /* tolerate META (=6) on new kernels */
		return 0;

	afmt = dip->di_aformat;
	/* afmt 0 (DEV) only for special files; LOCAL/EXTENTS/BTREE valid; tolerate UUID */
	if (afmt > XFS_DINODE_FMT_UUID + 2)
		return 0;

	/* di_forkoff in 8-byte units; cap at literal area size */
	if (dip->di_forkoff != 0) {
		int boff = (int)dip->di_forkoff << 3;
		int litino = XFS_LITINO(mp, dip->di_version);
		if (boff > litino)
			return 0;
	}

	/* mode sanity: either 0 (freed) or a recognized file type */
	mode = be16_to_cpu(dip->di_mode);
	if (mode != 0) {
		uint16_t type = mode & S_IFMT;
		if (type != S_IFREG && type != S_IFDIR && type != S_IFLNK &&
		    type != S_IFCHR && type != S_IFBLK && type != S_IFIFO &&
		    type != S_IFSOCK)
			return 0;
	}

	/* V3 (V5 FS): di_uuid + di_ino self-identify */
	if (ver == 3) {
		if (!xfs_verify_cksum((char *)dip, mp->m_sb.sb_inodesize, XFS_DINODE_CRC_OFF))
			return 0;
		if (xfs_sb_version_hascrc(&mp->m_sb)) {
			if (memcmp(&dip->di_uuid, &mp->m_sb.sb_meta_uuid,
				   sizeof(uuid_t)) != 0 &&
			    memcmp(&dip->di_uuid, &mp->m_sb.sb_uuid,
				   sizeof(uuid_t)) != 0)
				return 0;
		}
		if (be64_to_cpu(dip->di_ino) != expected_ino)
			return 0;
	}

	return 1;
}

/*
 * slot_free: SLOT_FREE when the inobt marks this slot free (only visited
 * with -r), SLOT_JOURNAL_UNLINKED when a committed log record newer than
 * the disk copy unlinked it.
 *
 * An allocated inode with links is live: it is never reported as deleted,
 * whatever its timestamps say.  Allocated inodes with nlink == 0 are
 * unlinked-but-not-yet-inactivated (open files, crash before inodegc).  A
 * free slot that still carries a mode or an extent count is a freed inode
 * whose core was not cleared (older kernels, interrupted inactivation).
 */
static int
classify_inode(struct xfs_dinode *dip, int slot_free)
{
	uint16_t di_mode = be16_to_cpu(dip->di_mode);
	uint64_t di_nlink = be32_to_cpu(dip->di_nlink);
	uint64_t di_nextents = dinode_get_nextents(dip);

	if (di_mode == 0)
		return di_nextents > 0 ? DEL_MEDIUM : DEL_NONE;

	if (slot_free == SLOT_JOURNAL_UNLINKED)
		return DEL_UNLINKED;
	if (slot_free)
		return DEL_HIGH;

	if (di_nlink == 0) {
		if (dip->di_next_unlinked != 0 &&
		    be32_to_cpu(dip->di_next_unlinked) != NULLAGINO)
			return DEL_UNLINKED;
		return DEL_HIGH;
	}
	return DEL_NONE;
}

/* ─── Extent walking (EXTENTS format) ─── */

/*
 * Walk inline extent list (XFS_DINODE_FMT_EXTENTS).
 * Extents are stored in di_u.di_bmbt starting at di_u offset.
 */
static int
walk_extents_inline(recovery_context_t *ctx,
		    recovered_inode_t *ri,
		    struct xfs_dinode *dip)
{
	struct xfs_mount *mp = ctx->mp;
	xfs_bmbt_rec_t *rec;
	int i, nrecs;

	nrecs = ri->nextents;
	if (nrecs > XFS_DFORK_MAXEXT(dip, mp, XFS_DATA_FORK)) {
		ri->mapping_incomplete = 1;
		nrecs = XFS_DFORK_MAXEXT(dip, mp, XFS_DATA_FORK);
	}

	if (nrecs <= 0)
		return 0;

	ri->extents = calloc(nrecs, sizeof(*ri->extents));
	if (!ri->extents) { ri->mapping_incomplete = 1; return -1; }

	rec = (xfs_bmbt_rec_t *)XFS_DFORK_PTR(dip, XFS_DATA_FORK);

	for (i = 0; i < nrecs; i++) {
		xfs_bmbt_irec_t irec;

		libxfs_bmbt_disk_get_all(&rec[i], &irec);

		ri->extents[i].startoff = irec.br_startoff;
		ri->extents[i].startblock = irec.br_startblock;
		ri->extents[i].blockcount = irec.br_blockcount;
		ri->extents[i].flag = irec.br_state;
		ri->n_extents++;
	}

	return 0;
}

/*
 * Walk extent B+tree (XFS_DINODE_FMT_BTREE).
 * Root is in di_u.di_bmbt.
 */
static int
walk_extents_btree_block(recovery_context_t *ctx,
			 recovered_inode_t *ri,
			 struct xfs_btree_block *block,
			 int level);

int
recover_bmdr_walk(recovery_context_t *ctx, recovered_inode_t *ri,
		  struct xfs_bmdr_block *root, int fork_size)
{
	struct xfs_mount *mp = ctx->mp;
	struct xfs_buf *bp;
	xfs_fsblock_t fsbno;

	if (fork_size < sizeof(*root)) { ri->mapping_incomplete = 1; return -1; }

	/* B3: reject a corrupt root level that would drive pathological
	 * recursion.  Real BMBTs are a few levels deep. */
	{
		int root_level = be16_to_cpu(root->bb_level);
		if (root_level < 0 || root_level > RECOV_BTREE_MAXLEVEL) {
			ri->mapping_incomplete = 1; return -1;
		}
	}

	/* Read the first btree block */
	if (be16_to_cpu(root->bb_level) == 0) {
		/* Root is a leaf — extents are embedded after root header */
		xfs_bmbt_rec_t *rec;
		int i, nrecs;
		int bmdr_maxrecs = xfs_bmdr_maxrecs(
			fork_size, 1);

		nrecs = be16_to_cpu(root->bb_numrecs);
		if (nrecs > bmdr_maxrecs) ri->mapping_incomplete = 1;
		nrecs = btree_clamp_numrecs(nrecs, bmdr_maxrecs);
		rec = (xfs_bmbt_rec_t *)((char *)root + sizeof(*root));

		ri->extents = calloc(nrecs, sizeof(*ri->extents));
		if (!ri->extents) { ri->mapping_incomplete = 1; return -1; }

		for (i = 0; i < nrecs; i++) {
			xfs_bmbt_irec_t irec;

			/* Convert bmdr (disk format in inode) to bmbt rec */
			{
				struct xfs_bmbt_rec tmp;
				memcpy(&tmp, &rec[i], sizeof(tmp));
				libxfs_bmbt_disk_get_all(&tmp, &irec);
			}

			ri->extents[i].startoff = irec.br_startoff;
			ri->extents[i].startblock = irec.br_startblock;
			ri->extents[i].blockcount = irec.br_blockcount;
			ri->extents[i].flag = irec.br_state;
			ri->n_extents++;
		}
		return 0;
	}

	/* Root is internal node — read children */
	{
		xfs_bmbt_ptr_t *pp;
		int i, nrecs;
		int bmdr_maxrecs;

		nrecs = be16_to_cpu(root->bb_numrecs);
		/* The in-inode bmdr root reserves a full-capacity key array
		 * (maxrecs keys) BEFORE the pointer array — exactly like an
		 * on-disk btree block.  The old hand-rolled math used nrecs,
		 * reading pointers from the middle of the key array on any
		 * non-full root -> garbage child fsblocks -> crash.  Use the
		 * canonical XFS_BMDR_PTR_ADDR with the bmdr geometry max. */
		bmdr_maxrecs = xfs_bmdr_maxrecs(
			fork_size, 0);
		if (nrecs > bmdr_maxrecs) ri->mapping_incomplete = 1;
		nrecs = btree_clamp_numrecs(nrecs, bmdr_maxrecs);
		pp = XFS_BMDR_PTR_ADDR(root, 1, bmdr_maxrecs);

		for (i = 0; i < nrecs; i++) {
			/* Compact bmdr pointers start after a 4-byte header and
			 * need not be 8-byte aligned. Avoid undefined aligned loads. */
			__be64 raw_pointer;
			memcpy(&raw_pointer, (char *)pp + i * sizeof(raw_pointer), sizeof(raw_pointer));
			fsbno = be64_to_cpu(raw_pointer);
			/* B2: skip corrupt child pointers. */
			if (!btree_fsbno_valid(mp, fsbno)) { ri->mapping_incomplete = 1; continue; }

			bp = read_meta_buf(mp,
				XFS_FSB_TO_DADDR(mp, fsbno),
				mp->m_bsize);
			if (!bp) { ri->mapping_incomplete = 1; continue; }

			walk_extents_btree_block(ctx, ri,
				(struct xfs_btree_block *)bp->b_addr,
				be16_to_cpu(root->bb_level) - 1);
			libxfs_putbuf(bp);
		}
	}

	return 0;
}

int
walk_extents_btree(recovery_context_t *ctx, recovered_inode_t *ri, struct xfs_dinode *dip)
{
	if (!recover_dinode_fork_valid(ctx->mp, dip)) {
		ri->mapping_incomplete = 1; return -1;
	}
	return recover_bmdr_walk(ctx, ri, (void *)XFS_DFORK_PTR(dip, XFS_DATA_FORK),
		XFS_DFORK_SIZE(dip, ctx->mp, XFS_DATA_FORK));
}

static int
walk_extents_btree_block(recovery_context_t *ctx,
			 recovered_inode_t *ri,
			 struct xfs_btree_block *block,
			 int level)
{
	struct xfs_mount *mp = ctx->mp;

	/* B3: depth/level guard against corrupt or cyclic btree pointers. */
	uint32_t magic = be32_to_cpu(block->bb_magic);
	if (level < 0 || level > RECOV_BTREE_MAXLEVEL ||
	    be16_to_cpu(block->bb_level) != level ||
	    (magic != XFS_BMAP_MAGIC && magic != XFS_BMAP_CRC_MAGIC) ||
	    (magic == XFS_BMAP_CRC_MAGIC &&
	     (be64_to_cpu(block->bb_u.l.bb_owner) != ri->ino ||
	      memcmp(&block->bb_u.l.bb_uuid, &mp->m_sb.sb_meta_uuid, sizeof(uuid_t))))) {
		ri->mapping_incomplete = 1;
		return -1;
	}

	if (magic == XFS_BMAP_CRC_MAGIC && (ctx->flags & RECOV_FLAG_STRICT_VERIFY) &&
	    !xfs_verify_cksum((char *)block, mp->m_sb.sb_blocksize, XFS_BTREE_LBLOCK_CRC_OFF)) {
		ctx->stats.crc_mismatches++;
		ri->mapping_incomplete = 1;
		return -1;
	}

	if (level == 0) {
		/* Leaf — collect extent records */
		xfs_bmbt_rec_t *rec;
		int i, nrecs;

		nrecs = be16_to_cpu(block->bb_numrecs);
		if (nrecs > xfs_bmbt_maxrecs(mp, mp->m_sb.sb_blocksize, 1))
			ri->mapping_incomplete = 1;
		nrecs = btree_clamp_numrecs(nrecs,
			xfs_bmbt_maxrecs(mp, mp->m_sb.sb_blocksize, 1));
		rec = XFS_BMBT_REC_ADDR(mp, block, 1);

		if (ri->n_extents > 1000000 - nrecs) {
			ri->mapping_incomplete = 1;
			return -1;
		}
		/* Grow extent array.  Use a temp: on realloc() failure the original
		 * buffer is NOT freed, so assigning directly would leak it AND leave
		 * ri->extents NULL while ri->n_extents is still non-zero — a later
		 * deref/free would crash.  Keep the old pointer on failure. */
		void *_new = realloc(ri->extents,
			(ri->n_extents + nrecs) * sizeof(*ri->extents));
		if (!_new) { ri->mapping_incomplete = 1; return -1; }
		ri->extents = _new;

		for (i = 0; i < nrecs; i++) {
			xfs_bmbt_irec_t irec;

			libxfs_bmbt_disk_get_all(&rec[i], &irec);

			ri->extents[ri->n_extents].startoff = irec.br_startoff;
			ri->extents[ri->n_extents].startblock = irec.br_startblock;
			ri->extents[ri->n_extents].blockcount = irec.br_blockcount;
			ri->extents[ri->n_extents].flag = irec.br_state;
			ri->n_extents++;
		}
	} else {
		/* Internal — recurse */
		xfs_bmbt_ptr_t *pp;
		int i, nrecs;

		nrecs = be16_to_cpu(block->bb_numrecs);
		if (nrecs > xfs_bmbt_maxrecs(mp, mp->m_sb.sb_blocksize, 0))
			ri->mapping_incomplete = 1;
		nrecs = btree_clamp_numrecs(nrecs,
			xfs_bmbt_maxrecs(mp, mp->m_sb.sb_blocksize, 0));
		pp = XFS_BMBT_PTR_ADDR(mp, block, 1,
			xfs_bmbt_maxrecs(mp, mp->m_sb.sb_blocksize, 0));

		for (i = 0; i < nrecs; i++) {
			struct xfs_buf *bp;
			xfs_fsblock_t fsbno;
			xfs_daddr_t daddr;

			/* Compact bmdr pointers start after a 4-byte header and
			 * need not be 8-byte aligned. Avoid undefined aligned loads. */
			__be64 raw_pointer;
			memcpy(&raw_pointer, (char *)pp + i * sizeof(raw_pointer), sizeof(raw_pointer));
			fsbno = be64_to_cpu(raw_pointer);
			/* B2: skip corrupt child pointers. */
			if (!btree_fsbno_valid(mp, fsbno)) { ri->mapping_incomplete = 1; continue; }
			daddr = XFS_FSB_TO_DADDR(mp, fsbno);

			bp = read_meta_buf(mp, daddr, mp->m_bsize);
			if (!bp) { ri->mapping_incomplete = 1; continue; }

			walk_extents_btree_block(ctx, ri,
				(struct xfs_btree_block *)bp->b_addr,
				level - 1);
			libxfs_putbuf(bp);
		}
	}

	return 0;
}

/* Realtime bitmap/summary and quota inodes are filesystem metadata.  Backup
 * superblocks do not record their numbers, so also recognise them by what
 * mkfs/quotacheck create: permission-less regular files in AG 0's first
 * inode chunk. */
static int
is_sb_metadata_inode(struct xfs_mount *mp, xfs_ino_t ino, uint16_t mode)
{
	const struct xfs_sb *sb = &mp->m_sb;
	if (ino == sb->sb_rbmino || ino == sb->sb_rsumino ||
	    ino == sb->sb_uquotino || ino == sb->sb_gquotino ||
	    ino == sb->sb_pquotino)
		return 1;
	return mode == S_IFREG && XFS_INO_TO_AGNO(mp, ino) == 0 &&
	       XFS_AGINO_TO_AGBNO(mp, XFS_INO_TO_AGINO(mp, ino)) <
	       XFS_AGINO_TO_AGBNO(mp, XFS_INO_TO_AGINO(mp, sb->sb_rootino == NULLFSINO ?
			XFS_AGINO_TO_INO(mp, 0, 64 * 64) : sb->sb_rootino)) +
	       (64 >> sb->sb_inopblog) + 1;
}

/* Parse a short-form (inline) directory of inode dir_ino: entries become
 * name records with dir_ino as parent.  historical: the data comes from an
 * old copy (journal), so its names never displace current ones.
 *   hdr: u8 count, u8 i8count, parent[4 or 8]
 *   entry: u8 namelen, u8 offset[2], name[namelen], [u8 ftype], ino[4|8] */
void
recover_sf_dir_parse(recovery_context_t *ctx, xfs_ino_t dir_ino,
		     const void *fork, int fork_size, int historical)
{
	const uint8_t *f = fork;
	if (fork_size < 6)
		return;
	uint8_t count = f[0], i8count = f[1];
	int hdr_size = i8count == 0 ? 6 : 10;
	int ino_sz = i8count == 0 ? 4 : 8;
	/* R3: filetype byte is gated on sb FTYPE, not CRC — a V4+ftype fs
	 * has filetype-bearing sf-dir entries. */
	int ft = xfs_sb_version_hasftype(&ctx->mp->m_sb) ? 1 : 0;
	if (fork_size < hdr_size)
		return;
	xfs_ino_t parent = 0;
	for (int b = 0; b < ino_sz; b++)
		parent = (parent << 8) | f[2 + b];
	if (!historical)
		recover_note_dotdot(ctx, dir_ino, parent);
	const uint8_t *p = f + hdr_size, *end = f + fork_size;
	for (int i = 0; i < count; i++) {
		if (p + 3 > end)
			break;
		uint8_t namelen = p[0];
		if (namelen == 0 || p + 3 + namelen + ft + ino_sz > end)
			break;
		xfs_ino_t child = 0;
		for (int b = 0; b < ino_sz; b++)
			child = (child << 8) | p[3 + namelen + ft + b];
		if (!memchr(p + 3, '/', namelen) && !memchr(p + 3, 0, namelen)) {
			int r = historical ?
				recover_dir_add_deleted(ctx, child, dir_ino,
					(const char *)p + 3, namelen) :
				recover_dir_add_entry(ctx, child, dir_ino,
					(const char *)p + 3, namelen);
			if (r)
				break;
		}
		p += 3 + namelen + ft + ino_sz;
	}
	if (ctx->flags & RECOV_FLAG_VERBOSE)
		printf("  C1: sf-dir ino=%llu count=%d%s\n", (unsigned long long)dir_ino,
			count, historical ? " (journal)" : "");
}

/* ─── Public API ─── */

/* Collect the names held by a directory inode: short-form entries, or the
 * data blocks of an extent/btree directory (single-fsblock dir blocks). */
void
recover_dir_inode_names(recovery_context_t *ctx, struct xfs_dinode *dip,
			xfs_ino_t ino)
{
	struct xfs_mount *mp = ctx->mp;
	uint64_t bsize = mp->m_sb.sb_blocksize;
	recovered_inode_t dir = { .ino = ino, .di_mode = be16_to_cpu(dip->di_mode),
		.di_size = be64_to_cpu(dip->di_size), .fmt = dip->di_format,
		.nextents = min(dinode_get_nextents(dip), (uint64_t)INT_MAX) };

	if (dir.fmt == XFS_DINODE_FMT_LOCAL)
		recover_inode_local(ctx, &dir, dip);
	else if (dir.di_size <= INT64_MAX) {
		if (dir.fmt == XFS_DINODE_FMT_EXTENTS)
			walk_extents_inline(ctx, &dir, dip);
		else if (dir.fmt == XFS_DINODE_FMT_BTREE)
			walk_extents_btree(ctx, &dir, dip);
		/* Data blocks occupy the logical range below the leaf offset;
		 * each directory block is (1 << dirblklog) filesystem blocks and
		 * is assembled from the extent map one filesystem block at a time. */
		uint64_t fsbs = 1ULL << mp->m_sb.sb_dirblklog;
		uint64_t nblk = min((dir.di_size + bsize - 1) / bsize, (32ULL << 30) / bsize);
		char *dbuf = malloc(bsize * fsbs);
		for (uint64_t d = 0; dbuf && d < nblk; d += fsbs) {
			uint64_t have = 0;
			for (uint64_t k = 0; k < fsbs; k++) {
				uint64_t lb = d + k, linear;
				for (int i = 0; i < dir.n_extents; i++) {
					recovered_extent_t *ex = &dir.extents[i];
					if (ex->flag != XFS_EXT_NORM || lb < ex->startoff ||
					    lb >= ex->startoff + ex->blockcount ||
					    !recover_extent_device_block(mp, ex->startblock,
							ex->blockcount, 0, &linear))
						continue;
					linear += lb - ex->startoff;
					if (pread(ctx->device_fd, dbuf + k * bsize, bsize,
						  (off_t)(linear * bsize)) == (ssize_t)bsize)
						have++;
					break;
				}
			}
			if (have != fsbs)
				continue;
			uint32_t magic = be32_to_cpu(*(__be32 *)dbuf);
			if (!(ctx->flags & RECOV_FLAG_STRICT_VERIFY) ||
			    recover_crc_ok(dbuf, bsize * fsbs, magic, 0))
				recover_dir_process_len(ctx, dbuf, bsize * fsbs, 0, d);
		}
		free(dbuf);
	}
	free(dir.extents);
	free(dir.local_data);
}

int
recover_inode_process(recovery_context_t *ctx,
		      struct xfs_dinode *dip,
		      xfs_ino_t ino,
		      xfs_agnumber_t agno,
		      uint32_t ag_offset,
		      uint32_t inode_index,
		      int slot_free)
{
	recovered_inode_t *ri;
	int tier;
	uint16_t di_mode;
	uint8_t di_fmt;

	/*
	 * Magic / version / forkoff / V5 di_uuid+di_ino self-identification.
	 * Reject blocks that don't actually look like a dinode — this filters
	 * mkfs residue, journal blocks, and stray BMBT/dir blocks that happen
	 * to land in an apparent inode chunk.
	 *
	 * In strict mode we reject; without it we still skip the obviously
	 * impossible (bad magic) but tolerate the rest for max recall.
	 */
	if (be16_to_cpu(dip->di_magic) != XFS_DINODE_MAGIC ||
	    !recover_dinode_fork_valid(ctx->mp, dip))
		return 0;

	if (ctx->flags & RECOV_FLAG_STRICT_VERIFY) {
		if (!dinode_verify_fast(ctx->mp, dip, ino))
			return 0;
	}

	di_mode = be16_to_cpu(dip->di_mode);
	di_fmt  = dip->di_format;

	/* M11: capture on-disk flush LSN for EVERY V3 inode we see — alive or
	 * deleted — so Pass 5 can decide whether journal replay should override.
	 * We do this before the DEL_NONE early-return below. */
	if (dip->di_version == 3) {
		uint64_t disk_lsn = be64_to_cpu(dip->di_lsn);
		recover_disk_lsn_record(ctx, ino, disk_lsn);
		ino_lsn_map_insert(&ctx->disk_generation, ino, be32_to_cpu(dip->di_gen));
	}

	/* Surviving parent directories provide names for recovered children.
	 * Do this before DEL_NONE: live directories are useful evidence too. */
	if (S_ISDIR(di_mode)) {
		if (slot_free == SLOT_ALLOCATED && be32_to_cpu(dip->di_nlink)) {
			recover_live_record(ctx, ino, be32_to_cpu(dip->di_gen));
			ino_lsn_map_insert(&ctx->live_dirs, ino, 1);
		}
		recover_dir_inode_names(ctx, dip, ino);
		return 0;
	}

	tier = classify_inode(dip, slot_free);
	if (tier == DEL_NONE) {
		if (di_mode && slot_free == SLOT_ALLOCATED)
			recover_live_record(ctx, ino, be32_to_cpu(dip->di_gen));
		/* Salvage mode exports live regular files and symlinks too: the
		 * filesystem cannot be mounted, so nothing is reachable otherwise. */
		if (!(ctx->flags & RECOV_FLAG_SALVAGE_ALL) ||
		    !(S_ISREG(di_mode) || S_ISLNK(di_mode)) ||
		    is_sb_metadata_inode(ctx->mp, ino, di_mode))
			return 0;
	}

	ri = calloc(1, sizeof(*ri));
	if (!ri)
		return -1;

	ri->ino = ino;
	ri->generation = be32_to_cpu(dip->di_gen);
	ri->agno = agno;
	ri->ag_offset = ag_offset;
	ri->inode_index = inode_index;
	ri->di_mode = di_mode;
	ri->di_size = be64_to_cpu(dip->di_size);
	ri->del_tier = tier;
	ri->fmt = di_fmt;
	ri->nextents = (int)min(dinode_get_nextents(dip), (uint64_t)INT_MAX);
	ri->is_rt = (be16_to_cpu(dip->di_flags) & XFS_DIFLAG_REALTIME) ? 1 : 0;

	/* Also stash on the recovered_inode for diagnostics */
	if (dip->di_version == 3)
		ri->di_lsn = be64_to_cpu(dip->di_lsn);

	if (tier != DEL_NONE)
		ctx->stats.inodes_deleted++;

	switch (tier) {
	case DEL_UNLINKED:
	case DEL_HIGH:
		ctx->stats.inodes_high_conf++;
		break;
	}

	if (ctx->flags & RECOV_FLAG_VERBOSE)
		printf("  C1: ino=%lu ag=%u off=%u idx=%u "
			"tier=%s mode=0%o size=%lu nextents=%d fmt=%d\n",
			(unsigned long)ino, agno, ag_offset, inode_index,
			del_tier_name(tier),
			(unsigned)di_mode,
			(unsigned long)ri->di_size,
			ri->nextents, di_fmt);

	/* Handle different data formats */
	switch (di_fmt) {
	case XFS_DINODE_FMT_EXTENTS:
		if (ri->nextents > 0) {
			walk_extents_inline(ctx, ri, dip);

		}
		break;

	case XFS_DINODE_FMT_BTREE:
		if (ri->nextents > 0) {
			walk_extents_btree(ctx, ri, dip);

		}
		break;

	case XFS_DINODE_FMT_LOCAL:
		/* Inline data — will be written separately */
		recover_inode_local(ctx, ri, dip);

		break;

	default:
		/* DEV format or unknown — nothing to recover */
		break;
	}

	ctx->stats.extents_recovered += ri->n_extents;

	/* Output to recovery file */
	recover_output_inode(ctx, ri);

	/* Cleanup */
	free(ri->extents);
	free(ri->local_data);
	free(ri->name);
	free(ri);

	return 0;
}

/* M4/D4 — interpret an inline (LOCAL format) data fork.
 *
 * For a regular file: it's just bytes (already handled by old path).
 * For a directory  : it's xfs_dir2_sf_hdr + entries.  We extract
 *                    (child_ino, name, parent_ino) into ctx->dir_entries.
 * For a symlink    : it's the raw target string.
 *
 * Returns 1 if we consumed the data as something semantic (dir/symlink)
 * and don't want it dumped as raw bytes; 0 to fall through to the old
 * "dump raw inline data" path.
 */
static int
recover_inode_local_semantic(recovery_context_t *ctx, recovered_inode_t *ri,
			     struct xfs_dinode *dip,
			     void *fork_ptr, int fork_size)
{
	uint16_t mode = ri->di_mode;
	uint16_t type = mode & S_IFMT;

	if (type == S_IFDIR) {
		recover_sf_dir_parse(ctx, ri->ino, fork_ptr, fork_size, 0);
		return 1;
	}

	if (type == S_IFLNK) {
		/* sf-symlink: fork data is the target path string, length = di_size */
		uint64_t target_len = ri->di_size;
		if (target_len == 0 || target_len > (uint64_t)fork_size) return 0;
		if (ctx->max_output_bytes && (ctx->stats.bytes_recovered >= ctx->max_output_bytes ||
		    target_len + 1 > ctx->max_output_bytes - ctx->stats.bytes_recovered)) return 1;

		char outpath[4096];
		snprintf(outpath, sizeof(outpath),
			"%s/symlinks/sf_ino%llu.txt",
			ctx->output_dir,
			(unsigned long long)ri->ino);
		int fd = recover_open_output(outpath, 0644);
		if (fd < 0) return 1;
		int failed = write_all(fd, fork_ptr, target_len) < 0 || write_all(fd, "\n", 1) < 0;
		if (close(fd) < 0) failed = 1;
		if (failed) { unlink(outpath); return 1; }
		ctx->stats.bytes_recovered += target_len + 1;
		ctx->stats.chan[CHAN_C7]++;
		{
			char relpath[512];
			snprintf(relpath, sizeof(relpath),
				"symlinks/sf_ino%llu.txt",
				(unsigned long long)ri->ino);
			manifest_add_file(ctx, RECOV_TYPE_C7, ri->ino,
				"sf_symlink", relpath, target_len + 1);
		}
		if (ctx->flags & RECOV_FLAG_VERBOSE)
			printf("  C1: sf-symlink ino=%llu len=%llu\n",
				(unsigned long long)ri->ino,
				(unsigned long long)target_len);
		return 1;
	}

	/* Regular file LOCAL — fall through to raw dump */
	return 0;
}

int
recover_inode_local(recovery_context_t *ctx,
		    recovered_inode_t *ri,
		    struct xfs_dinode *dip)
{
	struct xfs_mount *mp = ctx->mp;
	int fork_size;
	void *fork_ptr;
	int handled;

	fork_size = XFS_DFORK_SIZE(dip, mp, XFS_DATA_FORK);
	if (!recover_dinode_fork_valid(mp, dip) || fork_size <= 0)
		return 0;
	if (ri->di_size > (uint64_t)fork_size)
		return -1;
	fork_size = ri->di_size;
	fork_ptr = XFS_DFORK_PTR(dip, XFS_DATA_FORK);

	/* M4/D4: try semantic handlers (sf-dir / sf-symlink) first */
	handled = recover_inode_local_semantic(ctx, ri, dip, fork_ptr, fork_size);
	if (handled)
		return 0;

	/* Fall back to "dump as raw bytes" for regular files */
	ri->local_data = malloc(fork_size);
	if (!ri->local_data)
		return -1;
	memcpy(ri->local_data, fork_ptr, fork_size);
	ri->local_len = fork_size;
	return 0;
}
