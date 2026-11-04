/*
 * G2 — stale dinode copies (Pass 7)
 *
 * The Pass 3 sweep (free space, or the whole device in raw mode) collects
 * every plausible dinode with a non-empty data fork; the internal log is
 * scanned here as well.  For each candidate:
 *   1. Verify magic + version + UUID + di_ino self-id (rejects 99% of garbage).
 *   2. Skip if the same incarnation (ino + generation) is still live or was
 *      already recovered by an authoritative channel (Pass 2 / 5 / 6).
 *   3. Otherwise, treat it as a stale-but-readable copy:
 *      - extract extent map (EXTENTS / BTREE / LOCAL via existing C1 code path)
 *      - mark del_tier = DEL_LOW (lowest confidence — bytes might be reused)
 *      - run through recover_output_inode with a "_stale.recovered" suffix.
 *
 * Why this catches things the structured passes miss:
 *   - Journal physical region: XFS logs full inode buffer dumps as raw bytes
 *     in iclog records. Even after clean umount commits the journal, the byte
 *     pattern often survives until the next allocation rolls over the ring.
 *   - inobt-forgotten chunks: when an inode chunk is wholly free, XFS may
 *     return it to the BNO tree. The chunk is no longer indexed by inobt, but
 *     individual inode bytes can survive until the underlying blocks get
 *     reallocated and overwritten.
 *   - Old fs / mkfs residue: stale dinode patterns from an earlier filesystem
 *     that match the current sb_uuid (rare but possible after re-mkfs).
 *
 * Caveats this pass does NOT magic-fix:
 *   - extent map points to physical blocks that may have been reallocated to
 *     other (live) files. The byte content read out is whatever now sits at
 *     those physical addresses — not guaranteed to be the original file's
 *     content. We label as DEL_LOW so users know the content is "best-effort".
 *   - clean rm + clean umount with xfs_inode_uninit() will have zeroed the
 *     dinode magic itself, so this pass finds NOTHING in that scenario. This
 *     is XFS by design — the only recovery path is RMAP-aware (M9 G1) which
 *     also fails when rm releases rmap records.
 */
#include "libxfs.h"
#include "recover.h"
#include "recover_util.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/types.h>

/* Match the dinode_verify_fast logic from recover_inode.c — keep it simple
 * and conservative.  The magic+UUID+ino self-id alone reject the vast bulk
 * of garbage. */
static int
phys_dinode_plausible(recovery_context_t *ctx, struct xfs_dinode *dip,
		      uint64_t expected_ino_hint)
{
	struct xfs_mount *mp = ctx->mp;
	uint16_t magic;
	uint8_t  ver;
	uint16_t mode;

	magic = be16_to_cpu(dip->di_magic);
	if (magic != XFS_DINODE_MAGIC)
		return 0;

	ver = dip->di_version;
	if (!recover_dinode_fork_valid(mp, dip))
		return 0;

	if (dip->di_format > XFS_DINODE_FMT_UUID + 2)
		return 0;
	if (dip->di_aformat > XFS_DINODE_FMT_UUID + 2)
		return 0;

	mode = be16_to_cpu(dip->di_mode);
	if (mode != 0) {
		uint16_t type = mode & S_IFMT;
		if (type != S_IFREG && type != S_IFDIR && type != S_IFLNK &&
		    type != S_IFCHR && type != S_IFBLK && type != S_IFIFO &&
		    type != S_IFSOCK)
			return 0;
	}

	/* For V3, di_uuid must match the FS UUID; di_ino must match expected
	 * derived from physical position (passed as hint).
	 *
	 * R1 raw mode: when the on-disk SB was invalid/foreign we have no
	 * trustworthy FS UUID, so skip the UUID match and rely on
	 * magic+version+di_ino+mode alone. This is weaker (a few false hits
	 * possible) but the only way to recover XFS dinode remnants from a
	 * reformatted device. */
	if (ver == 3) {
		if ((ctx->flags & RECOV_FLAG_STRICT_VERIFY) &&
		    !xfs_verify_cksum((char *)dip, mp->m_sb.sb_inodesize, XFS_DINODE_CRC_OFF)) {
			ctx->stats.crc_mismatches++; return 0;
		}
		if ((!(ctx->flags & RECOV_FLAG_RAW_SCAN) ||
		     (ctx->flags & RECOV_FLAG_RAW_TRUSTED_SB)) &&
		    xfs_sb_version_hascrc(&mp->m_sb)) {
			if (memcmp(&dip->di_uuid, &mp->m_sb.sb_meta_uuid,
				   sizeof(uuid_t)) != 0 &&
			    memcmp(&dip->di_uuid, &mp->m_sb.sb_uuid,
				   sizeof(uuid_t)) != 0)
				return 0;
		}
		uint64_t self_ino = be64_to_cpu(dip->di_ino);
		if (self_ino == 0)
			return 0;
		/* For physical-scan hits, the dinode buffer's di_ino MUST be
		 * self-consistent with itself.  We don't strictly require it
		 * to match the physical position because journal-region copies
		 * sit at arbitrary places. */
		(void)expected_ino_hint;
	}
	return 1;
}

/* Inode number of a dinode found at device byte offset byteoff.  V3 inodes
 * self-identify; V1/V2 inodes have no di_ino, so derive it from the position
 * (exact for chunk-resident inodes, deterministic for stray copies). */
static xfs_ino_t
phys_dinode_ino(struct xfs_mount *mp, struct xfs_dinode *dip, uint64_t byteoff)
{
	if (dip->di_version >= 3)
		return be64_to_cpu(dip->di_ino);
	uint64_t bsize = mp->m_sb.sb_blocksize;
	uint64_t ag_bytes = (uint64_t)mp->m_sb.sb_agblocks * bsize;
	xfs_agnumber_t agno = byteoff / ag_bytes;
	uint64_t agbyte = byteoff % ag_bytes;
	return XFS_AGINO_TO_INO(mp, agno,
		(xfs_agino_t)(agbyte / bsize) * (bsize / mp->m_sb.sb_inodesize) +
		(agbyte % bsize) / mp->m_sb.sb_inodesize);
}

/* Sweep callback: keep a private copy of a dinode worth examining later.
 * Freed inodes with an empty fork are the common case and are dropped. */
/* Keep a private copy of a plausible dinode for Pass 7.  id is a device
 * byte offset, or the inode number when home is set. */
static void
dinode_store(recovery_context_t *ctx, const void *buf, uint64_t id, int home, int check)
{
	struct xfs_dinode *dip = (struct xfs_dinode *)buf;
	int isize = ctx->mp->m_sb.sb_inodesize;

	if (check && !phys_dinode_plausible(ctx, dip, 0))
		return;
	if (!dinode_get_nextents(dip) &&
	    !(dip->di_format == XFS_DINODE_FMT_LOCAL && dip->di_size))
		return;
	if (ctx->dinode_hit_count == ctx->dinode_hit_cap) {
		size_t cap = ctx->dinode_hit_cap ? ctx->dinode_hit_cap * 2 : 256;
		void *p = realloc(ctx->dinode_hits, cap * sizeof(*ctx->dinode_hits));
		if (!p)
			return;
		ctx->dinode_hits = p;
		ctx->dinode_hit_cap = cap;
	}
	char *raw = malloc(isize);
	if (!raw)
		return;
	memcpy(raw, buf, isize);
	ctx->dinode_hits[ctx->dinode_hit_count++] = (struct dinode_hit){ id, raw, home };
}

/* Sweep callback: byteoff is a real device offset and buf holds the rest of
 * its filesystem block.  A CRC-valid V3 dinode with another UUID belongs to
 * an earlier filesystem; freed inodes with an empty fork are dropped. */
void
recover_dinode_hit(recovery_context_t *ctx, const void *buf, uint64_t byteoff)
{
	const struct xfs_dinode *dip = buf;
	int isize = ctx->mp->m_sb.sb_inodesize, bsize = ctx->mp->m_sb.sb_blocksize;

	/* a V5 filesystem has no older dinodes of its own */
	if ((dip->di_version == 1 || dip->di_version == 2) && recover_prev_v4_applies(ctx)) {
		if (dip->di_format > XFS_DINODE_FMT_BTREE ||
		    !(be16_to_cpu(dip->di_mode) & S_IFMT))
			return;
		recover_prev_v4_dinode(ctx, byteoff);
		return;
	}
	if (dip->di_version == 3 && recover_uuid_foreign(ctx, &dip->di_uuid)) {
		int sz = recover_dinode_v3_size(dip, bsize - byteoff % bsize);
		if (sz) {
			recover_prev_dinode(ctx, dip, byteoff, sz);
			return;
		}
	}
	/* current-filesystem copies sit at inode-size alignment */
	if (byteoff % isize || byteoff % bsize + isize > (uint64_t)bsize)
		return;
	/* A fabricated superblock's inode size says nothing about this dinode
	 * (its fork offset can exceed it): a valid CRC is the evidence for now,
	 * and Pass 7 re-checks once the real size is known. */
	int fabricated = (ctx->flags & RECOV_FLAG_RAW_SCAN) &&
		!(ctx->flags & RECOV_FLAG_RAW_TRUSTED_SB);
	dinode_store(ctx, buf, byteoff, 0, !(fabricated && dip->di_version == 3 &&
		recover_dinode_v3_size(dip, bsize - byteoff % bsize)));
}

/* Free inobt slot: the cluster buffer was invalidated when the inodes were
 * freed, so the pre-delete dinode can still be on disk.  buf is one whole
 * inode of this filesystem; its number comes from the slot. */
void
recover_dinode_home_hit(recovery_context_t *ctx, const void *buf, xfs_ino_t ino)
{
	dinode_store(ctx, buf, ino, 1, 1);
}

uint64_t
recover_free_run(recovery_context_t *ctx, uint64_t blk, uint64_t len)
{
	struct range_list *rl = &ctx->scan_space;
	size_t lo = 0, hi = rl->n;
	if (ctx->flags & RECOV_FLAG_RAW_SCAN)
		return len;
	/* scan_space uses the current filesystem's blocks; while an earlier
	 * filesystem is being rebuilt blk and len may be in its own. */
	uint64_t bs = ctx->mp->m_sb.sb_blocksize, unit = ctx->scan_bsize ? ctx->scan_bsize : bs;
	uint64_t at = blk * bs / unit;
	while (lo < hi) {
		size_t mid = (lo + hi) / 2;
		if (rl->r[mid].start + rl->r[mid].len <= at)
			lo = mid + 1;
		else
			hi = mid;
	}
	if (lo == rl->n || rl->r[lo].start > at)
		return 0;
	return min(len, ((rl->r[lo].start + rl->r[lo].len) * unit - blk * bs) / bs);
}

/* Data of a deleted file can only survive in blocks that are still free:
 * keep those pieces of each extent, drop the rest (reallocated since the
 * delete) and mark the mapping incomplete. */
void
recover_keep_free_pieces(recovery_context_t *ctx, recovered_inode_t *ri)
{
	struct xfs_mount *mp = ctx->mp;
	int n = ri->n_extents, out = 0, cap = n;
	recovered_extent_t *ex = ri->extents, *kept = calloc(cap ? cap : 1, sizeof(*kept));
	if (!kept)
		return;
	for (int i = 0; i < n; i++) {
		uint64_t linear, off = ex[i].startoff, len = ex[i].blockcount;
		if (ex[i].flag == XFS_EXT_UNWRITTEN ||
		    !recover_extent_device_block(mp, ex[i].startblock, len, 0, &linear)) {
			if (out == cap) {
				void *p = realloc(kept, (cap *= 2) * sizeof(*kept));
				if (!p) { ri->mapping_incomplete = 1; break; }
				kept = p;
			}
			kept[out++] = ex[i];
			continue;
		}
		while (len) {
			uint64_t run = recover_free_run(ctx, linear, len);
			if (run) {
				if (out == cap) {
					void *p = realloc(kept, (cap *= 2) * sizeof(*kept));
					if (!p) { ri->mapping_incomplete = 1; break; }
					kept = p;
				}
				kept[out++] = (recovered_extent_t){ off,
					XFS_AGB_TO_FSB(mp, linear / mp->m_sb.sb_agblocks,
						       linear % mp->m_sb.sb_agblocks),
					run, ex[i].flag };
			} else {
				run = 1;
				ri->mapping_incomplete = 1;
			}
			off += run; linear += run; len -= run;
		}
	}
	free(ri->extents);
	ri->extents = kept;
	ri->n_extents = out;
}

static uint64_t
hit_lsn(const struct dinode_hit *h)
{
	const struct xfs_dinode *d = (const void *)h->raw;
	return d->di_version == 3 ? be64_to_cpu(d->di_lsn) : 0;
}

/* Group copies of the same incarnation, newest (V3 di_lsn) first.  V2
 * copies carry no inode number of their own and stay separate. */
static int
hit_cmp_ino(const void *a, const void *b)
{
	const struct dinode_hit *x = a, *y = b;
	const struct xfs_dinode *dx = (void *)x->raw, *dy = (void *)y->raw;
	uint64_t ix = dx->di_version == 3 ? be64_to_cpu(dx->di_ino) : 0;
	uint64_t iy = dy->di_version == 3 ? be64_to_cpu(dy->di_ino) : 0;
	uint32_t gx = be32_to_cpu(dx->di_gen), gy = be32_to_cpu(dy->di_gen);
	if (ix != iy)
		return ix < iy ? -1 : 1;
	if (ix && gx != gy)
		return gx < gy ? -1 : 1;
	if (ix && hit_lsn(x) != hit_lsn(y))
		return hit_lsn(x) > hit_lsn(y) ? -1 : 1;
	return x->byteoff < y->byteoff ? -1 : x->byteoff > y->byteoff;
}

/* Then process in device order: inode chunks follow allocation order, so
 * their data is read mostly sequentially instead of seeking at random. */
static int
hit_cmp_pos(const void *a, const void *b)
{
	const struct dinode_hit *x = a, *y = b;
	return x->byteoff < y->byteoff ? -1 : x->byteoff > y->byteoff;
}

/* Turn one stale dinode copy into a candidate through the C1 output path.
 * Returns 1 if a file was emitted. */
static int
phys_process_dinode(recovery_context_t *ctx, struct xfs_dinode *dip,
		    uint64_t byteoff, int home)
{
	struct xfs_mount *mp = ctx->mp;
	uint64_t total_bytes = mp->m_sb.sb_dblocks * (uint64_t)mp->m_sb.sb_blocksize;
	if (be16_to_cpu(dip->di_magic) != XFS_DINODE_MAGIC ||
	    !recover_dinode_fork_valid(mp, dip))
		return 0;
	xfs_ino_t ino = home ? byteoff : phys_dinode_ino(mp, dip, byteoff);
	uint32_t gen = be32_to_cpu(dip->di_gen), live_gen;
	int emitted = 0;

	if (ino == 0)
		return 0;
	/* The same incarnation is either still live (its data is intact and
	 * reachable) or already recovered through authoritative metadata. */
	if ((recover_is_live(ctx, ino, &live_gen) && live_gen == gen) ||
	    recover_ino_gen_output(ctx, ino, gen))
		return 0;

	uint16_t di_mode = be16_to_cpu(dip->di_mode);
	/* A stale directory is evidence for names, not a file to export. */
	if (S_ISDIR(di_mode)) {
		recover_dir_inode_names(ctx, dip, ino);
		return 0;
	}
	recovered_inode_t *ri = calloc(1, sizeof(*ri));
	if (!ri)
		return 0;

	ri->ino       = ino;
	ri->generation = gen;
	ri->di_mode   = di_mode;
	ri->di_size   = be64_to_cpu(dip->di_size);
	ri->del_tier  = home ? DEL_HIGH : DEL_LOW;
	ri->fmt       = dip->di_format;
	/* R8: NREXT64 inodes keep the count in the 8-byte di_big_nextents. */
	ri->nextents  = (int)min(dinode_get_nextents(dip), (uint64_t)INT_MAX);
	ri->is_rt = !!(be16_to_cpu(dip->di_flags) & XFS_DIFLAG_REALTIME);
	if (dip->di_version == 3)
		ri->di_lsn = be64_to_cpu(dip->di_lsn);

	if (ri->di_size > total_bytes) {
		if (ctx->flags & RECOV_FLAG_VERBOSE)
			printf("  G2: ino=%llu rejected (size=%llu > device)\n",
			       (unsigned long long)ino,
			       (unsigned long long)ri->di_size);
		free(ri);
		return 0;
	}

	if (dip->di_format == XFS_DINODE_FMT_EXTENTS) {
		int nrecs = ri->nextents;
		int max_recs = XFS_DFORK_MAXEXT(dip, mp, XFS_DATA_FORK);
		if (nrecs > max_recs) { nrecs = max_recs; ri->mapping_incomplete = 1; }
		ri->extents = nrecs > 0 ? calloc(nrecs, sizeof(*ri->extents)) : NULL;
		xfs_bmbt_rec_t *rec = (xfs_bmbt_rec_t *)XFS_DFORK_PTR(dip, XFS_DATA_FORK);
		for (int i = 0; ri->extents && i < nrecs; i++) {
			xfs_bmbt_irec_t irec;
			uint64_t linear;
			libxfs_bmbt_disk_get_all(&rec[i], &irec);
			/* Reject impossible values from a stale/garbage copy. */
			if (!recover_extent_device_block(mp, irec.br_startblock,
					irec.br_blockcount, ri->is_rt, &linear)) {
				ri->mapping_incomplete = 1;
				continue;
			}
			ri->extents[ri->n_extents++] = (recovered_extent_t){
				irec.br_startoff, irec.br_startblock,
				irec.br_blockcount, irec.br_state };
		}
	} else if (dip->di_format == XFS_DINODE_FMT_LOCAL) {
		int fork_size = XFS_DFORK_SIZE(dip, mp, XFS_DATA_FORK);
		if (fork_size > 0 && ri->di_size <= (uint64_t)fork_size) {
			ri->local_data = malloc(ri->di_size);
			if (ri->local_data) {
				memcpy(ri->local_data, XFS_DFORK_PTR(dip, XFS_DATA_FORK),
				       ri->di_size);
				ri->local_len = ri->di_size;
			}
		}
	} else if (dip->di_format == XFS_DINODE_FMT_BTREE) {
		/* Large/fragmented files: walk the bmdr root and its blocks. */
		walk_extents_btree(ctx, ri, dip);
		int kept = 0;
		for (int k = 0; k < ri->n_extents; k++) {
			uint64_t linear;
			if (!recover_extent_device_block(mp, ri->extents[k].startblock,
					ri->extents[k].blockcount, ri->is_rt, &linear)) {
				ri->mapping_incomplete = 1;
				continue;
			}
			ri->extents[kept++] = ri->extents[k];
		}
		ri->n_extents = kept;
	}

	if (!ri->is_rt && ri->n_extents)
		recover_keep_free_pieces(ctx, ri);

	if (ctx->flags & RECOV_FLAG_VERBOSE)
		printf("  G2: ino=%llu mode=0%o size=%llu nextents=%d @phys_off=0x%llx\n",
		       (unsigned long long)ino, (unsigned)di_mode,
		       (unsigned long long)ri->di_size, ri->n_extents,
		       (unsigned long long)byteoff);

	if (ri->n_extents > 0 || ri->local_len > 0) {
		recover_output_inode(ctx, ri);
		emitted = 1;
	}
	free(ri->extents);
	free(ri->local_data);
	free(ri);
	return emitted;
}

/* Dinode of an earlier filesystem, processed in its own namespace. */
int
recover_phys_dinode_prev(recovery_context_t *ctx, struct xfs_dinode *dip,
			 uint64_t byteoff)
{
	if (!phys_dinode_plausible(ctx, dip, 0))
		return 0;
	if (!dinode_get_nextents(dip) &&
	    !(dip->di_format == XFS_DINODE_FMT_LOCAL && dip->di_size))
		return 0;
	return phys_process_dinode(ctx, dip, byteoff, 0);
}

#define PHYS_SCAN_BUFSZ   (4 * 1024 * 1024)
#define G2_PREFETCH_AHEAD 32

/* Start the reads for an EXTENTS-format copy's data (cheap: no BTREE walk). */
static void
phys_prefetch(recovery_context_t *ctx, struct xfs_dinode *dip)
{
	struct xfs_mount *mp = ctx->mp;
	if (dip->di_format != XFS_DINODE_FMT_EXTENTS || !recover_dinode_fork_valid(mp, dip))
		return;
	recovered_extent_t ex[4];
	recovered_inode_t ri = { .di_size = be64_to_cpu(dip->di_size), .extents = ex,
		.is_rt = !!(be16_to_cpu(dip->di_flags) & XFS_DIFLAG_REALTIME) };
	int n = min(dinode_get_nextents(dip), (uint64_t)XFS_DFORK_MAXEXT(dip, mp, XFS_DATA_FORK));
	xfs_bmbt_rec_t *rec = (xfs_bmbt_rec_t *)XFS_DFORK_PTR(dip, XFS_DATA_FORK);
	for (int i = 0; i < n && i < 4; i++) {
		xfs_bmbt_irec_t irec;
		libxfs_bmbt_disk_get_all(&rec[i], &irec);
		ex[ri.n_extents++] = (recovered_extent_t){ irec.br_startoff,
			irec.br_startblock, irec.br_blockcount, irec.br_state };
	}
	if (!ri.is_rt || ctx->rtdev_fd >= 0)
		recover_prefetch_inode(ctx, &ri);
}

/* The internal log is not free space, but inode buffers logged there keep
 * on-disk byte order and may be the only surviving copy. */
static void
phys_scan_log(recovery_context_t *ctx)
{
	struct xfs_mount *mp = ctx->mp;
	uint64_t bsize = mp->m_sb.sb_blocksize, linear;
	int isize = mp->m_sb.sb_inodesize;

	if (!mp->m_sb.sb_logstart || !mp->m_sb.sb_logblocks ||
	    !recover_extent_device_block(mp, mp->m_sb.sb_logstart,
			mp->m_sb.sb_logblocks, 0, &linear))
		return;
	char *buf = malloc(PHYS_SCAN_BUFSZ);
	if (!buf)
		return;
	uint64_t start = linear * bsize, end = start + mp->m_sb.sb_logblocks * bsize;
	for (uint64_t off = start; off < end; off += PHYS_SCAN_BUFSZ) {
		size_t want = min((uint64_t)PHYS_SCAN_BUFSZ, end - off);
		ssize_t n = pread(ctx->device_fd, buf, want, (off_t)off);
		for (ssize_t pos = 0; pos + isize <= n; pos += isize)
			if (be16_to_cpu(*(__be16 *)(buf + pos)) == XFS_DINODE_MAGIC)
				recover_dinode_hit(ctx, buf + pos, off + pos);
	}
	free(buf);
}

int
recover_phys_scan(recovery_context_t *ctx)
{
	int found = 0;

	if (!(ctx->flags & RECOV_FLAG_RAW_SCAN))
		phys_scan_log(ctx);
	else if (!(ctx->flags & RECOV_FLAG_RAW_TRUSTED_SB))
		recover_raw_infer_geometry(ctx);
	recover_prev_v4_take_hits(ctx);
	size_t n = ctx->dinode_hit_count, kept = 0;
	qsort(ctx->dinode_hits, n, sizeof(*ctx->dinode_hits), hit_cmp_ino);
	for (size_t i = 0; i < n; i++) {
		struct dinode_hit *h = &ctx->dinode_hits[i];
		const struct xfs_dinode *d = (void *)h->raw;
		if (kept && d->di_version == 3) {
			const struct xfs_dinode *p = (void *)ctx->dinode_hits[kept - 1].raw;
			if (p->di_version == 3 && p->di_ino == d->di_ino &&
			    p->di_gen == d->di_gen) {
				free(h->raw);   /* older copy of the kept incarnation */
				continue;
			}
		}
		ctx->dinode_hits[kept++] = *h;
	}
	ctx->dinode_hit_count = kept;
	qsort(ctx->dinode_hits, kept, sizeof(*ctx->dinode_hits), hit_cmp_pos);
	for (size_t i = 0; i < ctx->dinode_hit_count; i++) {
		/* keep the reads of the next few copies in flight */
		for (size_t j = i + 1; j < ctx->dinode_hit_count && j <= i + G2_PREFETCH_AHEAD; j++)
			if (i == 0 || j == i + G2_PREFETCH_AHEAD)
				phys_prefetch(ctx, (struct xfs_dinode *)ctx->dinode_hits[j].raw);
		found += phys_process_dinode(ctx,
			(struct xfs_dinode *)ctx->dinode_hits[i].raw,
			ctx->dinode_hits[i].byteoff, ctx->dinode_hits[i].home);
		free(ctx->dinode_hits[i].raw);
		ctx->dinode_hits[i].raw = NULL;
		recover_progress(ctx, "  G2 %zu / %zu dinode copies (found %d)",
			i + 1, ctx->dinode_hit_count, found);
	}
	if (ctx->flags & RECOV_FLAG_VERBOSE)
		printf("Pass 7/G2: %zu dinode copies examined, %d new files\n",
		       ctx->dinode_hit_count, found);
	ctx->dinode_hit_count = 0;
	return found;
}
