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

/* Length of the CRC-valid directory block starting at linear block blk, whose
 * first filesystem block is buf: an earlier filesystem may have used another
 * directory block size.  0 if no size verifies.  *full receives a malloc'd
 * copy of a block longer than one filesystem block. */
int
recover_prev_dir_len(recovery_context_t *ctx, char *buf, uint64_t blk, char **full)
{
	int bsize = ctx->mp->m_sb.sb_blocksize;
	*full = NULL;
	if (xfs_verify_cksum(buf, bsize, XFS_DIR3_DATA_CRC_OFF))
		return bsize;
	for (int len = bsize * 2; len <= 65536; len *= 2) {
		char *p = malloc(len);
		if (!p)
			return 0;
		if (pread(ctx->device_fd, p, len, (off_t)(blk * bsize)) == len &&
		    xfs_verify_cksum(p, len, XFS_DIR3_DATA_CRC_OFF)) {
			*full = p;
			return len;
		}
		free(p);
	}
	return 0;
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
recover_prev_block(recovery_context_t *ctx, const void *buf, uint64_t linear,
		   const uuid_t *uuid)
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
		if (!p->have_sb && sb.sb_blocksize == ctx->mp->m_sb.sb_blocksize &&
		    agb && linear % agb == 0 && linear / agb < sb.sb_agcount &&
		    sb.sb_agblklog <= 32 && (1ULL << sb.sb_agblklog) >= agb &&
		    sb.sb_dblocks <= (uint64_t)sb.sb_agcount * agb) {
			p->sb = sb;
			p->have_sb = 1;
		}
		return;
	}
	push_u64(&p->blocks, &p->nblocks, &p->cap_blocks, linear);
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

/* Choose the geometry of an earlier filesystem. */
static const char *
choose_geometry(recovery_context_t *ctx, struct prev_fs *p,
		uint32_t *agblocks_out, uint32_t *agblklog_out)
{
	struct xfs_sb sbc = ctx->mp->m_sb, *sb = &sbc;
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
		int len = recover_prev_dir_len(ctx, buf, linear, &full);
		if (len)
			recover_dir_process_len(ctx, full ? full : buf, len, agno, agbno);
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

int
recover_phys_dinode_prev(recovery_context_t *ctx, struct xfs_dinode *dip,
			 uint64_t byteoff);

int
recover_prev_fs_emit(recovery_context_t *ctx)
{
	struct xfs_mount *cur = ctx->mp;
	int total = 0;
	uint64_t bsize = cur->m_sb.sb_blocksize;

	for (int k = 0; k < ctx->nprev; k++) {
		struct prev_fs *p = &ctx->prev[k];
		if (!p->votes)
			continue;   /* no inode of it survived: nothing to anchor */
		struct xfs_mount pm = *cur;
		uint32_t agblocks, agblklog;
		uint64_t dblocks = cur->m_sb.sb_dblocks;
		const char *how = choose_geometry(ctx, p, &agblocks, &agblklog);
		if (p->have_sb && agblocks == p->sb.sb_agblocks) {
			dblocks = p->sb.sb_dblocks;
			pm.m_sb.sb_features_incompat = p->sb.sb_features_incompat;
			pm.m_sb.sb_features_ro_compat = p->sb.sb_features_ro_compat;
		}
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
			"geometry from %s: %u AGs x %u blocks\n", k + 1, p->ndinodes,
			p->nblocks, how, pm.m_sb.sb_agcount, agblocks);

		struct ns_save s = { .mp = &pm, .dir_index = p->dir_index };
		ns_swap(ctx, &s);
		ctx->cur_prev = k + 1;
		uint64_t before = ctx->stats.inodes_recovered;

		char *buf = malloc(bsize);
		for (size_t i = 0; buf && i < p->nblocks; i++)
			if (pread(ctx->device_fd, buf, bsize, (off_t)(p->blocks[i] * bsize)) ==
			    (ssize_t)bsize)
				prev_parse_block(ctx, buf, p->blocks[i]);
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
