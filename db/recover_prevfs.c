/*
 * Earlier filesystems on the same device (reformatted with mkfs.xfs).
 *
 * mkfs rewrites the superblocks, AG headers, a few btree roots, the root
 * inode chunk and the log; everything else of the old filesystem stays on
 * disk and is now free space of the new one.  The Pass 3 sweep therefore
 * sees the old inode chunks, directory blocks, rmapbt leaves and BMBT
 * blocks — but they carry the old filesystem UUID and use the old geometry
 * (AG size), so the normal channels reject or mis-decode them.
 *
 * The sweep records the positions of CRC-valid V5 structures of foreign
 * UUIDs.  Afterwards, for each such UUID:
 *   1. the old geometry comes from a surviving old superblock (backup SBs
 *      at old AG starts that the new layout did not overwrite), else from
 *      votes over (inode number, physical position) pairs of its dinodes,
 *      else the current geometry is assumed;
 *   2. the context is switched to that geometry and to a private inode
 *      namespace (live/recovered/name indexes, evidence store);
 *   3. directory blocks, rmapbt leaves and BMBT blocks are re-read and
 *      parsed, then the dinodes are processed exactly like stale G2 copies,
 *      then C8 rebuilds the rest from the collected evidence.
 * Only blocks that are free in the new filesystem are copied.  Outputs are
 * named files/prev<N>_* and carry "previous_fs" in the manifest.
 */
#include "libxfs.h"
#include "recover.h"
#include "recover_util.h"
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Does this UUID name another filesystem?  Not while reconstructing one,
 * and not with a fabricated superblock: its UUID is all zeros, so everything
 * would look foreign (and no geometry exists to rebuild it with). */
int
recover_uuid_foreign(recovery_context_t *ctx, const uuid_t *uuid)
{
	static const uuid_t zero;
	struct xfs_sb *sb = &ctx->mp->m_sb;

	if ((ctx->flags & RECOV_FLAG_RAW_SCAN) && !(ctx->flags & RECOV_FLAG_RAW_TRUSTED_SB))
		return 0;
	return !ctx->cur_prev && memcmp(uuid, &zero, sizeof(zero)) &&
	       memcmp(uuid, &sb->sb_uuid, sizeof(*uuid)) &&
	       memcmp(uuid, &sb->sb_meta_uuid, sizeof(*uuid));
}

/* Length of the CRC-valid block at byte offset byteoff, whose start is buf:
 * an earlier filesystem may have another block size.  0 if no size verifies.
 * *full receives a malloc'd copy when the caller asked for one. */
static int
prev_verified_len(recovery_context_t *ctx, const char *buf, int avail, uint64_t byteoff,
		  int crcoff, char **full)
{
	static char *big;   /* one read of the largest block, reused */
	int bsize = ctx->mp->m_sb.sb_blocksize, have = 0;
	if (full)
		*full = NULL;
	if (!big && !(big = malloc(65536)))
		return 0;
	for (int len = 512; len <= 65536; len *= 2) {
		const char *p = buf;
		if (len > avail) {
			/* read once, up to the largest size, then reuse */
			if (!have) {
				ssize_t got = pread(ctx->device_fd, big, 65536, (off_t)byteoff);
				have = got > 0 ? (int)got : -1;
			}
			if (have < len)
				return 0;
			p = big;
		}
		if (!xfs_verify_cksum((char *)p, len, crcoff))
			continue;
		if (full && len > avail) {
			char *copy = malloc(len);
			if (!copy)
				return 0;
			memcpy(copy, p, len);
			*full = copy;
		}
		(void)bsize;
		return len;
	}
	return 0;
}

/* A directory block: its size need not be a filesystem block. */
int
recover_prev_dir_len(recovery_context_t *ctx, char *buf, int avail, uint64_t byteoff, char **full)
{
	return prev_verified_len(ctx, buf, avail, byteoff, XFS_DIR3_DATA_CRC_OFF, full);
}

/* A btree block: its length is the block size of its filesystem. */
int
recover_prev_crc_len(recovery_context_t *ctx, const char *buf, int avail, uint64_t byteoff,
		     int crcoff)
{
	return prev_verified_len(ctx, buf, avail, byteoff, crcoff, NULL);
}

/* Index (0-based) of the earlier filesystem with this UUID, creating it;
 * -1 if the UUID is not foreign or the table is full.  Callers verify the
 * structure's CRC first, so damaged blocks cannot take a slot. */
int
recover_prev_uuid(recovery_context_t *ctx, const uuid_t *uuid)
{
	if (!recover_uuid_foreign(ctx, uuid))
		return -1;
	for (int i = 0; i < ctx->nprev; i++)
		if (!memcmp(uuid, &ctx->prev[i].uuid, sizeof(*uuid)))
			return i;
	if (ctx->nprev == PREV_MAX_FS)
		return -1;
	struct prev_fs *p = &ctx->prev[ctx->nprev];
	memset(p, 0, sizeof(*p));
	memcpy(&p->uuid, uuid, sizeof(*uuid));
	return ctx->nprev++;
}

static void
push_u64(uint64_t **arr, size_t *n, size_t *cap, uint64_t v)
{
	if (*n == *cap) {
		size_t c = *cap ? *cap * 2 : 1024;
		void *p = realloc(*arr, c * sizeof(**arr));
		if (!p)
			return;
		*arr = p;
		*cap = c;
	}
	(*arr)[(*n)++] = v;
}

/* Sweep callback for a V3 dinode whose UUID is not ours.  The CRC is the
 * only integrity evidence left, so it is mandatory. */
/* The inode size of a V3 dinode: the size its CRC covers.  The caller
 * guarantees avail readable bytes at dip.  Returns 0 if none verifies. */
int
recover_dinode_v3_size(const struct xfs_dinode *dip, int avail)
{
	if (dip->di_version != 3)
		return 0;
	for (int sz = 256; sz <= 2048 && sz <= avail; sz <<= 1)
		if (xfs_verify_cksum((char *)dip, sz, XFS_DINODE_CRC_OFF))
			return sz;
	return 0;
}

void
recover_prev_dinode(recovery_context_t *ctx, const struct xfs_dinode *dip,
		    uint64_t byteoff, int isize)
{
	if (dip->di_version != 3 || !dip->di_ino || !isize)
		return;
	int k = recover_prev_uuid(ctx, &dip->di_uuid);
	if (k < 0)
		return;
	struct prev_fs *p = &ctx->prev[k];
	if (!p->isize) {
		p->isize = isize;
		p->inodelog = __builtin_ctz(isize);
	} else if (p->isize != isize) {
		return;
	}
	p->votes++;
	push_u64(&p->dinodes, &p->ndinodes, &p->cap_dinodes, byteoff);
}

/* Sweep callback for a foreign-UUID metadata block (superblock, directory,
 * rmapbt or BMBT block). */
void
recover_prev_block(recovery_context_t *ctx, const void *buf, uint64_t byteoff,
		   const uuid_t *uuid, int blocklen)
{
	int k = recover_prev_uuid(ctx, uuid);
	if (k < 0)
		return;
	struct prev_fs *p = &ctx->prev[k];
	if (get_unaligned_be32((void *)buf) == XFS_SB_MAGIC) {
		struct xfs_sb sb;
		libxfs_sb_from_disk(&sb, (struct xfs_dsb *)buf);
		/* a backup SB sits at the start of one of its own AGs */
		uint64_t agb = sb.sb_agblocks;
		uint64_t agbytes = agb * sb.sb_blocksize;
		if (!p->have_sb && sb.sb_blocksize >= 512 && sb.sb_blocksize <= 65536 &&
		    !(sb.sb_blocksize & (sb.sb_blocksize - 1)) &&
		    agb && byteoff % agbytes == 0 && byteoff / agbytes < sb.sb_agcount &&
		    sb.sb_agblklog <= 32 && (1ULL << sb.sb_agblklog) >= agb &&
		    sb.sb_dblocks <= (uint64_t)sb.sb_agcount * agb) {
			p->sb = sb;
			p->have_sb = 1;
		}
		return;
	}
	if (blocklen)
		p->blocklen[__builtin_ctz(blocklen)]++;
	push_u64(&p->blocks, &p->nblocks, &p->cap_blocks, byteoff);
}

static uint32_t ilog2_ceil(uint64_t x);

/* ─── Earlier V4 filesystems ───
 * V4 blocks carry no UUID, inode number or CRC.  Under a V5 filesystem anything
 * with a V4 magic is foreign.  Under a V4 filesystem they look like its own,
 * so only a surviving superblock with another UUID and other geometry
 * (mkfs chose another AG size, or the old backups would be overwritten and the
 * geometry the same) moves them to the earlier filesystem. */
int
recover_prev_v4_applies(recovery_context_t *ctx)
{
	if ((ctx->flags & RECOV_FLAG_RAW_SCAN) && !(ctx->flags & RECOV_FLAG_RAW_TRUSTED_SB))
		return 0;
	return !ctx->cur_prev && xfs_sb_version_hascrc(&ctx->mp->m_sb);
}

static struct prev_fs *
prev_v4_slot(recovery_context_t *ctx)
{
	for (int i = 0; i < ctx->nprev; i++)
		if (ctx->prev[i].is_v4)
			return &ctx->prev[i];
	if (ctx->nprev == PREV_MAX_FS)
		return NULL;
	struct prev_fs *p = &ctx->prev[ctx->nprev++];
	memset(p, 0, sizeof(*p));
	p->is_v4 = 1;
	return p;
}

void
recover_prev_v4_dinode(recovery_context_t *ctx, uint64_t byteoff)
{
	struct prev_fs *p = prev_v4_slot(ctx);
	if (!p)
		return;
	p->votes++;
	p->v4_align |= byteoff;
	push_u64(&p->dinodes, &p->ndinodes, &p->cap_dinodes, byteoff);
}

void
recover_prev_v4_dirblock(recovery_context_t *ctx, uint64_t byteoff)
{
	struct prev_fs *p = ctx->cur_prev ? NULL : prev_v4_slot(ctx);
	if (p)
		push_u64(&p->blocks, &p->nblocks, &p->cap_blocks, byteoff);
}

/* A superblock copy of another V4 filesystem, at the start of one of its AGs? */
int
recover_prev_v4_sb(recovery_context_t *ctx, const void *buf, uint64_t byteoff)
{
	struct xfs_sb sb;
	if (ctx->cur_prev || !recover_uuid_foreign(ctx, &((const struct xfs_dsb *)buf)->sb_uuid))
		return 0;
	libxfs_sb_from_disk(&sb, (struct xfs_dsb *)buf);
	uint64_t agbytes = (uint64_t)sb.sb_agblocks * sb.sb_blocksize;
	if (XFS_SB_VERSION_NUM(&sb) != XFS_SB_VERSION_4 ||
	    sb.sb_blocksize < 512 || sb.sb_blocksize > 65536 ||
	    (sb.sb_blocksize & (sb.sb_blocksize - 1)) ||
	    sb.sb_inodesize < 256 || sb.sb_inodesize > 2048 ||
	    (sb.sb_inodesize & (sb.sb_inodesize - 1)) ||
	    !agbytes || byteoff % agbytes || byteoff / agbytes >= sb.sb_agcount ||
	    sb.sb_agblklog > 32 || (1ULL << sb.sb_agblklog) < sb.sb_agblocks ||
	    sb.sb_dblocks > (uint64_t)sb.sb_agcount * sb.sb_agblocks)
		return 0;
	struct prev_fs *p = prev_v4_slot(ctx);
	if (p && !p->have_sb) {
		p->sb = sb;
		p->have_sb = 1;
		memcpy(&p->uuid, &sb.sb_uuid, sizeof(uuid_t));
	}
	return 1;
}

/* Does this V4 directory use file-type bytes?  Without a superblock the entries
 * tell: the tag at the end of each entry holds the entry's own offset.  Returns
 * the number of entries; their inode numbers go to inos (up to max) if given. */
static int
v4_dir_entries(const unsigned char *b, int len, int ftype, uint64_t *inos, int max)
{
	int ok = 0;
	for (int off = 16; off + 12 <= len; ) {
		int tag0 = b[off] << 8 | b[off + 1];
		if (tag0 == 0xffff) {
			int skip = b[off + 2] << 8 | b[off + 3];
			if (skip < 8 || skip % 8)
				break;
			off += skip;
			continue;
		}
		int ent = (8 + 1 + b[off + 8] + !!ftype + 2 + 7) & ~7;
		if (off + ent > len || (b[off + ent - 2] << 8 | b[off + ent - 1]) != off)
			break;
		if (inos && ok < max)
			inos[ok] = get_unaligned_be64((void *)(b + off));
		ok++;
		off += ent;
	}
	return ok;
}

static int
cmp_u64(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
	return x < y ? -1 : x > y;
}

#define V4_MAX_ENTRIES 20000
#define V4_MAX_CAND    512

/* How many of the inode numbers point at a dinode under this AG size?
 * sorted[] holds the dinodes' byte offsets. */
static uint64_t
v4_score(const uint64_t *inos, size_t ninos, const uint64_t *sorted, size_t n,
	 uint64_t agblocks, int blocklog, int inodelog)
{
	uint32_t agblklog = ilog2_ceil(agblocks);
	uint32_t inopblog = blocklog - inodelog, bits = agblklog + inopblog;
	uint64_t hits = 0;
	if (bits >= 64)
		return 0;
	for (size_t i = 0; i < ninos; i++) {
		uint64_t agno = inos[i] >> bits, agino = inos[i] & ((1ULL << bits) - 1);
		uint64_t agbno = agino >> inopblog;
		uint64_t byte = ((agno * agblocks + agbno) << blocklog) +
			((agino & ((1ULL << inopblog) - 1)) << inodelog);
		if (agbno < agblocks && bsearch(&byte, sorted, n, sizeof(*sorted), cmp_u64))
			hits++;
	}
	return hits;
}

/* The AG size of a V4 filesystem whose superblocks are gone (mkfs zeroes the
 * secondaries of the filesystem it replaces).  Directory entries name inodes
 * and the dinodes are where the sweep found them: the right AG size connects
 * the two.  Candidates are the sizes mkfs derives from the device size and the
 * gaps between the groups of dinodes, as each AG has its inode chunks near its
 * start.  Returns the AG size in blocks, 0 if nothing connects them. */
static uint64_t
v4_infer_agblocks(recovery_context_t *ctx, struct prev_fs *p, const uint64_t *off, size_t n,
		  uint64_t devbytes, uint64_t prefer, int blocklog, int inodelog, uint64_t *score_out)
{
	uint64_t *sorted = malloc((n + 1) * sizeof(*sorted));
	uint64_t *inos = malloc(V4_MAX_ENTRIES * sizeof(*inos));
	uint64_t cand[V4_MAX_CAND], best = 0, best_score = 0;
	char *buf = malloc(4096);
	size_t ninos = 0;
	int ncand = 0;
	int with = 0, without = 0;

	*score_out = 0;
	if (!sorted || !inos || !buf || !n)
		goto out;
	memcpy(sorted, off, n * sizeof(*sorted));
	qsort(sorted, n, sizeof(*sorted), cmp_u64);
	for (size_t i = 0; i < p->nblocks && i < 200; i++)
		if (pread(ctx->device_fd, buf, 4096, (off_t)p->blocks[i]) == 4096) {
			with += v4_dir_entries((void *)buf, 4096, 1, NULL, 0);
			without += v4_dir_entries((void *)buf, 4096, 0, NULL, 0);
		}
	for (size_t i = 0; i < p->nblocks && ninos < V4_MAX_ENTRIES; i++)
		if (pread(ctx->device_fd, buf, 4096, (off_t)p->blocks[i]) == 4096) {
			int got = v4_dir_entries((void *)buf, 4096, with > without,
						 inos + ninos, V4_MAX_ENTRIES - ninos);
			ninos += min(got, (int)(V4_MAX_ENTRIES - ninos));
		}
	uint64_t min_ag = (16ULL << 20) >> blocklog, blocks = devbytes >> blocklog;
	/* first: a tie (AG sizes that are powers of two decode alike) keeps it */
	if (prefer)
		cand[ncand++] = prefer;
	for (uint64_t k = 1; k <= 128 && ncand + 3 <= V4_MAX_CAND; k++) {
		uint64_t a = blocks / k;
		if (a < min_ag)
			break;
		cand[ncand++] = a;
		cand[ncand++] = a + 1;
	}
	uint64_t group = sorted[0];
	for (size_t i = 1; i < n && ncand < V4_MAX_CAND; i++) {
		uint64_t gap = sorted[i] - sorted[i - 1];
		if (gap >= (1ULL << 24)) {
			/* start of another group of dinodes */
			uint64_t a = (sorted[i] - group) >> blocklog;
			if (a >= min_ag && a <= UINT32_MAX)
				cand[ncand++] = a;
			group = sorted[i];
		}
	}
	for (int c = 0; c < ncand; c++) {
		uint64_t sc = v4_score(inos, ninos, sorted, n, cand[c], blocklog, inodelog);
		if (sc > best_score) {
			best_score = sc;
			best = cand[c];
		}
	}
	*score_out = best_score;
	if (best_score * 2 < ninos)
		best = 0;
out:
	free(sorted);
	free(inos);
	free(buf);
	return best;
}

/* Change time of a V4 dinode in nanoseconds (bigtime does not exist on V4):
 * a test can create, reformat and recreate within one second. */
static int64_t
dinode_ctime_sec(const struct xfs_dinode *d)
{
	return (int64_t)(int32_t)be32_to_cpu(d->di_ctime.t_sec) * 1000000000 +
		be32_to_cpu(d->di_ctime.t_nsec);
}

/* Change time of a live inode of the current filesystem, 0 if unreadable. */
static int64_t
v4_ctime_sec(recovery_context_t *ctx, xfs_ino_t ino)
{
	struct xfs_mount *mp = ctx->mp;
	uint64_t agno = XFS_INO_TO_AGNO(mp, ino), agbno = XFS_INO_TO_AGBNO(mp, ino);
	uint64_t off = ((agno * mp->m_sb.sb_agblocks + agbno) << mp->m_sb.sb_blocklog) +
		((uint64_t)XFS_INO_TO_OFFSET(mp, ino) << mp->m_sb.sb_inodelog);
	char raw[256];
	if (ino == NULLFSINO || !ino || agno >= mp->m_sb.sb_agcount ||
	    pread(ctx->device_fd, raw, sizeof(raw), (off_t)off) != sizeof(raw) ||
	    be16_to_cpu(((struct xfs_dinode *)raw)->di_magic) != XFS_DINODE_MAGIC)
		return 0;
	return dinode_ctime_sec((struct xfs_dinode *)raw);
}

/* When the current filesystem was made, 0 if unknown. */
static int64_t
v4_born(recovery_context_t *ctx)
{
	struct xfs_sb *sb = &ctx->mp->m_sb;
	if (!sb->sb_rblocks) {
		int64_t t = v4_ctime_sec(ctx, sb->sb_rbmino);
		if (t > 0)
			return t;
	}
	return v4_ctime_sec(ctx, sb->sb_rootino);
}

/* Current V4 filesystem: the stale dinodes the sweep kept belong to the earlier
 * one when a surviving superblock or the directory entries show other
 * geometry. */
void
recover_prev_v4_take_hits(recovery_context_t *ctx)
{
	struct xfs_sb *cur = &ctx->mp->m_sb;
	struct prev_fs *p = NULL;
	for (int i = 0; i < ctx->nprev; i++)
		if (ctx->prev[i].is_v4)
			p = &ctx->prev[i];
	if (!p || xfs_sb_version_hascrc(cur) ||
	    ((ctx->flags & RECOV_FLAG_RAW_SCAN) && !(ctx->flags & RECOV_FLAG_RAW_TRUSTED_SB)))
		return;
	if (p->have_sb) {
		if ((uint64_t)p->sb.sb_agblocks * p->sb.sb_blocksize ==
		    (uint64_t)cur->sb_agblocks * cur->sb_blocksize &&
		    p->sb.sb_blocksize == cur->sb_blocksize &&
		    p->sb.sb_inodesize == cur->sb_inodesize)
			return;
	} else {
		size_t m = 0;
		uint64_t *off = malloc((ctx->dinode_hit_count + 1) * sizeof(*off)), sc = 0;
		off_t devend = lseek(ctx->device_fd, 0, SEEK_END);
		uint64_t devbytes = max((uint64_t)max(devend, (off_t)0), cur->sb_dblocks << cur->sb_blocklog);
		int64_t born = v4_born(ctx);
		for (size_t i = 0; off && i < ctx->dinode_hit_count; i++)
			if (!ctx->dinode_hits[i].home &&
			    dinode_ctime_sec((void *)ctx->dinode_hits[i].raw) < born)
				off[m++] = ctx->dinode_hits[i].byteoff;
		uint64_t a = off ? v4_infer_agblocks(ctx, p, off, m,
			devbytes, cur->sb_agblocks, cur->sb_blocklog,
			cur->sb_inodelog, &sc) : 0;
		free(off);
		/* older than the current filesystem: earlier ones whatever geometry
		 * decodes them; none found means there is nothing to separate */
		if (!m)
			return;
		p->v4_agblocks = a;
	}
	/* The current filesystem's own deleted inodes are in free space too.  It
	 * was made after every inode of the earlier one changed for the last
	 * time: an inode changed (created, written, unlinked) after the current
	 * filesystem was made is its own.  mkfs time is the change time of the
	 * realtime bitmap inode, which mkfs creates and nothing changes without
	 * a realtime device (the root directory changes with every entry). */
	int64_t born = v4_born(ctx);
	if (born <= 0)
		return;
	size_t kept = 0, nstay = 0;
	uint64_t *stay = malloc((ctx->dinode_hit_count + 1) * sizeof(*stay));
	if (!stay)
		return;
	for (size_t i = 0; i < ctx->dinode_hit_count; i++) {
		struct dinode_hit *h = &ctx->dinode_hits[i];
		struct xfs_dinode *d = (struct xfs_dinode *)h->raw;
		if (!h->home && d->di_version < 3 && dinode_ctime_sec(d) < born) {
			p->votes++;
			push_u64(&p->dinodes, &p->ndinodes, &p->cap_dinodes, h->byteoff);
			free(h->raw);
		} else {
			if (!h->home)
				stay[nstay++] = h->byteoff;
			ctx->dinode_hits[kept++] = *h;
		}
	}
	ctx->dinode_hit_count = kept;
	/* Directory blocks whose entries name the current filesystem's inodes
	 * (under its geometry) are its own: they would name the earlier
	 * filesystem's files wrongly. */
	qsort(stay, nstay, sizeof(*stay), cmp_u64);
	uint64_t inos[512];
	char *buf = malloc(4096);
	size_t nb = 0;
	for (size_t i = 0; buf && i < p->nblocks; i++) {
		int n = 0;
		if (pread(ctx->device_fd, buf, 4096, (off_t)p->blocks[i]) == 4096)
			n = v4_dir_entries((void *)buf, 4096, xfs_sb_version_hasftype(cur),
					   inos, 512);
		n = min(n, 512);
		uint64_t own = v4_score(inos, n, stay, nstay, cur->sb_agblocks,
					cur->sb_blocklog, cur->sb_inodelog);
		if (!n || own * 2 < (uint64_t)n)
			p->blocks[nb++] = p->blocks[i];
	}
	p->nblocks = nb;
	free(buf);
	free(stay);
}

static uint32_t
ilog2_ceil(uint64_t x)
{
	uint32_t r = 0;
	while ((1ULL << r) < x)
		r++;
	return r;
}

/* How many sampled dinodes sit exactly where their inode number says
 * under geometry (agblocks, agblklog)?  For a dinode with inode number I at
 * linear block B and slot S: agino slot == S, B == agno * agblocks + agbno. */
static uint64_t
geometry_score(struct xfs_sb *sb, const uint64_t *ino, const uint64_t *off,
	       size_t n, uint64_t agblocks, uint32_t agblklog)
{
	uint64_t bsize = sb->sb_blocksize, isize = sb->sb_inodesize, hits = 0;
	uint32_t inopblog = sb->sb_inopblog, bits = agblklog + inopblog;
	if (bits >= 64 || (1ULL << agblklog) < agblocks)
		return 0;
	for (size_t i = 0; i < n; i++) {
		uint64_t agno = ino[i] >> bits, agino = ino[i] & ((1ULL << bits) - 1);
		uint64_t agbno = agino >> inopblog;
		if (agbno < agblocks &&
		    (agino & ((1ULL << inopblog) - 1)) == (off[i] % bsize) / isize &&
		    agno * agblocks + agbno == off[i] / bsize)
			hits++;
	}
	return hits;
}

static uint64_t
tie_rank(const struct xfs_sb *sb, const uint64_t *agblocks, const char *how)
{
	uint64_t agcount = (sb->sb_dblocks + *agblocks - 1) / *agblocks;
	uint64_t dist = agcount > 4 ? agcount - 4 : 4 - agcount;
	return (strcmp(how, "old superblock") ? 1ULL << 40 : 0) + dist;
}

#define GEOM_MAX_CAND 24

/* Best (agblocks, agblklog) for dinodes with inode numbers ino[] at device
 * offsets off[]: candidates are the given ones plus AG sizes solved from
 * dinodes in later AGs (an AG is at least 16 MiB, which rules out spurious
 * tiny solutions).  The candidate placing the most dinodes at their own
 * inode positions wins.  Returns the name of the winner's source. */
static const char *
pick_geometry(const struct xfs_sb *sb, const uint64_t *ino, const uint64_t *off, size_t n,
	      uint64_t seed_blocks, uint32_t seed_log, const char *seed_how,
	      const struct xfs_sb *old, uint32_t *agblocks_out, uint32_t *agblklog_out,
	      uint64_t *score_out)
{
	uint64_t bsize = sb->sb_blocksize, min_ag = (16ULL << 20) / bsize;
	uint32_t inopblog = sb->sb_inopblog;
	struct { uint64_t agblocks; uint32_t log; const char *how; } cand[GEOM_MAX_CAND];
	int ncand = 0;

	if (seed_blocks)
		cand[ncand++] = (typeof(cand[0])){ seed_blocks, seed_log, seed_how };
	if (old)
		cand[ncand++] = (typeof(cand[0])){ old->sb_agblocks, old->sb_agblklog,
						   "old superblock" };
	for (size_t i = 0; i < n && ncand < GEOM_MAX_CAND; i++) {
		uint64_t blk = off[i] / bsize;
		for (uint32_t L = ilog2_ceil(min_ag); L <= 32 && ncand < GEOM_MAX_CAND; L++) {
			uint32_t bits = L + inopblog;
			uint64_t agno = ino[i] >> bits;
			uint64_t agbno = (ino[i] & ((1ULL << bits) - 1)) >> inopblog;
			if (!agno || blk < agbno || (blk - agbno) % agno)
				continue;
			uint64_t A = (blk - agbno) / agno;
			if (A < min_ag || A <= agbno || A > UINT32_MAX || ilog2_ceil(A) != L)
				continue;
			int dup = 0;
			for (int c = 0; c < ncand; c++)
				dup |= cand[c].agblocks == A;
			if (!dup)
				cand[ncand++] = (typeof(cand[0])){ A, L, "inode positions" };
		}
	}
	int best = -1;
	uint64_t best_score = 0;
	for (int c = 0; c < ncand; c++) {
		uint64_t sc = geometry_score(sb, ino, off, n, cand[c].agblocks, cand[c].log);
		/* Power-of-two AG sizes that differ only in how many low inode
		 * bits they give the AG decode these inodes identically.  Ties go
		 * to a surviving superblock, then to the AG count closest to the
		 * mkfs default for a single device (4). */
		if (best < 0 || sc > best_score ||
		    (sc == best_score && sc && tie_rank(sb, &cand[c].agblocks, cand[c].how) <
		     tie_rank(sb, &cand[best].agblocks, cand[best].how))) {
			best_score = sc;
			best = c;
		}
	}
	*score_out = best_score;
	if (best < 0)
		return NULL;
	*agblocks_out = cand[best].agblocks;
	*agblklog_out = cand[best].log;
	return cand[best].how;
}

/* The block size of an earlier filesystem.  Inode numbers and positions do not
 * tell: they only fix the AG size in bytes.  A surviving superblock says so; the
 * length a btree block's CRC covers is one block; else a regular file
 * occupies size/blocksize blocks, which the dinodes vote on (small files fit
 * any size, so ties go to the larger size; none at all keeps the current one). */
static int
prev_blocklog(recovery_context_t *ctx, struct prev_fs *p)
{
	int cur = ctx->mp->m_sb.sb_blocklog, best = -1;
	uint64_t votes[17] = { 0 }, top = 0;
	char *buf = malloc(p->isize);

	if (p->have_sb)
		return p->sb.sb_blocklog;
	for (int l = 9; l <= 16; l++)
		if (p->blocklen[l] > top) {
			top = p->blocklen[l];
			best = l;
		}
	if (best >= 0)
		return best;
	for (size_t i = 0; buf && i < p->ndinodes; i += max(p->ndinodes / 20000, (size_t)1)) {
		const struct xfs_dinode *d = (const void *)buf;
		if (pread(ctx->device_fd, buf, p->isize, (off_t)p->dinodes[i]) != p->isize ||
		    !S_ISREG(be16_to_cpu(d->di_mode)) || d->di_format != XFS_DINODE_FMT_EXTENTS)
			continue;
		uint64_t size = be64_to_cpu(d->di_size), nblocks = be64_to_cpu(d->di_nblocks);
		for (int l = 9; size && nblocks && l <= 16; l++)
			votes[l] += ((size + (1ULL << l) - 1) >> l) == nblocks;
	}
	free(buf);
	/* sizes that fit as well as the current one prove nothing */
	top = votes[cur];
	for (int l = 16; l >= 9; l--)
		if (votes[l] > top) {
			top = votes[l];
			best = l;
		}
	return best >= 0 ? best : cur;
}

/* Choose the geometry of an earlier filesystem. */
static const char *
choose_geometry(recovery_context_t *ctx, struct prev_fs *p, int blocklog,
		uint32_t *agblocks_out, uint32_t *agblklog_out)
{
	struct xfs_sb sbc = ctx->mp->m_sb, *sb = &sbc;
	uint64_t cur_agbytes = (uint64_t)sb->sb_agblocks * sb->sb_blocksize;
	sb->sb_blocklog = blocklog;
	sb->sb_blocksize = 1U << blocklog;
	sb->sb_agblocks = cur_agbytes >> blocklog;
	sb->sb_agblklog = ilog2_ceil(sb->sb_agblocks);
	sb->sb_inodesize = p->isize;
	sb->sb_inodelog = p->inodelog;
	sb->sb_inopblog = sb->sb_blocklog - p->inodelog;
	int isize = sb->sb_inodesize;
	size_t n = 0, max = min(p->ndinodes, (size_t)20000);
	uint64_t *ino = calloc(max + 1, sizeof(*ino)), *off = calloc(max + 1, sizeof(*off));
	char *buf = malloc(isize);
	uint64_t score = 0;

	/* sample evenly so every AG contributes */
	for (size_t i = 0; ino && off && buf && i < max; i++) {
		size_t j = p->ndinodes <= max ? i : i * (p->ndinodes / max);
		if (pread(ctx->device_fd, buf, isize, (off_t)p->dinodes[j]) != isize)
			continue;
		ino[n] = be64_to_cpu(((struct xfs_dinode *)buf)->di_ino);
		off[n++] = p->dinodes[j];
	}
	const char *how = pick_geometry(sb, ino, off, n, sb->sb_agblocks, sb->sb_agblklog,
		"current", p->have_sb ? &p->sb : NULL, agblocks_out, agblklog_out, &score);
	free(ino);
	free(off);
	free(buf);
	fprintf(stderr, "  geometry: best places %llu / %zu sampled dinodes\n",
		(unsigned long long)score, n);
	return how;
}

/* Raw mode without any superblock: everything known about the filesystem is
 * what its V3 dinodes say about themselves.  Each names its inode number and
 * UUID, and its CRC gives the inode size; their positions give the AG size.
 * A wrong AG size would decode extent maps to the wrong place, so if too few
 * dinodes agree the (explicit or fabricated) geometry stays and dinode copies
 * in the multi-AG address range are rejected by the extent checks as before.
 * Returns 1 if the geometry was replaced. */
int
recover_raw_infer_geometry(recovery_context_t *ctx)
{
	struct xfs_mount *mp = ctx->mp;
	struct xfs_sb *sb = &mp->m_sb;
	size_t n = 0, max = min(ctx->dinode_hit_count, (size_t)20000);
	uint64_t *ino = calloc(max + 1, sizeof(*ino)), *off = calloc(max + 1, sizeof(*off));
	char *buf = malloc(2048);
	uint64_t sizes[4] = { 0 }, score = 0;
	uuid_t uuid;
	int have_uuid = 0, replaced = 0;

	for (size_t i = 0; ino && off && buf && i < ctx->dinode_hit_count && n < max; i++) {
		uint64_t at = ctx->dinode_hits[i].byteoff;
		int avail = sb->sb_blocksize - at % sb->sb_blocksize;
		if (avail > 2048)
			avail = 2048;
		if (ctx->dinode_hits[i].home || pread(ctx->device_fd, buf, avail, (off_t)at) != avail)
			continue;
		const struct xfs_dinode *d = (const void *)buf;
		int sz = recover_dinode_v3_size(d, avail);
		if (!sz)
			continue;
		sizes[__builtin_ctz(sz) - 8]++;
		if (!have_uuid) {
			memcpy(&uuid, &d->di_uuid, sizeof(uuid));
			have_uuid = 1;
		} else if (memcmp(&uuid, &d->di_uuid, sizeof(uuid))) {
			continue;
		}
		ino[n] = be64_to_cpu(d->di_ino);
		off[n++] = at;
	}
	int isize = 0;
	for (int k = 0; k < 4; k++)
		if (sizes[k] && (!isize || sizes[k] > sizes[__builtin_ctz(isize) - 8]))
			isize = 256 << k;
	if (isize && n >= 8) {
		struct xfs_sb probe = *sb;
		probe.sb_inodesize = isize;
		probe.sb_inopblog = sb->sb_blocklog - __builtin_ctz(isize);
		uint32_t agblocks, agblklog;
		const char *how = pick_geometry(&probe, ino, off, n, sb->sb_agblocks,
			sb->sb_agblklog, "fabricated", NULL, &agblocks, &agblklog, &score);
		if (how && score * 10 >= n * 9) {
			sb->sb_inodesize = isize;
			sb->sb_inodelog = __builtin_ctz(isize);
			sb->sb_inopblog = probe.sb_inopblog;
			sb->sb_inopblock = sb->sb_blocksize / isize;
			sb->sb_agblocks = agblocks;
			sb->sb_agblklog = agblklog;
			sb->sb_agcount = (sb->sb_dblocks + agblocks - 1) / agblocks;
			mp->m_agino_log = agblklog + sb->sb_inopblog;
			memcpy(&sb->sb_uuid, &uuid, sizeof(uuid));
			memcpy(&sb->sb_meta_uuid, &uuid, sizeof(uuid));
			sb->sb_versionnum = (sb->sb_versionnum & ~XFS_SB_VERSION_NUMBITS) |
				XFS_SB_VERSION_5;
			sb->sb_features_incompat = XFS_SB_FEAT_INCOMPAT_FTYPE;
			ctx->flags |= RECOV_FLAG_RAW_TRUSTED_SB;
			fprintf(stderr, "raw mode: geometry from %llu / %zu V3 dinodes: %u AGs x %u blocks, "
				"%d-byte inodes\n", (unsigned long long)score, n, sb->sb_agcount,
				agblocks, isize);
			replaced = 1;
		}
	}
	free(ino);
	free(off);
	free(buf);
	if (!replaced) {
		fprintf(stderr, "raw mode: geometry not inferred (%zu dinode copies, %zu usable V3, "
			"best placement %llu); use -a/-b/-i if the filesystem had several AGs\n",
			ctx->dinode_hit_count, n, (unsigned long long)score);
		return 0;
	}
	/* the copies were cut to the fabricated inode size */
	for (size_t i = 0; i < ctx->dinode_hit_count; i++) {
		struct dinode_hit *h = &ctx->dinode_hits[i];
		char *raw = h->home ? NULL : malloc(sb->sb_inodesize);
		if (!raw)
			continue;
		if (h->byteoff % sb->sb_inodesize == 0 &&
		    pread(ctx->device_fd, raw, sb->sb_inodesize, (off_t)h->byteoff) ==
		    (ssize_t)sb->sb_inodesize) {
			free(h->raw);
			h->raw = raw;
		} else {
			free(raw);
			memset(h->raw, 0, 2);   /* misaligned under the real size: not a dinode */
		}
	}
	return 1;
}

/* Swap the per-filesystem namespaces between ctx and saved storage. */
struct ns_save {
	struct xfs_mount *mp;
	struct ino_lsn_map live, recovered, dir_index, disk_lsn, disk_gen;
	struct evidence_store evidence;
};

static void
ns_swap(recovery_context_t *ctx, struct ns_save *s)
{
	struct ns_save cur = { ctx->mp, ctx->live_inos, ctx->recovered_inos,
		ctx->dir_index, ctx->disk_lsn, ctx->disk_generation, ctx->evidence };
	ctx->mp = s->mp;
	ctx->live_inos = s->live;
	ctx->recovered_inos = s->recovered;
	ctx->dir_index = s->dir_index;
	ctx->disk_lsn = s->disk_lsn;
	ctx->disk_generation = s->disk_gen;
	ctx->evidence = s->evidence;
	*s = cur;
}

/* Parse one deferred metadata block of the earlier filesystem. */
static void
prev_parse_block(recovery_context_t *ctx, char *buf, uint64_t linear)
{
	struct xfs_mount *mp = ctx->mp;
	xfs_agnumber_t agno = linear / mp->m_sb.sb_agblocks;
	xfs_agblock_t agbno = linear % mp->m_sb.sb_agblocks;

	switch (get_unaligned_be32(buf)) {
	case XFS_DIR3_DATA_MAGIC:
	case XFS_DIR3_BLOCK_MAGIC: {
		char *full;
		int len = recover_prev_dir_len(ctx, buf, mp->m_sb.sb_blocksize,
					       linear * mp->m_sb.sb_blocksize, &full);
		if (len)
			recover_dir_process_len(ctx, full ? full : buf, len, agno, agbno);
		free(full);
		break;
	}
	case XFS_DIR2_DATA_MAGIC:
	case XFS_DIR2_BLOCK_MAGIC: {
		int len = mp->m_sb.sb_blocksize << mp->m_sb.sb_dirblklog;
		char *full = malloc(len);
		if (full && pread(ctx->device_fd, full, len,
				  (off_t)(linear * mp->m_sb.sb_blocksize)) == len)
			recover_dir_process_len(ctx, full, len, agno, agbno);
		free(full);
		break;
	}
	case XFS_RMAP_CRC_MAGIC:
		recover_rmap_stale_block(ctx, buf);
		break;
	case XFS_BMAP_CRC_MAGIC:
		recover_bmbt_process(ctx, (struct xfs_btree_block *)buf, agno, agbno);
		break;
	}
}

/* Describe an earlier V4 filesystem in pm: from its superblock, else what the
 * sweep saw.  Its inode size comes from the alignment of its dinodes. */
static void
prev_v4_describe(recovery_context_t *ctx, struct prev_fs *p, struct xfs_mount *pm)
{
	struct xfs_sb *sb = &pm->m_sb;
	int log = p->v4_align ? __builtin_ctzll(p->v4_align) : 8;
	sb->sb_versionnum = (sb->sb_versionnum & ~XFS_SB_VERSION_NUMBITS) | XFS_SB_VERSION_4;
	sb->sb_features_incompat = sb->sb_features_ro_compat = 0;
	sb->sb_features_compat = sb->sb_features_log_incompat = 0;
	sb->sb_features2 = sb->sb_bad_features2 = 0;
	if (p->have_sb) {
		sb->sb_versionnum = p->sb.sb_versionnum;
		sb->sb_features2 = sb->sb_bad_features2 = p->sb.sb_features2;
		sb->sb_dirblklog = p->sb.sb_dirblklog;
		p->isize = p->sb.sb_inodesize;
		p->inodelog = p->sb.sb_inodelog;
		return;
	}
	/* xfs_info defaults: 4 KiB directory blocks */
	sb->sb_dirblklog = sb->sb_blocklog < 12 ? 12 - sb->sb_blocklog : 0;
	p->inodelog = log < 8 ? 8 : log > 11 ? 11 : log;
	p->isize = 1 << p->inodelog;
	/* the file-type byte decides how directory entries are laid out */
	int with = 0, without = 0, len = 4096;
	char *buf = malloc(len);
	for (size_t i = 0; buf && i < p->nblocks && i < 100; i++) {
		if (pread(ctx->device_fd, buf, len, (off_t)p->blocks[i]) != len)
			continue;
		with += v4_dir_entries((void *)buf, len, 1, NULL, 0);
		without += v4_dir_entries((void *)buf, len, 0, NULL, 0);
	}
	free(buf);
	if (with > without)
		sb->sb_features2 = sb->sb_bad_features2 = XFS_SB_VERSION2_FTYPE;
	sb->sb_versionnum |= XFS_SB_VERSION_MOREBITSBIT | XFS_SB_VERSION_DIRV2BIT;
}

int
recover_phys_dinode_prev(recovery_context_t *ctx, struct xfs_dinode *dip,
			 uint64_t byteoff);

int
recover_prev_fs_emit(recovery_context_t *ctx)
{
	struct xfs_mount *cur = ctx->mp;
	int total = 0;

	ctx->scan_bsize = cur->m_sb.sb_blocksize;
	for (int k = 0; k < ctx->nprev; k++) {
		struct prev_fs *p = &ctx->prev[k];
		if (!p->votes)
			continue;   /* no inode of it survived: nothing to anchor */
		struct xfs_mount pm = *cur;
		uint32_t agblocks, agblklog;
		if (p->is_v4) {
			p->isize = p->have_sb ? p->sb.sb_inodesize : p->v4_align ?
				1 << min(max(__builtin_ctzll(p->v4_align), 8), 11) :
				cur->m_sb.sb_inodesize;
			p->inodelog = __builtin_ctz(p->isize);
		}
		int blocklog = prev_blocklog(ctx, p);
		uint64_t bsize = 1ULL << blocklog;
		/* it may have been larger than the current one */
		off_t devend = lseek(ctx->device_fd, 0, SEEK_END);
		uint64_t devbytes = max((uint64_t)max(devend, (off_t)0),
					cur->m_sb.sb_dblocks * cur->m_sb.sb_blocksize);
		uint64_t dblocks = devbytes >> blocklog;
		const char *how;
		if (p->is_v4) {
			uint64_t sc = 0;
			uint64_t a = p->have_sb ? p->sb.sb_agblocks : p->v4_agblocks;
			how = p->have_sb ? "old superblock" : "directory entries";
			if (!a)
				a = v4_infer_agblocks(ctx, p, p->dinodes, p->ndinodes, devbytes,
					(cur->m_sb.sb_agblocks * (uint64_t)cur->m_sb.sb_blocksize) >> blocklog,
					blocklog, p->inodelog, &sc);
			if (!a) {
				a = ((uint64_t)cur->m_sb.sb_agblocks * cur->m_sb.sb_blocksize) >> blocklog;
				how = "current";
			}
			agblocks = a;
			agblklog = p->have_sb ? p->sb.sb_agblklog : ilog2_ceil(a);
		} else {
			how = choose_geometry(ctx, p, blocklog, &agblocks, &agblklog);
		}
		if (p->have_sb && agblocks == p->sb.sb_agblocks) {
			dblocks = p->sb.sb_dblocks;
			pm.m_sb.sb_features_incompat = p->sb.sb_features_incompat;
			pm.m_sb.sb_features_ro_compat = p->sb.sb_features_ro_compat;
		}
		pm.m_sb.sb_blocklog = blocklog;
		pm.m_sb.sb_blocksize = bsize;
		pm.m_blkbb_log = blocklog - BBSHIFT;
		pm.m_bsize = bsize >> BBSHIFT;
		/* the earlier filesystem is V5 (it was found through V3 dinodes) */
		pm.m_sb.sb_inodesize = p->isize;
		pm.m_sb.sb_inodelog = p->inodelog;
		pm.m_sb.sb_inopblog = pm.m_sb.sb_blocklog - p->inodelog;
		pm.m_sb.sb_inopblock = pm.m_sb.sb_blocksize / p->isize;
		if (!xfs_sb_version_hascrc(&cur->m_sb)) {
			pm.m_sb.sb_versionnum = (pm.m_sb.sb_versionnum & ~XFS_SB_VERSION_NUMBITS) |
				XFS_SB_VERSION_5;
			if (!p->have_sb) {
				pm.m_sb.sb_features_incompat = XFS_SB_FEAT_INCOMPAT_FTYPE |
					XFS_SB_FEAT_INCOMPAT_SPINODES | 0x20 /* NREXT64 */;
				pm.m_sb.sb_features_ro_compat = XFS_SB_FEAT_RO_COMPAT_FINOBT |
					XFS_SB_FEAT_RO_COMPAT_RMAPBT | XFS_SB_FEAT_RO_COMPAT_REFLINK;
			}
		}
		if (p->is_v4)
			prev_v4_describe(ctx, p, &pm);
		pm.m_sb.sb_agblocks = agblocks;
		pm.m_sb.sb_agblklog = agblklog;
		pm.m_sb.sb_dblocks = dblocks;
		pm.m_sb.sb_agcount = (dblocks + agblocks - 1) / agblocks;
		pm.m_agino_log = agblklog + pm.m_sb.sb_inopblog;
		memcpy(&pm.m_sb.sb_uuid, &p->uuid, sizeof(uuid_t));
		memcpy(&pm.m_sb.sb_meta_uuid, &p->uuid, sizeof(uuid_t));
		pm.m_sb.sb_rootino = NULLFSINO;
		pm.m_sb.sb_rbmino = pm.m_sb.sb_rsumino = NULLFSINO;
		pm.m_sb.sb_uquotino = pm.m_sb.sb_gquotino = pm.m_sb.sb_pquotino = NULLFSINO;
		fprintf(stderr, "previous filesystem %d: %zu dinodes, %zu metadata blocks; "
			"geometry from %s: %u AGs x %u blocks of %llu bytes\n", k + 1, p->ndinodes,
			p->nblocks, how, pm.m_sb.sb_agcount, agblocks, (unsigned long long)bsize);

		struct ns_save s = { .mp = &pm, .dir_index = p->dir_index };
		ns_swap(ctx, &s);
		ctx->cur_prev = k + 1;
		uint64_t before = ctx->stats.inodes_recovered;

		char *buf = malloc(max(bsize, (uint64_t)p->isize));
		for (size_t i = 0; buf && i < p->nblocks; i++)
			if (pread(ctx->device_fd, buf, bsize, (off_t)p->blocks[i]) == (ssize_t)bsize)
				prev_parse_block(ctx, buf, p->blocks[i] / bsize);
		for (size_t i = 0; buf && i < p->ndinodes; i++) {
			int isize = pm.m_sb.sb_inodesize;
			if (pread(ctx->device_fd, buf, isize, (off_t)p->dinodes[i]) == isize)
				recover_phys_dinode_prev(ctx, (struct xfs_dinode *)buf,
							 p->dinodes[i]);
			recover_progress(ctx, "  previous fs %d: %zu / %zu dinodes", k + 1,
				i + 1, p->ndinodes);
		}
		free(buf);
		recover_evidence_emit(ctx);
		total += ctx->stats.inodes_recovered - before;

		ctx->cur_prev = 0;
		ns_swap(ctx, &s);
		p->dir_index = s.dir_index;
		ino_lsn_map_free(&s.live);
		ino_lsn_map_free(&s.recovered);
		ino_lsn_map_free(&s.disk_lsn);
		ino_lsn_map_free(&s.disk_gen);
		struct evidence_store keep = ctx->evidence;
		ctx->evidence = s.evidence;
		recover_evidence_free(ctx);
		ctx->evidence = keep;
	}
	return total;
}

void
recover_prev_free(recovery_context_t *ctx)
{
	for (int k = 0; k < ctx->nprev; k++) {
		free(ctx->prev[k].dinodes);
		free(ctx->prev[k].blocks);
		ino_lsn_map_free(&ctx->prev[k].dir_index);
	}
	ctx->nprev = 0;
}
