/*
 * G2 — Full-device dinode magic scan (Pass 7)
 *
 * Sequential read of the entire block device, looking for valid XFS dinode
 * magic (0x494E "IN") at every inodesize-aligned boundary inside each block.
 * For each candidate:
 *   1. Verify magic + version + UUID + di_ino self-id (rejects 99% of garbage).
 *   2. Skip if the ino is already in ctx->file_list (Pass 2 / Pass 5 / Pass 6
 *      already recovered it via authoritative metadata).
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
		if (!(ctx->flags & RECOV_FLAG_RAW_SCAN) &&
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

/* Check if this ino is already in the recovered file list (any channel). */
static int
phys_already_recovered(recovery_context_t *ctx, xfs_ino_t ino)
{
	/* F3: O(1) hash-set lookup instead of O(file_count) list walk. */
	return recover_ino_already_output(ctx, ino);
}

#define PHYS_SCAN_BUFSZ   (4 * 1024 * 1024)   /* 4 MB per pread */
#define PHYS_REPORT_EVERY (1ULL * 1024 * 1024 * 1024)  /* progress every 1GB */

int
recover_phys_scan(recovery_context_t *ctx)
{
	struct xfs_mount *mp = ctx->mp;
	int isize = mp->m_sb.sb_inodesize;
	int bsize = mp->m_sb.sb_blocksize;
	uint64_t dblocks = mp->m_sb.sb_dblocks;
	uint64_t total_bytes = dblocks * (uint64_t)bsize;
	char *buf;
	int found = 0, dedup = 0;

	if (isize <= 0 || isize > 4096)
		return 0;
	if (PHYS_SCAN_BUFSZ % bsize != 0)
		return 0;

	buf = malloc(PHYS_SCAN_BUFSZ);
	if (!buf) return -1;

	/* C4: hint large sequential scan for aggressive readahead. */
	posix_fadvise(ctx->device_fd, 0, 0, POSIX_FADV_SEQUENTIAL);

	if (ctx->flags & RECOV_FLAG_VERBOSE)
		printf("Pass 7/G2: scanning %llu GB at isize=%d boundaries\n",
		       (unsigned long long)(total_bytes >> 30), isize);

	uint64_t off, last_report = 0;
	for (off = 0; off < total_bytes; off += PHYS_SCAN_BUFSZ) {
		size_t want = PHYS_SCAN_BUFSZ;
		if (off + want > total_bytes)
			want = total_bytes - off;

		ssize_t n = pread(ctx->device_fd, buf, want, (off_t)off);
		if (n <= 0) {
			/* I/O error or EOF — skip this chunk */
			continue;
		}

		/* Walk every inodesize-aligned slot inside the buffer */
		for (ssize_t pos = 0; pos + isize <= n; pos += isize) {
			struct xfs_dinode *dip = (struct xfs_dinode *)(buf + pos);

			if (be16_to_cpu(dip->di_magic) != XFS_DINODE_MAGIC)
				continue;

			if (!phys_dinode_plausible(ctx, dip, 0))
				continue;

			xfs_ino_t ino;
			if (dip->di_version >= 3) {
				ino = be64_to_cpu(dip->di_ino);
				if (ino == 0)
					continue;
			} else {
				/* R9: V2 inodes (V4 fs) have NO di_ino field —
				 * offset 152 is data fork, so be64(dip->di_ino)
				 * reads garbage.  Derive the ino from the physical
				 * byte position: correct for chunk-aligned inodes
				 * (lets phys_already_recovered dedup vs Pass 2),
				 * synthetic-but-deterministic for stale journal
				 * copies (which aren't chunk-aligned). */
				uint64_t byteoff = (uint64_t)off + (uint64_t)pos;
				uint64_t ag_bytes = (uint64_t)mp->m_sb.sb_agblocks * bsize;
				xfs_agnumber_t agno = (xfs_agnumber_t)(byteoff / ag_bytes);
				uint64_t agbyte = byteoff % ag_bytes;
				xfs_agblock_t agbno = (xfs_agblock_t)(agbyte / bsize);
				int slot = (int)((agbyte % bsize) / isize);
				ino = XFS_AGINO_TO_INO(mp, agno,
					(xfs_agino_t)agbno * (bsize / isize) + slot);
			}

			if (phys_already_recovered(ctx, ino)) {
				dedup++;
				continue;
			}

			/* Build a recovered_inode_t and run through the
			 * regular C1 output path.  We mark del_tier=DEL_LOW
			 * to flag the lower confidence (bytes may be stale). */
			uint16_t di_mode = be16_to_cpu(dip->di_mode);
			recovered_inode_t *ri = calloc(1, sizeof(*ri));
			if (!ri) continue;

			ri->ino       = ino;
			ri->generation = be32_to_cpu(dip->di_gen);
			ri->di_mode   = di_mode;
			ri->di_size   = be64_to_cpu(dip->di_size);
			ri->del_tier  = DEL_LOW;
			ri->fmt       = dip->di_format;
			/* R8: use dinode_get_nextents — NREXT64 inodes store the
			 * count in the 8-byte di_big_nextents union, not the
			 * 4-byte di_nextents.  A bare be32_to_cpu(dip->di_nextents)
			 * read only the low 4 bytes -> wrong count on NREXT64. */
			ri->nextents  = (int)min(dinode_get_nextents(dip), (uint64_t)INT_MAX);
			ri->is_rt = !!(be16_to_cpu(dip->di_flags) & XFS_DIFLAG_REALTIME);
			ri->from_journal = 0;

			if (dip->di_version == 3)
				ri->di_lsn = be64_to_cpu(dip->di_lsn);

			/* Reuse the inode walking helpers from recover_inode.c.
			 * For LOCAL: dump inline data. For EXTENTS/BTREE: walk
			 * extent records and read physical blocks.
			 *
			 * Since the helpers are static in recover_inode.c, we
			 * inline the minimal walk here. */
			if (dip->di_format == XFS_DINODE_FMT_EXTENTS &&
			    ri->nextents > 0) {
				int max_recs = XFS_DFORK_MAXEXT(dip, mp, XFS_DATA_FORK);
				int nrecs = ri->nextents;
				if (nrecs > max_recs) { nrecs = max_recs; ri->mapping_incomplete = 1; }
				if (nrecs > 0) {
					ri->extents = calloc(nrecs, sizeof(*ri->extents));
					if (!ri->extents) ri->mapping_incomplete = 1;
					if (ri->extents) {
						xfs_bmbt_rec_t *rec =
							(xfs_bmbt_rec_t *)
							XFS_DFORK_PTR(dip, XFS_DATA_FORK);
						for (int i = 0; i < nrecs; i++) {
							xfs_bmbt_irec_t irec;
							libxfs_bmbt_disk_get_all(
								&rec[i], &irec);
							/* Sanity: reject impossible
							 * extent values to avoid
							 * runaway output (saw this
							 * with garbage RMAP in the
							 * earlier vdb3 v2 run). */
							uint64_t linear;
							if (!recover_extent_device_block(mp,
								irec.br_startblock, irec.br_blockcount,
								ri->is_rt, &linear)) {
								ri->mapping_incomplete = 1; continue;
							}
							ri->extents[ri->n_extents].startoff =
								irec.br_startoff;
							ri->extents[ri->n_extents].startblock =
								irec.br_startblock;
							ri->extents[ri->n_extents].blockcount =
								irec.br_blockcount;
							ri->extents[ri->n_extents].flag =
								irec.br_state;
							ri->n_extents++;
						}
					}
				}
			} else if (dip->di_format == XFS_DINODE_FMT_LOCAL) {
				int fork_size = XFS_DFORK_SIZE(dip, mp, XFS_DATA_FORK);
				if (fork_size > 0 && ri->di_size <= (uint64_t)fork_size) {
					fork_size = ri->di_size;
					ri->local_data = malloc(fork_size);
					if (ri->local_data) {
						memcpy(ri->local_data,
							XFS_DFORK_PTR(dip, XFS_DATA_FORK),
							fork_size);
						ri->local_len = fork_size;
					}
				}
			} else if (dip->di_format == XFS_DINODE_FMT_BTREE &&
				   ri->nextents > 0) {
				/* G2 BTREE support: walk the bmdr root + external
				 * BMBT blocks to recover large/fragmented files
				 * whose extent map is in BTREE form.  Previously
				 * skipped -> big fragmented files (mp4/dmg/rpm with
				 * many extents) were lost even though their stale
				 * dinode copy survived in the journal region. */
				walk_extents_btree(ctx, ri, dip);
				/* Filter implausible extents from a possibly-stale/
				 * corrupt BTREE, mirroring the EXTENTS-path checks. */
				if (ri->extents && ri->n_extents > 0) {
					int kept = 0, k;
					for (k = 0; k < ri->n_extents; k++) {
						xfs_fsblock_t sb = ri->extents[k].startblock;
						xfs_filblks_t bc = ri->extents[k].blockcount;
						uint64_t linear;
						if (!recover_extent_device_block(mp, sb, bc,
								ri->is_rt, &linear)) {
							ri->mapping_incomplete = 1; continue;
						}
						if (kept != k)
							ri->extents[kept] = ri->extents[k];
						kept++;
					}
					ri->n_extents = kept;
				}
				/* Cap: a stale inode with an absurd extent count is
				 * almost certainly corrupt -> drop, don't emit junk. */
				if (ri->n_extents > 100000) {
					if (ctx->flags & RECOV_FLAG_VERBOSE)
						printf("  G2: ino=%llu rejected (btree n_extents=%d)\n",
						       (unsigned long long)ino, ri->n_extents);
					free(ri->extents);
					ri->extents = NULL;
					ri->n_extents = 0;
					ri->mapping_incomplete = 1;
				}
			}

			/* Sanity bound on di_size: refuse > device size to avoid
			 * runaway outputs. */
			if (ri->di_size > total_bytes) {
				if (ctx->flags & RECOV_FLAG_VERBOSE)
					printf("  G2: ino=%llu rejected (size=%llu > device)\n",
					       (unsigned long long)ino,
					       (unsigned long long)ri->di_size);
				free(ri->extents);
				free(ri->local_data);
				free(ri);
				continue;
			}

			if (ctx->flags & RECOV_FLAG_VERBOSE)
				printf("  G2: ino=%llu mode=0%o size=%llu nextents=%d "
				       "@phys_off=0x%llx\n",
				       (unsigned long long)ino,
				       (unsigned)di_mode,
				       (unsigned long long)ri->di_size,
				       ri->n_extents,
				       (unsigned long long)(off + pos));

			if (ri->n_extents > 0 || ri->local_len > 0) {
				/* B1: G2 files flow through the C1 output path; count them once
				 * here (recover_output_inode no longer bumps these). */


				recover_output_inode(ctx, ri);
				found++;
			}

			free(ri->extents);
			free(ri->local_data);
			free(ri->name);
			free(ri);
		}

		/* Progress reporting */
		if (off - last_report >= PHYS_REPORT_EVERY) {
			recover_progress(ctx, "Pass 7: G2 phys-scan @%.1f GB / %.1f GB (found %d)",
				(double)off / (1024.0*1024*1024),
				(double)total_bytes / (1024.0*1024*1024),
				found);
			last_report = off;
		}
	}

	free(buf);

	if (ctx->flags & RECOV_FLAG_VERBOSE)
		printf("Pass 7/G2: phys-scan done — %d new inodes, %d already recovered\n",
		       found, dedup);
	return found;
}
