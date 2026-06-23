/*
 * XFS Data Recovery — Unified Scan Engine
 *
 * Implements the 5-pass I/O architecture:
 *   Pass 1: AG headers (AGF + AGI + AGFL) — collect roots, scan freelist
 *   Pass 2: Inode B+tree walk — C1 inode classification + extent recovery
 *   Pass 3: Free space scan + magic dispatch (Phase 2+, stub for now)
 *   Pass 4: RMAP B+tree walk (Phase 4)
 *   Pass 5: Journal scan (Phase 5)
 *
 * Phase 1 implements Pass 1 + Pass 2.  Later phases add the rest.
 */
#include "libxfs.h"
#include "recover.h"
#include "recover_util.h"
#include "libxlog.h"
#include "xfs_ialloc_btree.h"
#include "xfs_alloc_btree.h"
#include <sys/stat.h>
#include <sys/types.h>

/* Forward declarations */
static int pass1_ag_headers(recovery_context_t *ctx);
static int pass2_inode_btree(recovery_context_t *ctx);
static int pass3_free_space(recovery_context_t *ctx);
static int walk_bno_tree(recovery_context_t *ctx, xfs_agnumber_t agno,
			  xfs_agblock_t root, int nlevels);
static void process_free_block(recovery_context_t *ctx, void *buf,
				xfs_agnumber_t agno, xfs_agblock_t agbno);

static int scan_ag_inodes(recovery_context_t *ctx,
			  xfs_agnumber_t agno,
			  struct xfs_agi *agi);

/* ─── Internal helpers ─── */

/* Read a metadata block via libxfs buffer cache.
 * Returns buffer pointer or NULL on error.  Caller must libxfs_putbuf(). */
struct xfs_buf *
read_meta_buf(struct xfs_mount *mp, xfs_daddr_t daddr, int nbbs)
{
	struct xfs_buf *bp;

	bp = libxfs_readbuf(mp->m_ddev_targp, daddr, nbbs, 0, NULL);
	if (!bp || bp->b_error) {
		if (bp)
			libxfs_putbuf(bp);
		return NULL;
	}
	return bp;
}

/* Read an inode chunk directly via device fd, bypassing buffer cache.
 * The libxfs buffer cache sometimes returns zeroed data for inode chunks,
 * so we use direct pread() instead.  Returns malloc'd buffer or NULL. */
static void *
read_inode_chunk(recovery_context_t *ctx, xfs_daddr_t daddr, int bsize)
{
	void *buf;
	ssize_t sz;

	buf = malloc(bsize);
	if (!buf)
		return NULL;

	sz = pread(ctx->device_fd, buf, bsize, (off_t)daddr * BBSIZE);
	if (sz != bsize) {
		free(buf);
		return NULL;
	}
	return buf;
}

/* ─── Main entry point ─── */

int
run_recovery(recovery_context_t *ctx)
{
	int ret;
	uint32_t done;

	if (!ctx || !ctx->mp || !ctx->device_path)
		return -1;

	/* Ensure output directory exists */
	ret = recover_output_init(ctx);
	if (ret)
		return ret;

	/* M8: try to resume from a previous checkpoint */
	recover_checkpoint_load(ctx);
	done = ctx->passes_done;

	/* R1: raw/force mode — SB was invalid/foreign, so structured passes
	 * (which need a valid AG/inobt/rmap/journal layout) are skipped.
	 * Only the physical backstops run: G2 (Pass 7) + G4 (Pass 8). */
	if (ctx->flags & RECOV_FLAG_RAW_SCAN) {
		recover_progress(ctx, "RAW mode: skipping Pass 1-6 (no valid XFS SB)");
		if (!(ctx->flags & RECOV_FLAG_NO_PHYSSCAN) && !(done & (1u << 8))) {
			recover_progress(ctx, "Pass 7: full-device dinode magic scan (G2, raw)");
			recover_phys_scan(ctx);
			recover_pass_done(ctx, 8);
		}
		if (!(ctx->flags & RECOV_FLAG_NO_SEGSCAN) && !(done & (1u << 9))) {
			recover_progress(ctx, "Pass 8: continuous-segment aggregation (G4, raw)");
			recover_seg_scan(ctx);
			recover_pass_done(ctx, 9);
		}
		recover_progress(ctx, "Finalizing output");
		recover_output_finish(ctx);
		return 0;
	}

	/* Pass 1: AG headers */
	if (!(done & (1u << 1))) {
		recover_progress(ctx, "Pass 1: AG headers");
		ret = pass1_ag_headers(ctx);
		if (ret) {
			fprintf(stderr, "Pass 1 failed: %d\n", ret);
			return ret;
		}
		recover_pass_done(ctx, 1);
	} else {
		/* Pass 1 still must run to populate ag_info[] in-memory,
		 * but it's cheap (one read per AG). */
		pass1_ag_headers(ctx);
		fprintf(stderr, "Pass 1: skipped (replayed for ag_info)\n");
	}

	/* Pass 2: Inode B+tree walk (C1) */
	if (!(done & (1u << 2))) {
		recover_progress(ctx, "Pass 2: inode btree walk (C1)");
		ret = pass2_inode_btree(ctx);
		if (ret) {
			fprintf(stderr, "Pass 2 failed: %d\n", ret);
			return ret;
		}
		recover_pass_done(ctx, 2);
	} else {
		fprintf(stderr, "Pass 2: skipped (checkpoint)\n");
	}

	/* Pass 3: Free space scan (magic dispatch) */
	if (!(done & (1u << 3))) {
		recover_progress(ctx, "Pass 3: free space scan");
		ret = pass3_free_space(ctx);
		if (ret && (ctx->flags & RECOV_FLAG_VERBOSE))
			fprintf(stderr, "Pass 3: errors encountered\n");
		recover_pass_done(ctx, 3);
	} else {
		fprintf(stderr, "Pass 3: skipped (checkpoint)\n");
	}

	/* Pass 4: RMAP B+tree walk (C5) */
	if (ctx->flags & RECOV_FLAG_HAS_RMAPBT) {
		if (!(done & (1u << 4))) {
			recover_progress(ctx, "Pass 4: RMAP btree walk (C5)");
			recover_rmap_walk(ctx);
			recover_pass_done(ctx, 4);
		} else {
			fprintf(stderr, "Pass 4: skipped (checkpoint)\n");
		}
	}

	/* Pass 4.5: Refcount btree walk (D2/E3) */
	if (ctx->flags & RECOV_FLAG_HAS_REFLINK) {
		if (!(done & (1u << 5))) {
			recover_progress(ctx, "Pass 4.5: refcount btree (D2/E3)");
			recover_refcount_walk(ctx);
			recover_pass_done(ctx, 5);
		} else {
			fprintf(stderr, "Pass 4.5: skipped (checkpoint)\n");
		}
	}

	/* Pass 5: Journal scan (C4) */
	if (!(ctx->flags & RECOV_FLAG_NO_JOURNAL)) {
		if (!(done & (1u << 6))) {
			recover_progress(ctx, "Pass 5: journal scan (C4)");
			recover_journal_scan(ctx);
			recover_pass_done(ctx, 6);
		} else {
			fprintf(stderr, "Pass 5: skipped (checkpoint)\n");
		}
	}

	/* Pass 6: M9/G1 RMAP → BMBT reconstruction (last-resort backstop).
	 * Runs only when rmapbt is present.  Picks up inodes that none of
	 * Pass 2 (inobt) / Pass 5 (journal DEXT) found. */
	if (ctx->flags & RECOV_FLAG_HAS_RMAPBT) {
		if (!(done & (1u << 7))) {
			recover_progress(ctx, "Pass 6: RMAP→BMBT reconstruction (G1)");
			recover_repair_rmap_to_bmbt(ctx);
			recover_pass_done(ctx, 7);
		} else {
			fprintf(stderr, "Pass 6: skipped (checkpoint)\n");
		}
	}

	/* Pass 7: G2 — full-device sequential dinode magic scan.
	 * Catches inode copies the structured passes missed:
	 *   - journal physical region (INODE-CORE buffer dumps)
	 *   - inobt-forgotten chunks (chunk released after rm but bytes survived)
	 *   - mkfs/old-fs residue with valid magic+UUID
	 * O(device_size) but I/O-bound; ~1-2 min/100GB on sequential reads.
	 * Skipped if RECOV_FLAG_NO_PHYSSCAN set. */
	if (!(ctx->flags & RECOV_FLAG_NO_PHYSSCAN)) {
		if (!(done & (1u << 8))) {
			recover_progress(ctx, "Pass 7: full-device dinode magic scan (G2)");
			recover_phys_scan(ctx);
			recover_pass_done(ctx, 8);
		} else {
			fprintf(stderr, "Pass 7: skipped (checkpoint)\n");
		}
	}

	/* Pass 8: G4 — continuous non-zero segment aggregation scan.
	 * Sweeps the entire device with bulk pread (4 MB chunks), tracks
	 * runs of non-zero blocks, and emits each run as a raw segment file.
	 * No signature filtering — any data the user might want.
	 * Segment break: 16 consecutive zero blocks (tolerates sparse holes).
	 * Per-segment cap: 256 MB.  Min: 4 KB.
	 * Skipped if RECOV_FLAG_NO_SEGSCAN set. */
	if (!(ctx->flags & RECOV_FLAG_NO_SEGSCAN)) {
		if (!(done & (1u << 9))) {
			recover_progress(ctx, "Pass 8: continuous-segment aggregation (G4)");
			recover_seg_scan(ctx);
			recover_pass_done(ctx, 9);
		} else {
			fprintf(stderr, "Pass 8: skipped (checkpoint)\n");
		}
	}

	recover_progress(ctx, "Finalizing output");

	/* Finalize output */
	recover_output_finish(ctx);

	return 0;
}

/* ─── Pass 1: AG headers ─── */

static int
pass1_ag_headers(recovery_context_t *ctx)
{
	struct xfs_mount *mp = ctx->mp;
	xfs_agnumber_t agno, agcount;

	agcount = mp->m_sb.sb_agcount;
	if (ctx->flags & RECOV_FLAG_VERBOSE)
		printf("Pass 1: scanning %u AG headers\n", agcount);

	ctx->ag_info = calloc(agcount, sizeof(*ctx->ag_info));
	if (!ctx->ag_info)
		return -1;

	for (agno = 0; agno < agcount; agno++) {
		struct xfs_buf *agf_bp, *agi_bp;
		struct xfs_agf *agf;
		xfs_daddr_t daddr;

		/* Read AGI */
		daddr = XFS_AG_DADDR(mp, agno, XFS_AGI_DADDR(mp));
		agi_bp = read_meta_buf(mp, daddr, XFS_FSS_TO_BB(mp, 1));
		if (!agi_bp) {
			fprintf(stderr, "Pass 1: cannot read AGI %u\n", agno);
			continue;
		}

		/* Read AGF */
		daddr = XFS_AG_DADDR(mp, agno, XFS_AGF_DADDR(mp));
		agf_bp = read_meta_buf(mp, daddr, XFS_FSS_TO_BB(mp, 1));
		if (!agf_bp) {
			fprintf(stderr, "Pass 1: cannot read AGF %u\n", agno);
			libxfs_putbuf(agi_bp);
			continue;
		}
		agf = XFS_BUF_TO_AGF(agf_bp);

		ctx->ag_info[agno].bno_root =
			be32_to_cpu(agf->agf_roots[XFS_BTNUM_BNO]);
		ctx->ag_info[agno].cnt_root =
			be32_to_cpu(agf->agf_roots[XFS_BTNUM_CNT]);
		ctx->ag_info[agno].bno_levels =
			be32_to_cpu(agf->agf_levels[XFS_BTNUM_BNO]);
		ctx->ag_info[agno].cnt_levels =
			be32_to_cpu(agf->agf_levels[XFS_BTNUM_CNT]);

		if (xfs_sb_version_hasrmapbt(&mp->m_sb)) {
			ctx->flags |= RECOV_FLAG_HAS_RMAPBT;
			ctx->ag_info[agno].rmap_root =
				be32_to_cpu(agf->agf_roots[XFS_BTNUM_RMAP]);
		}

		/* M7: refcount btree (reflink feature) */
		if (xfs_sb_version_hasreflink(&mp->m_sb)) {
			ctx->flags |= RECOV_FLAG_HAS_REFLINK;
			ctx->ag_info[agno].refc_root =
				be32_to_cpu(agf->agf_refcount_root);
			ctx->ag_info[agno].refc_levels =
				be32_to_cpu(agf->agf_refcount_level);
		}

		if (ctx->flags & RECOV_FLAG_VERBOSE)
			printf("  AG %u: bno_root=%u cnt_root=%u\n",
				agno,
				ctx->ag_info[agno].bno_root,
				ctx->ag_info[agno].cnt_root);

		/* M2/B1: scan AGFL — the freelist holds blocks that have
		 * been released from btrees but not yet returned to the
		 * BNO tree.  These often contain orphan BMBT/dir/symlink/attr
		 * blocks recently belonging to deleted files.  Magic-dispatch
		 * each one through process_free_block (defined below). */
		{
			struct xfs_buf *agfl_bp;
			xfs_daddr_t agfl_daddr;
			__be32 *agfl_bno;
			int agfl_size, hits = 0;
			int bsize = mp->m_sb.sb_blocksize;
			void *pbuf;

			agfl_daddr = XFS_AG_DADDR(mp, agno, XFS_AGFL_DADDR(mp));
			agfl_bp = read_meta_buf(mp, agfl_daddr,
				XFS_FSS_TO_BB(mp, 1));
			if (agfl_bp) {
				/* V5 AGFL has CRC header at the start; pre-V5 starts at offset 0.
				 * The bno array is at offsetof(xfs_agfl, agfl_bno) for V5.
				 */
				int has_crc = xfs_sb_version_hascrc(&mp->m_sb);
				int hdr_off = has_crc ?
					(int)offsetof(struct xfs_agfl, agfl_bno) : 0;
				agfl_size = (mp->m_sb.sb_sectsize - hdr_off) /
					(int)sizeof(__be32);
				agfl_bno = (__be32 *)((char *)agfl_bp->b_addr + hdr_off);

				for (int k = 0; k < agfl_size; k++) {
					xfs_agblock_t fbno = be32_to_cpu(agfl_bno[k]);
					xfs_daddr_t bdaddr;
					if (fbno == 0 || fbno == NULLAGBLOCK)
						continue;
					/* Bound to AG size to defend against random data */
					if (fbno >= mp->m_sb.sb_agblocks)
						continue;
					bdaddr = XFS_AGB_TO_DADDR(mp, agno, fbno);
					pbuf = read_inode_chunk(ctx, bdaddr, bsize);
					if (!pbuf)
						continue;
					process_free_block(ctx, pbuf, agno, fbno);
					free(pbuf);
					hits++;
				}
				libxfs_putbuf(agfl_bp);
				if (ctx->flags & RECOV_FLAG_VERBOSE)
					printf("  AG %u AGFL: scanned %d entries\n",
						agno, hits);
			}
		}

		libxfs_putbuf(agf_bp);
		libxfs_putbuf(agi_bp);
		ctx->stats.ag_scanned++;
	}

	return 0;
}

/* ─── Pass 2: Inode B+tree walk (C1) ─── */

/*
 * Walk the inode B+tree for a single AG.
 * For each allocated inode chunk, read the inodes and classify each.
 */
static int
scan_ag_inodes(recovery_context_t *ctx, xfs_agnumber_t agno,
	       struct xfs_agi *agi)
{
	struct xfs_mount *mp = ctx->mp;
	xfs_agblock_t root;
	int nlevels;
	struct xfs_btree_block *block;
	struct xfs_buf *bp;
	xfs_daddr_t daddr;
	int i, nrecs;
	int bsize = mp->m_sb.sb_blocksize;
	int isize = mp->m_sb.sb_inodesize;
	int inodes_per_block = bsize / isize;
	xfs_agino_t agino;

	root = be32_to_cpu(agi->agi_root);
	nlevels = be32_to_cpu(agi->agi_level);
	if (ctx->flags & RECOV_FLAG_VERBOSE)
		printf("  AG %u inobt: root=%u level=%u count=%u freecount=%u\n",
			agno, root, nlevels,
			be32_to_cpu(agi->agi_count),
			be32_to_cpu(agi->agi_freecount));
	if (root == 0 || nlevels == 0)
		return 0;

	daddr = XFS_AGB_TO_DADDR(mp, agno, root);
	/* btree root blocks are 1 fsblock, not 1 sector: XFS_FSS_TO_BB
	 * reads only 512 B on a 512 B-sector fs, leaving the key/pointer
	 * arrays past offset 512 unread (OOB -> garbage/zero, crashes on
	 * multi-level btrees).  Use m_bsize = XFS_FSB_TO_BB(mp,1). */
	bp = read_meta_buf(mp, daddr, mp->m_bsize);
	if (!bp) {
		if (ctx->flags & RECOV_FLAG_VERBOSE)
			fprintf(stderr, "  AG %u: failed to read inobt root\n", agno);
		return -1;
	}

	block = bp->b_addr;
	if (ctx->flags & RECOV_FLAG_VERBOSE)
		printf("  AG %u inobt root: magic=0x%x level=%u numrecs=%u\n",
			agno, be32_to_cpu(block->bb_magic),
			be16_to_cpu(block->bb_level),
			be16_to_cpu(block->bb_numrecs));

	if (be16_to_cpu(block->bb_level) != nlevels - 1) {
		if (ctx->flags & RECOV_FLAG_VERBOSE)
			fprintf(stderr, "  AG %u: level mismatch: block=%u expected=%u\n",
				agno, be16_to_cpu(block->bb_level), nlevels - 1);
		libxfs_putbuf(bp);
		return -1;
	}

	/* Walk the inobt recursively */
	if (be16_to_cpu(block->bb_level) == 0) {
		/* Leaf — process inode chunks */
		/* Process leaf records (inode chunks) */
		nrecs = be16_to_cpu(block->bb_numrecs);
		nrecs = btree_clamp_numrecs(nrecs,
			xfs_inobt_maxrecs(mp, mp->m_sb.sb_blocksize, 1));

		for (i = 0; i < nrecs; i++) {
			xfs_agino_t rec_agino;
			int j;
			struct xfs_inobt_rec_incore irec;
			xfs_agblock_t chunk_agbno;
			int nblocks;
			uint16_t holemask;
			int chunk_inodes;

			xfs_inobt_btrec_to_irec(mp,
				(union xfs_btree_rec *)XFS_INOBT_REC_ADDR(mp, block, i + 1),
				&irec);
			rec_agino = irec.ir_startino;
			chunk_agbno = XFS_AGINO_TO_AGBNO(mp, rec_agino);

			/* Guard: chunk at AG block 0 overlaps metadata
			 * (superblock/AGF/AGI/AGFL). Dirty inobt on
			 * heavily-modified FS can contain stale records
			 * with startino=0. Skip them. */
			if (chunk_agbno == 0)
				continue;

			/* M2/A4 sparse-inode support.
			 * On sparse-inode filesystems an inobt record may have
			 * a non-zero holemask: each bit covers
			 * XFS_INODES_PER_HOLEMASK_BIT (= XFS_INODES_PER_CHUNK/16 = 4)
			 * inodes; a set bit means those inode positions are NOT
			 * actually backed by allocated blocks (the underlying agbno
			 * is not part of the inode chunk).
			 *
			 * For "full" chunk records (holemask == 0) ir_count is 64
			 * (XFS_INODES_PER_CHUNK).  On sparse records ir_count gives
			 * the actual allocated inode count.
			 */
			holemask = irec.ir_holemask;
			chunk_inodes = irec.ir_count;
			if (chunk_inodes == 0)
				chunk_inodes = XFS_INODES_PER_CHUNK;

			nblocks = (XFS_INODES_PER_CHUNK * isize) / bsize;

			/* Read each block in the chunk */
			for (int blk = 0; blk < nblocks; blk++) {
				xfs_daddr_t chunk_daddr;
				struct xfs_dinode *dip;
				int holebit_lo, holebit_hi, blk_inodes_per_holebit;
				int blk_is_hole;

				/* M2/A4: skip sparse holes — those agbno's are not
				 * inode storage; reading them returns dir/bmbt/free
				 * blocks and would feed garbage to verify_fast. */
				blk_inodes_per_holebit = XFS_INODES_PER_HOLEMASK_BIT;
				holebit_lo = (blk * inodes_per_block) / blk_inodes_per_holebit;
				holebit_hi = ((blk + 1) * inodes_per_block - 1) /
					     blk_inodes_per_holebit;
				blk_is_hole = 1;
				for (int hb = holebit_lo; hb <= holebit_hi; hb++) {
					if (!(holemask & (1U << hb))) {
						blk_is_hole = 0;
						break;
					}
				}
				if (blk_is_hole)
					continue;

				chunk_daddr = XFS_AGB_TO_DADDR(mp, agno,
					chunk_agbno + blk);
				dip = read_inode_chunk(ctx, chunk_daddr, bsize);
				if (!dip)
					continue;

				for (j = 0; j < inodes_per_block; j++) {
					int slot = blk * inodes_per_block + j;
					int is_free = 0;
					agino = rec_agino + slot;

					/* Determine free state from inobt freemask */
					{
						xfs_inobt_rec_t *rp;
						uint64_t freemask;
						rp = XFS_INOBT_REC_ADDR(mp, block, i + 1);
						freemask = be64_to_cpu(rp->ir_free);
						is_free = !!(freemask & (1ULL << slot));
					}

					/*
					 * In SCAN_FREED mode we look at every slot,
					 * relying on dinode magic+UUID+ino verification
					 * inside recover_inode_process to filter junk.
					 *
					 * Without it we keep the conservative behavior:
					 * only allocated slots.
					 */
					if (is_free && !(ctx->flags & RECOV_FLAG_SCAN_FREED))
						continue;

					ctx->stats.inodes_total++;

					recover_inode_process(ctx,
						(struct xfs_dinode *)((char *)dip + j * isize),
						XFS_AGINO_TO_INO(mp, agno, agino),
						agno,
						chunk_agbno + blk,
						j);
				}

				free(dip);
			}
		}
	} else {
		/* Internal node — read children */
		xfs_inobt_ptr_t *pp;
		nrecs = be16_to_cpu(block->bb_numrecs);
		nrecs = btree_clamp_numrecs(nrecs,
			xfs_inobt_maxrecs(mp, mp->m_sb.sb_blocksize, 0));

		/* PTR_ADDR's last arg is the btree geometry MAX record count
		 * (pointers sit after a full-capacity key array), NOT the
		 * in-use nrecs — passing nrecs read child pointers from the
		 * wrong offset on any non-full internal node. */
		pp = XFS_INOBT_PTR_ADDR(mp, block, 1,
				xfs_inobt_maxrecs(mp, mp->m_sb.sb_blocksize, 0));

		for (i = 0; i < nrecs; i++) {
			struct xfs_buf *child_bp;
			xfs_agblock_t child_blk;

			child_blk = be32_to_cpu(pp[i]);
			/* B2: skip corrupt child pointers. */
			if (!btree_agbino_in_ag(mp, child_blk))
				continue;
			daddr = XFS_AGB_TO_DADDR(mp, agno, child_blk);
			/* m_bsize is already in 512-byte basic blocks
			 * (= XFS_FSB_TO_BB(mp,1)); shifting by BBSHIFT again
			 * yielded 0 and read nothing — multi-level inobt
			 * children were silently dropped. */
			child_bp = read_meta_buf(mp, daddr, mp->m_bsize);
			if (!child_bp)
				continue;

			/* Process child leaf block */
			{
				struct xfs_btree_block *child_blk_ptr;
				int child_nrecs, j;
				child_blk_ptr = child_bp->b_addr;
				if (be16_to_cpu(child_blk_ptr->bb_level) == 0) {
					child_nrecs = be16_to_cpu(
						child_blk_ptr->bb_numrecs);
					child_nrecs = btree_clamp_numrecs(child_nrecs,
						xfs_inobt_maxrecs(mp, mp->m_sb.sb_blocksize, 1));
					for (j = 0; j < child_nrecs; j++) {
						struct xfs_inobt_rec_incore irec;
						xfs_agblock_t chunk_agbno;
						int nblocks;
						uint16_t holemask;

						xfs_inobt_btrec_to_irec(mp,
							(union xfs_btree_rec *)XFS_INOBT_REC_ADDR(mp, child_blk_ptr, j + 1),
							&irec);

						chunk_agbno = XFS_AGINO_TO_AGBNO(
							mp, irec.ir_startino);

				/* Guard: skip chunks at AG block 0 (metadata area) */
				if (chunk_agbno == 0)
					continue;

						holemask = irec.ir_holemask;
						nblocks = (XFS_INODES_PER_CHUNK * isize) / bsize;

						for (int blk = 0; blk < nblocks; blk++) {
							struct xfs_dinode *dip;
							xfs_daddr_t chunk_daddr;
							int k;
							int holebit_lo, holebit_hi;
							int blk_is_hole;

							/* M2/A4 sparse hole skip — same as leaf path */
							holebit_lo = (blk * inodes_per_block) /
								XFS_INODES_PER_HOLEMASK_BIT;
							holebit_hi = ((blk + 1) * inodes_per_block - 1) /
								XFS_INODES_PER_HOLEMASK_BIT;
							blk_is_hole = 1;
							for (int hb = holebit_lo; hb <= holebit_hi; hb++) {
								if (!(holemask & (1U << hb))) {
									blk_is_hole = 0; break;
								}
							}
							if (blk_is_hole)
								continue;

							chunk_daddr = XFS_AGB_TO_DADDR(mp, agno,
								chunk_agbno + blk);
							dip = read_inode_chunk(ctx, chunk_daddr, bsize);
							if (!dip)
								continue;

							for (k = 0; k < inodes_per_block; k++) {
								int slot = blk * inodes_per_block + k;
								int is_free =
								    !!(irec.ir_free & (1ULL << slot));

								if (is_free &&
								    !(ctx->flags & RECOV_FLAG_SCAN_FREED))
									continue;
								ctx->stats.inodes_total++;
								recover_inode_process(ctx,
									(struct xfs_dinode *)((char *)dip + k * isize),
									XFS_AGINO_TO_INO(mp, agno,
										irec.ir_startino + slot),
									agno,
									chunk_agbno + blk, k);
							}
							free(dip);
						}
					}
				}
			}
			libxfs_putbuf(child_bp);
		}
	}

	libxfs_putbuf(bp);
	return 0;
}

static int
pass2_inode_btree(recovery_context_t *ctx)
{
	struct xfs_mount *mp = ctx->mp;
	xfs_agnumber_t agno, agcount;
	int ret;

	agcount = mp->m_sb.sb_agcount;
	if (ctx->flags & RECOV_FLAG_VERBOSE)
		printf("Pass 2: walking inode btrees (C1)\n");

	for (agno = 0; agno < agcount; agno++) {
		struct xfs_buf *agi_bp;
		struct xfs_agi *agi;
		xfs_daddr_t daddr;

		daddr = XFS_AG_DADDR(mp, agno, XFS_AGI_DADDR(mp));
		agi_bp = read_meta_buf(mp, daddr, XFS_FSS_TO_BB(mp, 1));
		if (!agi_bp)
			continue;

		agi = XFS_BUF_TO_AGI(agi_bp);
		ret = scan_ag_inodes(ctx, agno, agi);
		libxfs_putbuf(agi_bp);

		if (ret && (ctx->flags & RECOV_FLAG_VERBOSE))
			fprintf(stderr, "Pass 2: error scanning AG %u\n", agno);
	}

	return 0;
}

/* ─── Pass 3: Free space scan (magic dispatch) ─── */

/* M6/E1 — recognize a dir3 hash leaf / B+tree node block.
 *
 * Layout: same xfs_da3_blkinfo at offset 0 (in V5) so magic@offset 8 is 16-bit.
 * These don't carry direntries (those live in DATA blocks), but da3_blkinfo
 * carries the owning inode at offset 48.  We extract that for attribution
 * and emit a manifest entry — without this, the block is misidentified by
 * recover_carve_check (no signature match) and silently dropped.
 *
 * Returns 1 if handled, 0 if not a dir3 hash/node block.
 */
static int
recognize_dir3_node(recovery_context_t *ctx, void *buf,
		    xfs_agnumber_t agno, xfs_agblock_t agbno,
		    uint16_t magic8)
{
	xfs_ino_t owner_ino = 0;

	switch (magic8) {
	case 0x3df1:  /* XFS_DIR3_LEAF1_MAGIC */
	case 0x3dff:  /* XFS_DIR3_LEAFN_MAGIC */
	case 0x3ebe:  /* XFS_DA3_NODE_MAGIC   */
		/* da3_blkinfo.owner @ offset 48 (8 bytes BE) */
		owner_ino = ((uint64_t)((uint8_t *)buf)[48] << 56) |
			    ((uint64_t)((uint8_t *)buf)[49] << 48) |
			    ((uint64_t)((uint8_t *)buf)[50] << 40) |
			    ((uint64_t)((uint8_t *)buf)[51] << 32) |
			    ((uint64_t)((uint8_t *)buf)[52] << 24) |
			    ((uint64_t)((uint8_t *)buf)[53] << 16) |
			    ((uint64_t)((uint8_t *)buf)[54] <<  8) |
			    ((uint64_t)((uint8_t *)buf)[55]);
		ctx->stats.chan[CHAN_C3]++;
		if (ctx->flags & RECOV_FLAG_VERBOSE)
			printf("  C3: dir3 hash/node magic=0x%x owner=%llu @ag=%u agbno=%u\n",
				magic8, (unsigned long long)owner_ino, agno, agbno);
		{
			char relpath[512];
			char mname[128];
			snprintf(relpath, sizeof(relpath),
				"meta/dir_idx_%u_%u.bin", agno, agbno);
			snprintf(mname, sizeof(mname),
				"dir_idx_%u_%u_magic_%04x", agno, agbno, magic8);
			manifest_add_file(ctx, RECOV_TYPE_C7, owner_ino,
				mname, relpath, 0);
		}
		return 1;

	case 0xd2f1:  /* XFS_DIR2_LEAF1_MAGIC (V4)  */
	case 0xd2ff:  /* XFS_DIR2_LEAFN_MAGIC (V4)  */
	case 0xfebe:  /* XFS_DA_NODE_MAGIC    (V4)  */
		ctx->stats.chan[CHAN_C3]++;
		if (ctx->flags & RECOV_FLAG_VERBOSE)
			printf("  C3: dir2 hash/node magic=0x%x (V4 no owner) @ag=%u agbno=%u\n",
				magic8, agno, agbno);
		return 1;
	}
	return 0;
}

/*
 * Process a single free block — check magic and dispatch.
 * Called for every block in every free extent.
 */

/* B6: map a V5 metadata-block magic to its CRC field offset and verify.
 * Returns 1 for v2 / unknown magics (no CRC to check) or valid CRCs. */
int
recover_crc_ok(void *buf, int bsize, uint32_t magic, uint16_t magic8)
{
	unsigned long off;

	switch (magic) {
	case XFS_BMAP_CRC_MAGIC:
		off = XFS_BTREE_LBLOCK_CRC_OFF;
		break;
	case XFS_ABTB_CRC_MAGIC:
	case XFS_ABTC_CRC_MAGIC:
	case XFS_IBT_CRC_MAGIC:
	case XFS_FIBT_CRC_MAGIC:
	case XFS_RMAP_CRC_MAGIC:
	case XFS_REFC_CRC_MAGIC:
		off = XFS_BTREE_SBLOCK_CRC_OFF;
		break;
	case XFS_DIR3_DATA_MAGIC:
	case XFS_DIR3_BLOCK_MAGIC:
		off = XFS_DIR3_DATA_CRC_OFF;
		break;
	case XFS_DIR3_FREE_MAGIC:
		off = XFS_DIR3_FREE_CRC_OFF;
		break;
	case XFS_DA3_NODE_MAGIC:
		off = XFS_DA3_NODE_CRC_OFF;
		break;
	case XFS_ATTR3_RMT_MAGIC:
		off = XFS_ATTR3_RMT_CRC_OFF;
		break;
	case XFS_SYMLINK_MAGIC:
		off = XFS_SYMLINK_CRC_OFF;
		break;
	default:
		/* attr3-leaf magic lives at offset 8, not 0 */
		if (magic8 == XFS_ATTR3_LEAF_MAGIC) {
			off = XFS_ATTR3_LEAF_CRC_OFF;
			break;
		}
		/* v2 (non-CRC) magic or unrecognized — nothing to verify */
		return 1;
	}
	return xfs_verify_cksum((char *)buf, (size_t)bsize, off) ? 1 : 0;
}

static void
process_free_block(recovery_context_t *ctx, void *buf,
		    xfs_agnumber_t agno, xfs_agblock_t agbno)
{
	uint32_t magic;
	uint16_t magic8;
	int bsize = ctx->mp->m_sb.sb_blocksize;

	magic = be32_to_cpu(*(uint32_t *)buf);

	/* Xattr leaf blocks have magic at offset 8 (da3_blkinfo) */
	magic8 = be16_to_cpu(*(uint16_t *)((char *)buf + 8));

	/* B6: verify V5 metadata-block CRCs.  A stale CRC after a crash does
	 * NOT mean the payload is bad, so by default we still process the
	 * block (best-effort recovery) and just count the mismatch; in strict
	 * mode (-s) we skip CRC-broken blocks to avoid mis-interpreting them. */
	if (!recover_crc_ok(buf, bsize, magic, magic8)) {
		ctx->stats.crc_mismatches++;
		if (ctx->flags & RECOV_FLAG_STRICT_VERIFY) {
			if (ctx->flags & RECOV_FLAG_VERBOSE)
				fprintf(stderr,
					"  P3: skip bad-CRC block @ag=%u agbno=%u magic=0x%x\n",
					agno, agbno, magic);
			return;
		}
	}

	switch (magic) {
	case XFS_BMAP_CRC_MAGIC:
	case XFS_BMAP_MAGIC:
		recover_bmbt_process(ctx,
			(struct xfs_btree_block *)buf, agno, agbno);
		break;
	case XFS_DIR2_DATA_MAGIC:
	case XFS_DIR3_DATA_MAGIC:
	case XFS_DIR2_BLOCK_MAGIC:
	case XFS_DIR3_BLOCK_MAGIC:
		recover_dir_process(ctx, buf, agno, agbno);
		break;
	case XFS_SYMLINK_MAGIC:
		recover_symlink_process(ctx, buf, agno, agbno);
		break;
	case XFS_ATTR3_RMT_MAGIC:
		recover_attr_remote_process(ctx, buf, agno, agbno);
		break;
	case XFS_DIR3_FREE_MAGIC:  /* free-index block */
	case XFS_DIR2_FREE_MAGIC:
		ctx->stats.chan[CHAN_C3]++;
		if (ctx->flags & RECOV_FLAG_VERBOSE)
			printf("  C3: dir free-idx magic=0x%x @ag=%u agbno=%u\n",
				magic, agno, agbno);
		break;
	default:
		/* Xattr leaf magic is at offset 8, not 0 */
		if (magic8 == XFS_ATTR3_LEAF_MAGIC ||
		    magic8 == XFS_ATTR_LEAF_MAGIC)
			recover_attr_leaf_process(ctx, buf, agno, agbno);
		else if (recognize_dir3_node(ctx, buf, agno, agbno, magic8))
			/* handled */;
		else
			recover_carve_check(ctx, buf, agno, agbno);
		break;
	}
}

/*
 * Walk the BNO (block number) free-space B+tree for a single AG.
 * Iterates every free block and calls process_free_block for each.
 */
static int
walk_bno_tree(recovery_context_t *ctx, xfs_agnumber_t agno,
	       xfs_agblock_t root, int nlevels)
{
	struct xfs_mount *mp = ctx->mp;
	struct xfs_btree_block *block;
	struct xfs_buf *bp;
	xfs_daddr_t daddr;
	int i, nrecs;
	int bsize = mp->m_sb.sb_blocksize;
	void *buf;
	uint64_t block_count = 0, skip_count = 0;

	if (root == 0 || nlevels == 0)
		return 0;
	/* B3b: a corrupt AGF nlevels could drive pathological recursion. */
	if (nlevels < 0 || nlevels > RECOV_BTREE_MAXLEVEL)
		return 0;

	daddr = XFS_AGB_TO_DADDR(mp, agno, root);
	/* btree root blocks are 1 fsblock, not 1 sector: XFS_FSS_TO_BB
	 * reads only 512 B on a 512 B-sector fs, leaving the key/pointer
	 * arrays past offset 512 unread (OOB -> garbage/zero, crashes on
	 * multi-level btrees).  Use m_bsize = XFS_FSB_TO_BB(mp,1). */
	bp = read_meta_buf(mp, daddr, mp->m_bsize);
	if (!bp)
		return -1;

	block = bp->b_addr;

	if (be16_to_cpu(block->bb_level) == 0) {
		/* Leaf — process free extent records */
		nrecs = be16_to_cpu(block->bb_numrecs);
		nrecs = btree_clamp_numrecs(nrecs,
			xfs_allocbt_maxrecs(mp, mp->m_sb.sb_blocksize, 1));

		/* C1: batch-read contiguous free extents.  A free extent
		 * (start,len) is contiguous on disk, so read up to 4 MiB at
		 * once (one pread per batch) instead of one pread per block —
		 * a big syscall reduction on fragmented free space. */
		int batch_blocks = (4 * 1024 * 1024) / bsize;
		if (batch_blocks < 1) batch_blocks = 1;
		char *batch = malloc((size_t)batch_blocks * bsize);
		if (!batch) batch_blocks = 0;

		for (i = 0; i < nrecs; i++) {
			xfs_alloc_rec_t *rec;
			xfs_agblock_t start, len;
			xfs_agblock_t blk;

			rec = XFS_ALLOC_REC_ADDR(mp, block, i + 1);
			start = be32_to_cpu(rec->ar_startblock);
			len = be32_to_cpu(rec->ar_blockcount);

			for (blk = start; blk < start + len; ) {
				uint64_t remaining = (uint64_t)(start + len) - blk;
				int this_batch = remaining < (uint64_t)batch_blocks
					? (int)remaining : batch_blocks;

				if (batch_blocks > 0) {
					xfs_daddr_t bdaddr =
						XFS_AGB_TO_DADDR(mp, agno, blk);
					ssize_t got = pread(ctx->device_fd,
						batch, (size_t)this_batch * bsize,
						(off_t)bdaddr * BBSIZE);
					int got_blocks = got > 0 ? got / bsize : 0;
					int b;
					for (b = 0; b < got_blocks; b++) {
						block_count++;
						process_free_block(ctx,
							batch + (size_t)b * bsize,
							agno, blk + b);
						if ((block_count % 10000) == 0 &&
						    (ctx->flags & RECOV_FLAG_VERBOSE))
							printf("  P3: scanned %llu free blocks (AG %u)\n",
								(unsigned long long)block_count, agno);
					}
					/* advance by the intended batch; unread
					 * tail (short read / I/O error) skipped */
					skip_count += this_batch - got_blocks;
					blk += this_batch;
				} else {
					/* no batch buffer — fall back to per-block */
					buf = read_inode_chunk(ctx,
						XFS_AGB_TO_DADDR(mp, agno, blk),
						bsize);
					if (!buf) { skip_count++; blk++; continue; }
					block_count++;
					process_free_block(ctx, buf, agno, blk);
					free(buf);
					blk++;
				}
			}
		}
		free(batch);
	} else {
		/* Internal node — recurse into children */
		xfs_alloc_ptr_t *pp;
		nrecs = be16_to_cpu(block->bb_numrecs);
		nrecs = btree_clamp_numrecs(nrecs,
			xfs_allocbt_maxrecs(mp, mp->m_sb.sb_blocksize, 0));

		pp = XFS_ALLOC_PTR_ADDR(mp, block, 1,
				xfs_allocbt_maxrecs(mp, mp->m_sb.sb_blocksize, 0));

		for (i = 0; i < nrecs; i++) {
			xfs_agblock_t child_blk;

			child_blk = be32_to_cpu(pp[i]);
			/* B2: skip corrupt child pointers. */
			if (!btree_agbino_in_ag(mp, child_blk))
				continue;
			walk_bno_tree(ctx, agno, child_blk, nlevels - 1);
		}
	}

	libxfs_putbuf(bp);

	if (ctx->flags & RECOV_FLAG_VERBOSE)
		printf("  P3: AG %u complete — %llu blocks scanned, %llu skipped\n",
			agno, (unsigned long long)block_count,
			(unsigned long long)skip_count);

	return 0;
}

static int
pass3_free_space(recovery_context_t *ctx)
{
	struct xfs_mount *mp = ctx->mp;
	xfs_agnumber_t agno, agcount;
	agcount = mp->m_sb.sb_agcount;
	if (ctx->flags & RECOV_FLAG_VERBOSE)
		printf("Pass 3: scanning free space (C2+ magic dispatch)\n");

	/* D7: resume at the last completed AG within Pass 3. */
	xfs_agnumber_t start_ag = ctx->cp_pass3_ag;
	if (start_ag > agcount)
		start_ag = 0;
	if (start_ag > 0 && !(ctx->flags & RECOV_FLAG_NO_CHECKPOINT))
		fprintf(stderr, "Pass 3: resuming at AG %u (checkpoint)\n",
			(unsigned)start_ag);

	for (agno = start_ag; agno < agcount; agno++) {
		xfs_agblock_t root;
		int nlevels;

		root = ctx->ag_info[agno].bno_root;
		nlevels = ctx->ag_info[agno].bno_levels;

		if (root == 0 || nlevels == 0) {
			/* still advance the checkpoint past empty AGs */
			recover_checkpoint_progress(ctx, 3, agno + 1);
			continue;
		}

		if (ctx->flags & RECOV_FLAG_VERBOSE)
			printf("  AG %u BNO: root=%u levels=%d\n",
				agno, root, nlevels);

		walk_bno_tree(ctx, agno, root, nlevels);

		/* D7: checkpoint progress after each AG so a crash resumes here. */
		recover_checkpoint_progress(ctx, 3, agno + 1);
	}

	return 0;
}

