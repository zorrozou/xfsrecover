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

/* Index (0-based) of the earlier filesystem with this UUID, creating it;
 * -1 if the UUID is the current one, all-zero, or the table is full. */
int
recover_prev_uuid(recovery_context_t *ctx, const uuid_t *uuid)
{
	static const uuid_t zero;
	struct xfs_sb *sb = &ctx->mp->m_sb;

	if (ctx->cur_prev || !memcmp(uuid, &zero, sizeof(zero)) ||
	    !memcmp(uuid, &sb->sb_uuid, sizeof(*uuid)) ||
	    !memcmp(uuid, &sb->sb_meta_uuid, sizeof(*uuid)))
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

/* Choose the geometry of an earlier filesystem: candidates are the current
 * geometry, a surviving old superblock, and AG sizes solved from dinodes in
 * later AGs (an AG is at least 16 MiB, which rules out the spurious tiny
 * solutions).  The candidate placing the most dinodes at their own inode
 * positions wins. */
static const char *
choose_geometry(recovery_context_t *ctx, struct prev_fs *p,
		uint32_t *agblocks_out, uint32_t *agblklog_out)
{
	struct xfs_sb sbc = ctx->mp->m_sb, *sb = &sbc;
	sb->sb_inodesize = p->isize;
	sb->sb_inodelog = p->inodelog;
	sb->sb_inopblog = sb->sb_blocklog - p->inodelog;
	int isize = sb->sb_inodesize, bsize = sb->sb_blocksize;
	uint32_t inopblog = sb->sb_inopblog;
	uint64_t min_ag = (16ULL << 20) / bsize;
	size_t n = 0, max = min(p->ndinodes, (size_t)20000);
	uint64_t *ino = calloc(max + 1, sizeof(*ino)), *off = calloc(max + 1, sizeof(*off));
	char *buf = malloc(isize);
	struct { uint64_t agblocks; uint32_t log; const char *how; } cand[24];
	int ncand = 0;

	cand[ncand++] = (typeof(cand[0])){ sb->sb_agblocks, sb->sb_agblklog, "current" };
	if (p->have_sb)
		cand[ncand++] = (typeof(cand[0])){ p->sb.sb_agblocks, p->sb.sb_agblklog,
						   "old superblock" };
	/* sample evenly so every AG contributes */
	for (size_t i = 0; ino && off && buf && i < max; i++) {
		size_t j = p->ndinodes <= max ? i : i * (p->ndinodes / max);
		if (pread(ctx->device_fd, buf, isize, (off_t)p->dinodes[j]) != isize)
			continue;
		ino[n] = be64_to_cpu(((struct xfs_dinode *)buf)->di_ino);
		off[n++] = p->dinodes[j];
	}
	for (size_t i = 0; i < n && ncand < 24; i++) {
		uint64_t blk = off[i] / bsize;
		for (uint32_t L = ilog2_ceil(min_ag); L <= 32 && ncand < 24; L++) {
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
	int best = 0;
	uint64_t best_score = 0;
	for (int c = 0; c < ncand; c++) {
		uint64_t sc = geometry_score(sb, ino, off, n, cand[c].agblocks, cand[c].log);
		/* Power-of-two AG sizes that differ only in how many low inode
		 * bits they give the AG decode these inodes identically.  Ties go
		 * to a surviving superblock, then to the AG count closest to the
		 * mkfs default for a single device (4). */
		if (sc > best_score ||
		    (sc == best_score && sc && tie_rank(sb, &cand[c].agblocks, cand[c].how) <
		     tie_rank(sb, &cand[best].agblocks, cand[best].how))) {
			best_score = sc;
			best = c;
		}
	}
	free(ino);
	free(off);
	free(buf);
	*agblocks_out = cand[best].agblocks;
	*agblklog_out = cand[best].log;
	fprintf(stderr, "  geometry candidates: %d, best places %llu / %zu sampled dinodes\n",
		ncand, (unsigned long long)best_score, n);
	return cand[best].how;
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
	case XFS_DIR3_BLOCK_MAGIC:
		recover_dir_process(ctx, buf, agno, agbno);
		break;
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
