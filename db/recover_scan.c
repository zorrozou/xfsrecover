/*
 * XFS Data Recovery — Unified Scan Engine
 *
 * Pass layout:
 *   Pass 1: AG headers (AGF + AGI + AGFL) — collect roots and the freelist
 *   Pass 2: Inode B+tree walk — C1 classification, live-inode registry
 *   Pass 3: one sequential sweep of free space (whole device in raw mode):
 *           metadata magic dispatch, dinode collection, carve hits, G4 runs
 *   Pass 4: RMAP B+tree walk (C5)       Pass 4.5: refcount btree
 *   Pass 5: Journal scan (C4)           Pass 6: RMAP -> BMBT rebuild
 *   Pass 7: stale dinode copies (G2)    Pass 8: carving + G4 emission
 */
#include "libxfs.h"
#include "recover.h"
#include "recover_util.h"
#include "libxlog.h"
#include "xfs_ialloc_btree.h"
#include "xfs_alloc_btree.h"
#include <sys/stat.h>
#include <sys/types.h>

#define SWEEP_BATCH (4 * 1024 * 1024)

/* Forward declarations */
static int pass1_ag_headers(recovery_context_t *ctx);
static int pass2_inode_btree(recovery_context_t *ctx);
static int pass3_free_space(recovery_context_t *ctx);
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

	uint64_t total_bb = mp->m_sb.sb_dblocks * (mp->m_sb.sb_blocksize / BBSIZE);
	if (daddr < 0 || nbbs <= 0 || (uint64_t)daddr >= total_bb ||
	    (uint64_t)nbbs > total_bb - (uint64_t)daddr)
		return NULL;
	bp = libxfs_readbuf(mp->m_ddev_targp, daddr, nbbs, 0, NULL);
	if (!bp || bp->b_error) {
		if (bp)
			libxfs_putbuf(bp);
		return NULL;
	}
	return bp;
}

/* V5 short btrees self-identify the AG and filesystem. Strict mode also
 * rejects corrupted checksums before traversing record arrays. */
int
recover_short_btree_valid(recovery_context_t *ctx, struct xfs_btree_block *block,
                          xfs_agnumber_t agno)
{
	if (be32_to_cpu(block->bb_u.s.bb_owner) != agno ||
	    memcmp(&block->bb_u.s.bb_uuid, &ctx->mp->m_sb.sb_meta_uuid, sizeof(uuid_t)))
		return 0;
	if ((ctx->flags & RECOV_FLAG_STRICT_VERIFY) &&
	    !xfs_verify_cksum((char *)block, ctx->mp->m_sb.sb_blocksize, XFS_BTREE_SBLOCK_CRC_OFF)) {
		ctx->stats.crc_mismatches++;
		return 0;
	}
	return 1;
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

/* ─── Pass 2: Inode B+tree walk (C1) ───
 *
 * R7: the inobt walk is now truly recursive.  The old scan_ag_inodes only
 * descended ONE level (root -> child) and processed child blocks only when
 * they were leaves (bb_level==0); a 3+-level inobt (large filesystems with
 * many inodes per AG) silently lost every grandchild leaf chunk.  This
 * mirrors walk_bno_tree's recursion. */

/* Process every leaf record (inode chunk) in an inobt leaf block. */
static void
process_inobt_leaf(recovery_context_t *ctx, xfs_agnumber_t agno,
		   struct xfs_btree_block *block)
{
	struct xfs_mount *mp = ctx->mp;
	int bsize = mp->m_sb.sb_blocksize;
	int isize = mp->m_sb.sb_inodesize;
	int inodes_per_block = bsize / isize;
	int i, nrecs;

	nrecs = be16_to_cpu(block->bb_numrecs);
	nrecs = btree_clamp_numrecs(nrecs,
		xfs_inobt_maxrecs(mp, mp->m_sb.sb_blocksize, 1));

	for (i = 0; i < nrecs; i++) {
		struct xfs_inobt_rec_incore irec;
		xfs_inobt_btrec_to_irec(mp,
			(union xfs_btree_rec *)XFS_INOBT_REC_ADDR(mp, block, i + 1), &irec);
		/* Chunks are aligned to sb_inoalignmt, which can be smaller than
		 * a chunk (V4, align=0): only require that the chunk lies inside
		 * the AG.  The per-block reads below re-check every address. */
		if ((uint64_t)XFS_AGINO_TO_AGBNO(mp, irec.ir_startino) >= mp->m_sb.sb_agblocks)
			continue;
		/* A 64-inode chunk can occupy only part of a large filesystem
		 * block. Use inode offsets rather than truncating chunk/block size. */
		for (int slot = 0; slot < XFS_INODES_PER_CHUNK; ) {
			uint64_t agino = (uint64_t)irec.ir_startino + slot;
			xfs_agblock_t agbno = agino / inodes_per_block;
			int first = agino % inodes_per_block;
			int count = min(inodes_per_block - first, XFS_INODES_PER_CHUNK - slot);
			uint64_t linear;
			if (!agbno || !recover_extent_device_block(mp,
			    XFS_AGB_TO_FSB(mp, agno, agbno), 1, 0, &linear)) break;
			void *buf = read_inode_chunk(ctx, linear * (bsize / BBSIZE), bsize);
			if (buf) {
				for (int j = 0; j < count; j++) {
					int index = slot + j;
					if (irec.ir_holemask & (1U << (index / XFS_INODES_PER_HOLEMASK_BIT))) continue;
					struct xfs_dinode *dip = (struct xfs_dinode *)
						((char *)buf + (first + j) * isize);
					/* Free slot: an invalidated cluster keeps the
					 * pre-delete dinode; examine it in Pass 7. */
					if (irec.ir_free & (1ULL << index)) {
						xfs_ino_t fino = XFS_AGINO_TO_INO(mp, agno, agino + j);
						if (be16_to_cpu(dip->di_magic) != XFS_DINODE_MAGIC)
							continue;
						if (dip->di_mode || dinode_get_nextents(dip))
							recover_dinode_home_hit(ctx, dip, fino);
						else
							recover_inode_residue(ctx, dip, fino);
						continue;
					}
					ctx->stats.inodes_total++;
					recover_inode_process(ctx, dip,
						XFS_AGINO_TO_INO(mp, agno, agino + j), agno, agbno, first + j,
						SLOT_ALLOCATED);
				}
				free(buf);
			}
			slot += count;
		}
	}
}

/* Recursively walk an inobt block: leaf -> process_inobt_leaf; internal ->
 * recurse into children.  Handles arbitrary btree depth. */
static void
walk_inobt_block(recovery_context_t *ctx, xfs_agnumber_t agno,
		 struct xfs_btree_block *block, int level)
{
	struct xfs_mount *mp = ctx->mp;
	int i, nrecs;
	xfs_inobt_ptr_t *pp;

	/* B3: depth guard against corrupt/cyclic btree pointers. */
	uint32_t magic = be32_to_cpu(block->bb_magic);
	if (level < 0 || level > RECOV_BTREE_MAXLEVEL ||
	    be16_to_cpu(block->bb_level) != level ||
	    (magic != XFS_IBT_MAGIC && magic != XFS_IBT_CRC_MAGIC) ||
	    (magic == XFS_IBT_CRC_MAGIC && !recover_short_btree_valid(ctx, block, agno)))
		return;

	if (level == 0) {
		process_inobt_leaf(ctx, agno, block);
		return;
	}

	nrecs = be16_to_cpu(block->bb_numrecs);
	nrecs = btree_clamp_numrecs(nrecs,
		xfs_inobt_maxrecs(mp, mp->m_sb.sb_blocksize, 0));
	/* PTR_ADDR's last arg is the btree geometry MAX record count
	 * (pointers sit after a full-capacity key array), NOT nrecs. */
	pp = XFS_INOBT_PTR_ADDR(mp, block, 1,
		xfs_inobt_maxrecs(mp, mp->m_sb.sb_blocksize, 0));

	for (i = 0; i < nrecs; i++) {
		xfs_agblock_t child_blk;
		struct xfs_buf *child_bp;
		xfs_daddr_t daddr;
		struct xfs_btree_block *child;

		child_blk = be32_to_cpu(pp[i]);
		/* B2: skip corrupt child pointers. */
		if (!btree_agbino_in_ag(mp, child_blk))
			continue;
		daddr = XFS_AGB_TO_DADDR(mp, agno, child_blk);
		/* btree blocks are 1 fsblock (m_bsize = XFS_FSB_TO_BB(mp,1)). */
		child_bp = read_meta_buf(mp, daddr, mp->m_bsize);
		if (!child_bp)
			continue;
		child = child_bp->b_addr;
		/* B4: recurse with level-1 (decrementing) rather than trusting
		 * child->bb_level.  A corrupt/cyclic pointer whose child claims
		 * the same level would otherwise loop forever (the MAXLEVEL guard
		 * only catches blocks that *claim* a high level, not same-level
		 * cycles).  Decrementing guarantees termination; a level mismatch
		 * with the child's bb_level just means we treat it as one level
		 * deeper, which is safe for a recovery walk. */
		walk_inobt_block(ctx, agno, child, level - 1);
		libxfs_putbuf(child_bp);
	}
}

/* Recover one on-disk inode as deleted after the journal showed that it
 * was unlinked after its last flush (see journal_revoke_unlinked). */
int
recover_inode_reread(recovery_context_t *ctx, xfs_ino_t ino)
{
	struct xfs_mount *mp = ctx->mp;
	xfs_agnumber_t agno = XFS_INO_TO_AGNO(mp, ino);
	xfs_agblock_t agbno = XFS_INO_TO_AGBNO(mp, ino);
	int bsize = mp->m_sb.sb_blocksize, off = XFS_INO_TO_OFFSET(mp, ino);
	uint64_t linear;

	if (agno >= mp->m_sb.sb_agcount ||
	    !recover_extent_device_block(mp, XFS_AGB_TO_FSB(mp, agno, agbno), 1, 0, &linear))
		return -1;
	char *buf = read_inode_chunk(ctx, linear * (bsize / BBSIZE), bsize);
	if (!buf)
		return -1;
	int ret = recover_inode_process(ctx,
		(struct xfs_dinode *)(buf + off * mp->m_sb.sb_inodesize), ino, agno,
		agbno, off, SLOT_JOURNAL_UNLINKED);
	free(buf);
	return ret;
}

/* ─── Main entry point ─── */

int
run_recovery(recovery_context_t *ctx)
{
	int ret;

	if (!ctx || !ctx->mp || !ctx->device_path)
		return -1;

	/* Ensure output directory exists */
	ret = recover_output_init(ctx);
	if (ret)
		return ret;

	/* M8: a previous checkpoint is reported and discarded */
	recover_checkpoint_load(ctx);

	/* R1: raw/force mode — SB was invalid/foreign, so structured passes
	 * (which need a valid AG/inobt/rmap/journal layout) are skipped.
	 * Only the physical backstops run: G2 (Pass 7) + G4 (Pass 8). */
	if (ctx->flags & RECOV_FLAG_RAW_SCAN) {
		recover_progress(ctx, "RAW mode: skipping Pass 1-6 (no valid XFS SB)");
		recover_progress(ctx, "Pass 3: whole-device sweep (raw)");
		range_list_add(&ctx->scan_space, 0, ctx->mp->m_sb.sb_dblocks);
		recover_sweep_space(ctx);
		/* With a backup superblock the log location is known: its
		 * committed records still hold names and inode cores that the
		 * new filesystem's metadata overwrote. */
		if (!(ctx->flags & RECOV_FLAG_NO_JOURNAL)) {
			recover_progress(ctx, "Pass 5: journal scan (C4, raw)");
			recover_journal_scan(ctx);
		}
		if (!(ctx->flags & RECOV_FLAG_NO_PHYSSCAN)) {
			recover_progress(ctx, "Pass 7: full-device dinode magic scan (G2, raw)");
			recover_phys_scan(ctx);
			recover_pass_done(ctx, 8);
		}
		if (ctx->nprev) {
			recover_progress(ctx, "Pass 7.6: earlier filesystems on the device");
			recover_prev_fs_emit(ctx);
		}
		recover_progress(ctx, "Pass 8: signature carving (C6, raw)");
		recover_carve_emit_all(ctx);
		if (!(ctx->flags & RECOV_FLAG_NO_SEGSCAN)) {
			recover_progress(ctx, "Pass 8: continuous-segment aggregation (G4, raw)");
			recover_seg_scan(ctx);
			recover_pass_done(ctx, 9);
		}
		recover_progress(ctx, "Finalizing output");
		return recover_output_finish(ctx);
	}

	/* The V1 checkpoint holds no recovery state, so every pass always runs
	 * (recover_checkpoint_load resets passes_done); see recover_correlate.c. */
	recover_progress(ctx, "Pass 1: AG headers");
	ret = pass1_ag_headers(ctx);
	if (ret) {
		fprintf(stderr, "Pass 1 failed: %d\n", ret);
		return ret;
	}
	recover_pass_done(ctx, 1);

	recover_progress(ctx, "Pass 2: inode btree walk (C1)");
	pass2_inode_btree(ctx);
	recover_pass_done(ctx, 2);

	recover_progress(ctx, "Pass 3: free space scan");
	pass3_free_space(ctx);
	recover_pass_done(ctx, 3);

	if (ctx->flags & RECOV_FLAG_HAS_RMAPBT) {
		recover_progress(ctx, "Pass 4: RMAP btree walk (C5)");
		recover_rmap_walk(ctx);
		recover_pass_done(ctx, 4);
	}
	if (ctx->flags & RECOV_FLAG_HAS_REFLINK) {
		recover_progress(ctx, "Pass 4.5: refcount btree (D2/E3)");
		recover_refcount_walk(ctx);
		recover_pass_done(ctx, 5);
	}
	if (!(ctx->flags & RECOV_FLAG_NO_JOURNAL)) {
		recover_progress(ctx, "Pass 5: journal scan (C4)");
		recover_journal_scan(ctx);
		recover_pass_done(ctx, 6);
	}
	/* Pass 6: M9/G1 RMAP → BMBT reconstruction for owners whose inode is
	 * gone or unreadable. */
	if (ctx->flags & RECOV_FLAG_HAS_RMAPBT) {
		recover_progress(ctx, "Pass 6: RMAP→BMBT reconstruction (G1)");
		recover_repair_rmap_to_bmbt(ctx);
		recover_pass_done(ctx, 7);
	}

	/* Pass 7: G2 — stale dinode copies collected by the Pass 3 sweep
	 * (free space) plus the internal log region.  Catches inode copies the
	 * structured passes missed: freed chunks whose blocks were returned to
	 * free space, log-resident inode buffers, old-fs residue.
	 * Skipped if RECOV_FLAG_NO_PHYSSCAN set. */
	if (!(ctx->flags & RECOV_FLAG_NO_PHYSSCAN)) {
		recover_progress(ctx, "Pass 7: stale dinode copies (G2)");
		recover_phys_scan(ctx);
		recover_pass_done(ctx, 8);
	}

	/* Pass 7.5: C8 — deleted inodes that no channel above recovered,
	 * rebuilt from stale RMAP records, orphan BMBT leaves and freed-inode
	 * residue (only blocks that are still free). */
	recover_progress(ctx, "Pass 7.5: deleted-file reconstruction (C8)");
	recover_evidence_emit(ctx);

	/* Pass 7.6: files of earlier filesystems (device reformatted). */
	if (ctx->nprev) {
		recover_progress(ctx, "Pass 7.6: earlier filesystems on the device");
		recover_prev_fs_emit(ctx);
	}

	/* Pass 8: signature carving (C6) and G4 raw segments — both from the
	 * Pass 3 sweep, emitted only now so that blocks recovered by any
	 * inode-based channel are excluded.  Live files are never in scope:
	 * the sweep covers free space only. */
	recover_progress(ctx, "Pass 8: signature carving (C6)");
	recover_carve_emit_all(ctx);
	if (!(ctx->flags & RECOV_FLAG_NO_SEGSCAN)) {
		recover_progress(ctx, "Pass 8: free-space segment aggregation (G4)");
		recover_seg_scan(ctx);
		recover_pass_done(ctx, 9);
	}

	recover_progress(ctx, "Finalizing output");

	/* Finalize output */
	return recover_output_finish(ctx);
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
			ctx->ag_headers_bad++;
			continue;
		}

		/* Read AGF */
		daddr = XFS_AG_DADDR(mp, agno, XFS_AGF_DADDR(mp));
		agf_bp = read_meta_buf(mp, daddr, XFS_FSS_TO_BB(mp, 1));
		if (!agf_bp) {
			fprintf(stderr, "Pass 1: cannot read AGF %u\n", agno);
			ctx->ag_headers_bad++;
			libxfs_putbuf(agi_bp);
			continue;
		}
		agf = XFS_BUF_TO_AGF(agf_bp);
		struct xfs_agi *agi_chk = XFS_BUF_TO_AGI(agi_bp);
		if (be32_to_cpu(agf->agf_magicnum) != XFS_AGF_MAGIC ||
		    be32_to_cpu(agf->agf_seqno) != agno ||
		    be32_to_cpu(agi_chk->agi_magicnum) != XFS_AGI_MAGIC ||
		    be32_to_cpu(agi_chk->agi_seqno) != agno) {
			fprintf(stderr, "Pass 1: AG %u header damaged (AGF/AGI magic or seqno)\n", agno);
			ctx->ag_headers_bad++;
		}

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

		/* M2/B1: AGFL blocks were released from btrees but not yet
		 * returned to the bnobt.  They often hold orphan BMBT/dir/rmap
		 * blocks of deleted files, so the Pass 3 sweep visits them. */
		{
			struct xfs_buf *agfl_bp = read_meta_buf(mp,
				XFS_AG_DADDR(mp, agno, XFS_AGFL_DADDR(mp)),
				XFS_FSS_TO_BB(mp, 1));
			if (agfl_bp) {
				/* V5 AGFL has a CRC header; the bno array follows it. */
				int hdr_off = xfs_sb_version_hascrc(&mp->m_sb) ?
					(int)offsetof(struct xfs_agfl, agfl_bno) : 0;
				uint32_t agfl_size = (mp->m_sb.sb_sectsize - hdr_off) /
					sizeof(__be32);
				__be32 *agfl_bno = (__be32 *)((char *)agfl_bp->b_addr + hdr_off);
				uint32_t first = be32_to_cpu(agf->agf_flfirst);
				uint32_t count = be32_to_cpu(agf->agf_flcount);
				int hits = 0;
				if (first >= agfl_size || count > agfl_size) count = 0;
				for (uint32_t k = 0; k < count; k++) {
					xfs_agblock_t fbno = be32_to_cpu(agfl_bno[(first + k) % agfl_size]);
					if (fbno && fbno < mp->m_sb.sb_agblocks &&
					    !range_list_add(&ctx->scan_space,
						(uint64_t)agno * mp->m_sb.sb_agblocks + fbno, 1))
						hits++;
				}
				libxfs_putbuf(agfl_bp);
				if (ctx->flags & RECOV_FLAG_VERBOSE)
					printf("  AG %u AGFL: scanned %d entries\n", agno, hits);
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

	/* R7: recursive inobt walk (walk_inobt_block) handles arbitrary
	 * btree depth — previously only one level was descended, losing
	 * chunks on 3+-level inobt (large filesystems). */
	walk_inobt_block(ctx, agno, block, be16_to_cpu(block->bb_level));

	libxfs_putbuf(bp);
	return 0;
}

/* Does the block at linear block lin start an inode cluster?  V3 dinodes
 * name themselves (di_ino + UUID + CRC); V1/V2 need the magic in every
 * slot of the block. */
static int
block_is_inode_cluster(recovery_context_t *ctx, const char *buf, uint64_t lin)
{
	struct xfs_mount *mp = ctx->mp;
	int isize = mp->m_sb.sb_inodesize, n = mp->m_sb.sb_inopblock;
	const struct xfs_dinode *d = (const void *)buf;
	if (be16_to_cpu(d->di_magic) != XFS_DINODE_MAGIC)
		return 0;
	if (d->di_version == 3) {
		xfs_agnumber_t agno = lin / mp->m_sb.sb_agblocks;
		xfs_agblock_t agbno = lin % mp->m_sb.sb_agblocks;
		return be64_to_cpu(d->di_ino) == XFS_AGINO_TO_INO(mp, agno,
				XFS_AGB_TO_AGINO(mp, agbno)) &&
		       !memcmp(&d->di_uuid, &mp->m_sb.sb_meta_uuid, sizeof(uuid_t)) &&
		       xfs_verify_cksum((char *)d, isize, XFS_DINODE_CRC_OFF);
	}
	for (int i = 0; i < n; i++)
		if (be16_to_cpu(((const struct xfs_dinode *)(buf + i * isize))->di_magic) !=
		    XFS_DINODE_MAGIC)
			return 0;
	return 1;
}

/* The inode btree of this AG is missing or incomplete: find inode clusters
 * by reading the whole AG and treat every in-use dinode (mode set, linked)
 * as allocated, every other one as a free slot.  This is what makes files
 * of a filesystem with destroyed AGI/inobt reachable again. */
static void
scan_ag_for_inodes(recovery_context_t *ctx, xfs_agnumber_t agno)
{
	struct xfs_mount *mp = ctx->mp;
	uint64_t bsize = mp->m_sb.sb_blocksize, isize = mp->m_sb.sb_inodesize;
	uint64_t start = (uint64_t)agno * mp->m_sb.sb_agblocks;
	uint64_t len = min((uint64_t)mp->m_sb.sb_agblocks, mp->m_sb.sb_dblocks - start);
	uint64_t batch = SWEEP_BATCH / bsize, found = 0;
	char *buf = malloc(batch * bsize);
	if (!buf)
		return;
	fprintf(stderr, "Pass 2: AG %u inode btree damaged; scanning the AG for inode clusters\n",
		agno);
	for (uint64_t b = 0, step; b < len; b += step) {
		uint64_t want = min(batch, len - b);
		ssize_t got = pread(ctx->device_fd, buf, want * bsize,
				    (off_t)((start + b) * bsize));
		/* a bad sector cuts the read short: go on right after it */
		step = got > 0 ? (uint64_t)got / bsize : 0;
		if (got < 0)
			recover_read_errors++;
		if (step < want)
			step++;
		for (uint64_t k = 0; got > 0 && k < (uint64_t)got / bsize; k++) {
			char *blk = buf + k * bsize;
			if (!block_is_inode_cluster(ctx, blk, start + b + k))
				continue;
			found++;
			xfs_agblock_t agbno = b + k;
			for (int j = 0; j < mp->m_sb.sb_inopblock; j++) {
				struct xfs_dinode *dip = (void *)(blk + j * isize);
				xfs_ino_t ino = XFS_AGINO_TO_INO(mp, agno,
					XFS_AGB_TO_AGINO(mp, agbno) + j);
				/* already handled by the partial inobt walk */
				if (be16_to_cpu(dip->di_magic) != XFS_DINODE_MAGIC ||
				    recover_is_live(ctx, ino, NULL) ||
				    recover_ino_already_output(ctx, ino))
					continue;
				if (dip->di_mode && be32_to_cpu(dip->di_nlink)) {
					ctx->stats.inodes_total++;
					recover_inode_process(ctx, dip, ino, agno, agbno, j,
							      SLOT_ALLOCATED);
				} else if (dip->di_mode || dinode_get_nextents(dip)) {
					recover_dinode_home_hit(ctx, dip, ino);
				} else {
					recover_inode_residue(ctx, dip, ino);
				}
			}
		}
		recover_progress(ctx, "  AG %u inode scan %llu / %llu blocks", agno,
			(unsigned long long)(b + want), (unsigned long long)len);
	}
	free(buf);
	if (ctx->flags & RECOV_FLAG_VERBOSE)
		printf("  AG %u: %llu inode cluster blocks found by scanning\n", agno,
			(unsigned long long)found);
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

	/* An AG whose AGF or AGI is unreadable makes the filesystem
	 * unmountable: its live files are only reachable through us. */
	if (!(ctx->flags & RECOV_FLAG_SALVAGE_ALL) && ctx->ag_headers_bad) {
		fprintf(stderr, "Pass 2: %u AG header(s) damaged — the filesystem cannot be mounted;\n"
			"  exporting live files too (-A)\n", ctx->ag_headers_bad);
		ctx->flags |= RECOV_FLAG_SALVAGE_ALL;
	}
	for (agno = 0; agno < agcount; agno++) {
		struct xfs_buf *agi_bp;
		struct xfs_agi *agi;
		xfs_daddr_t daddr;
		uint64_t before = ctx->stats.inodes_total;
		uint64_t expect = 0;

		daddr = XFS_AG_DADDR(mp, agno, XFS_AGI_DADDR(mp));
		agi_bp = read_meta_buf(mp, daddr, XFS_FSS_TO_BB(mp, 1));
		ret = -1;
		if (agi_bp) {
			agi = XFS_BUF_TO_AGI(agi_bp);
			if (be32_to_cpu(agi->agi_magicnum) == XFS_AGI_MAGIC &&
			    be32_to_cpu(agi->agi_seqno) == agno) {
				expect = be32_to_cpu(agi->agi_count) -
					 min(be32_to_cpu(agi->agi_freecount),
					     be32_to_cpu(agi->agi_count));
				ret = scan_ag_inodes(ctx, agno, agi);
			}
			libxfs_putbuf(agi_bp);
		}
		/* AGI unreadable, inobt walk failed, or fewer allocated inodes
		 * reached than the AGI counts: find the clusters by scanning. */
		if (ret || ctx->stats.inodes_total - before < expect) {
			if (ctx->flags & RECOV_FLAG_VERBOSE)
				fprintf(stderr, "Pass 2: AG %u: inobt gave %llu of %llu inodes\n",
					agno, (unsigned long long)(ctx->stats.inodes_total - before),
					(unsigned long long)expect);
			ctx->stats.inodes_total = before;
			scan_ag_for_inodes(ctx, agno);
		}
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

/* Dispatch one block from free space / AGFL / raw sweep by its magic.
 * Metadata parsers that decode block addresses need real geometry, so in
 * raw mode only self-contained structures (names, symlinks, attrs) run. */
static void
process_free_block(recovery_context_t *ctx, void *buf,
		    xfs_agnumber_t agno, xfs_agblock_t agbno)
{
	uint32_t magic;
	uint16_t magic8;
	int bsize = ctx->mp->m_sb.sb_blocksize;
	int raw = !!(ctx->flags & RECOV_FLAG_RAW_SCAN);

	magic = be32_to_cpu(*(uint32_t *)buf);

	/* Xattr leaf blocks have magic at offset 8 (da3_blkinfo) */
	magic8 = be16_to_cpu(*(uint16_t *)((char *)buf + 8));

	/* B6: verify V5 metadata-block CRCs.  A stale CRC after a crash does
	 * NOT mean the payload is bad, so by default we still process the
	 * block (best-effort recovery) and just count the mismatch; in strict
	 * mode (-s) we skip CRC-broken blocks to avoid mis-interpreting them. */
	/* A multi-block directory block's CRC covers all its blocks, which only
	 * recover_dir_process_len sees. */
	int multiblock_dir = ctx->mp->m_sb.sb_dirblklog &&
		(magic == XFS_DIR3_DATA_MAGIC || magic == XFS_DIR3_BLOCK_MAGIC);
	if (!multiblock_dir && !recover_crc_ok(buf, bsize, magic, magic8)) {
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
		if (!raw)
			recover_bmbt_process(ctx,
				(struct xfs_btree_block *)buf, agno, agbno);
		break;
	case XFS_DIR2_DATA_MAGIC:
	case XFS_DIR3_DATA_MAGIC:
	case XFS_DIR2_BLOCK_MAGIC:
	case XFS_DIR3_BLOCK_MAGIC:
		if (ctx->mp->m_sb.sb_dirblklog) {
			/* a directory block spans several filesystem blocks */
			int dlen = bsize << ctx->mp->m_sb.sb_dirblklog;
			char *dbuf = malloc(dlen);
			uint64_t lin = (uint64_t)agno * ctx->mp->m_sb.sb_agblocks + agbno;
			if (dbuf && pread(ctx->device_fd, dbuf, dlen, (off_t)(lin * bsize)) == dlen)
				recover_dir_process_len(ctx, dbuf, dlen, agno, agbno);
			free(dbuf);
		} else {
			recover_dir_process(ctx, buf, agno, agbno);
		}
		break;
	case XFS_SYMLINK_MAGIC:
		recover_symlink_process(ctx, buf, agno, agbno);
		break;
	case XFS_RMAP_CRC_MAGIC:
		/* freed rmapbt block: stale (owner, offset, extent) records */
		if (!raw || (ctx->flags & RECOV_FLAG_RAW_TRUSTED_SB))
			recover_rmap_stale_block(ctx, buf);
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
		else
			recognize_dir3_node(ctx, buf, agno, agbno, magic8);
		break;
	}
}

/* ─── Pass 3: free-space sweep ─── */

/* Collect the free extents of one AG's bnobt into ctx->scan_space.
 * Returns 0 on success, -1 if the tree could not be walked completely. */
static int
collect_bno_tree(recovery_context_t *ctx, xfs_agnumber_t agno,
		 xfs_agblock_t root, int level)
{
	struct xfs_mount *mp = ctx->mp;
	struct xfs_btree_block *block;
	struct xfs_buf *bp;
	int i, nrecs, ret = 0;

	/* B3b: a corrupt AGF nlevels could drive pathological recursion. */
	if (level < 0 || level >= RECOV_BTREE_MAXLEVEL ||
	    !btree_agbino_in_ag(mp, root))
		return -1;
	/* btree blocks are 1 fsblock, not 1 sector: XFS_FSS_TO_BB would read
	 * only 512 B on a 512 B-sector fs.  Use m_bsize = XFS_FSB_TO_BB(mp,1). */
	bp = read_meta_buf(mp, XFS_AGB_TO_DADDR(mp, agno, root), mp->m_bsize);
	if (!bp)
		return -1;
	block = bp->b_addr;
	uint32_t magic = be32_to_cpu(block->bb_magic);
	if (be16_to_cpu(block->bb_level) != level ||
	    (magic != XFS_ABTB_MAGIC && magic != XFS_ABTB_CRC_MAGIC) ||
	    (magic == XFS_ABTB_CRC_MAGIC && !recover_short_btree_valid(ctx, block, agno))) {
		libxfs_putbuf(bp);
		return -1;
	}

	nrecs = be16_to_cpu(block->bb_numrecs);
	if (level == 0) {
		nrecs = btree_clamp_numrecs(nrecs,
			xfs_allocbt_maxrecs(mp, mp->m_sb.sb_blocksize, 1));
		for (i = 0; i < nrecs; i++) {
			xfs_alloc_rec_t *rec = XFS_ALLOC_REC_ADDR(mp, block, i + 1);
			xfs_agblock_t start = be32_to_cpu(rec->ar_startblock);
			xfs_agblock_t len = be32_to_cpu(rec->ar_blockcount);
			uint64_t linear;
			if (!recover_extent_device_block(mp, XFS_AGB_TO_FSB(mp, agno, start),
					len, 0, &linear)) {
				ret = -1;
				continue;
			}
			range_list_add(&ctx->scan_space, linear, len);
		}
	} else {
		xfs_alloc_ptr_t *pp;
		int maxrecs = xfs_allocbt_maxrecs(mp, mp->m_sb.sb_blocksize, 0);
		nrecs = btree_clamp_numrecs(nrecs, maxrecs);
		pp = XFS_ALLOC_PTR_ADDR(mp, block, 1, maxrecs);
		for (i = 0; i < nrecs; i++)
			if (collect_bno_tree(ctx, agno, be32_to_cpu(pp[i]), level - 1))
				ret = -1;
	}
	libxfs_putbuf(bp);
	return ret;
}

struct sweep_state {
	int      seg_active;
	uint64_t seg_start, seg_end;
	int      zero_run;
};

#define SEG_ZERO_GAP 16   /* zero blocks that end a G4 segment */

static void
seg_flush(recovery_context_t *ctx, struct sweep_state *st)
{
	if (st->seg_active)
		range_list_add(&ctx->segments, st->seg_start,
			       st->seg_end - st->seg_start);
	st->seg_active = 0;
	st->zero_run = 0;
}

static int
block_is_zero(const void *buf, int bsize)
{
	const uint64_t *p = buf;
	for (int i = 0; i < bsize / 8; i++)
		if (p[i])
			return 0;
	return 1;
}

/* V5 structures of an earlier filesystem (reformatted device) carry its
 * UUID; defer them to recover_prev_fs_emit.  Returns 1 if deferred. */
static int
prev_fs_block(recovery_context_t *ctx, char *buf, uint64_t byteoff, int avail)
{
	const uuid_t *uuid;
	int ok = 0, blocklen = 0;
	char *full = NULL;

	switch (be32_to_cpu(*(__be32 *)buf)) {
	case XFS_SB_MAGIC:
		uuid = &((struct xfs_dsb *)buf)->sb_uuid;
		if (recover_prev_v4_sb(ctx, buf, byteoff))
			return 1;
		if (recover_uuid_foreign(ctx, uuid))
			ok = xfs_verify_cksum(buf, 512, XFS_SB_CRC_OFF) ||
			     (avail >= 4096 && xfs_verify_cksum(buf, 4096, XFS_SB_CRC_OFF));
		break;
	case XFS_DIR3_DATA_MAGIC:
	case XFS_DIR3_BLOCK_MAGIC:
		uuid = &((struct xfs_dir3_data_hdr *)buf)->hdr.uuid;
		if (recover_uuid_foreign(ctx, uuid))
			ok = recover_prev_dir_len(ctx, buf, avail, byteoff, &full) != 0;
		free(full);
		break;
	case XFS_DIR2_DATA_MAGIC:
	case XFS_DIR2_BLOCK_MAGIC:
		/* No owner in it.  Kept for an earlier V4 filesystem as well; a
		 * V5 filesystem cannot have written it. */
		recover_prev_v4_dirblock(ctx, byteoff);
		return recover_prev_v4_applies(ctx);
	case XFS_RMAP_CRC_MAGIC:
		uuid = &((struct xfs_btree_block *)buf)->bb_u.s.bb_uuid;
		if (recover_uuid_foreign(ctx, uuid))
			ok = blocklen = recover_prev_crc_len(ctx, buf, avail, byteoff, XFS_BTREE_SBLOCK_CRC_OFF);
		break;
	case XFS_BMAP_CRC_MAGIC:
		uuid = &((struct xfs_btree_block *)buf)->bb_u.l.bb_uuid;
		if (recover_uuid_foreign(ctx, uuid))
			ok = blocklen = recover_prev_crc_len(ctx, buf, avail, byteoff, XFS_BTREE_LBLOCK_CRC_OFF);
		break;
	default:
		return 0;
	}
	/* A damaged block is not evidence of another filesystem: it goes
	 * through the normal parsers like any other block. */
	if (!ok || recover_prev_uuid(ctx, uuid) < 0)
		return 0;
	recover_prev_block(ctx, buf, byteoff, uuid, blocklen);
	return 1;
}

/* Examine one block of scan space: G4 segment tracking, metadata
 * dispatch, dinode collection (G2) and carving hits (C6).  avail is the
 * number of blocks from blk to the end of its free region. */
static void
sweep_block(recovery_context_t *ctx, struct sweep_state *st, char *buf,
	    uint64_t blk, uint64_t avail)
{
	struct xfs_mount *mp = ctx->mp;
	int bsize = mp->m_sb.sb_blocksize, isize = mp->m_sb.sb_inodesize;

	if (block_is_zero(buf, bsize)) {
		if (st->seg_active && ++st->zero_run >= SEG_ZERO_GAP)
			seg_flush(ctx, st);
		return;
	}
	if (!st->seg_active) {
		st->seg_active = 1;
		st->seg_start = blk;
	}
	st->seg_end = blk + 1;
	st->zero_run = 0;

	if (be16_to_cpu(*(__be16 *)buf) == XFS_DINODE_MAGIC) {
		/* an earlier V5 filesystem may have used a different inode size:
		 * dinodes are at least 256 bytes, so probe at that granularity */
		int step = isize, version = ((const struct xfs_dinode *)buf)->di_version;
		if (version == 3 && recover_dinode_v3_size((const void *)buf, bsize) != isize)
			step = 256;
		/* no CRC to tell the size of an earlier V4 filesystem's inodes */
		if (version < 3 && step > 256 && bsize >= 512 &&
		    be16_to_cpu(*(__be16 *)(buf + 256)) == XFS_DINODE_MAGIC)
			step = 256;
		for (int pos = 0; pos + (step < isize ? step : isize) <= bsize; pos += step)
			if (be16_to_cpu(*(__be16 *)(buf + pos)) == XFS_DINODE_MAGIC)
				recover_dinode_hit(ctx, buf + pos,
					blk * bsize + pos);
		return;
	}
	/* An earlier filesystem with smaller blocks has metadata inside ours. */
	for (int off = 512; off < bsize; off += 512)
		prev_fs_block(ctx, buf + off, blk * bsize + off, bsize - off);
	if (prev_fs_block(ctx, buf, blk * bsize, bsize))
		return;
	ctx->in_free_space = 1;
	process_free_block(ctx, buf, blk / mp->m_sb.sb_agblocks,
			   blk % mp->m_sb.sb_agblocks);
	ctx->in_free_space = 0;
	int sig = (ctx->flags & RECOV_FLAG_NO_CARVE) ? -1 :
		recover_carve_match(buf, bsize);
	if (sig >= 0) {
		if (ctx->carve_hit_count == ctx->carve_hit_cap) {
			size_t cap = ctx->carve_hit_cap ? ctx->carve_hit_cap * 2 : 256;
			void *p = realloc(ctx->carve_hits, cap * sizeof(*ctx->carve_hits));
			if (!p)
				return;
			ctx->carve_hits = p;
			ctx->carve_hit_cap = cap;
		}
		ctx->carve_hits[ctx->carve_hit_count++] =
			(struct carve_hit){ blk, avail, sig };
	}
}


#define SWEEP_MAX_SKIP (1ULL << 20)

/* Read every range of ctx->scan_space sequentially in large batches. */
int
recover_sweep_space(recovery_context_t *ctx)
{
	struct xfs_mount *mp = ctx->mp;
	uint64_t bsize = mp->m_sb.sb_blocksize, done = 0, total = 0;
	uint64_t batch_blocks = SWEEP_BATCH / bsize;
	char *buf;

	if (!batch_blocks)
		batch_blocks = 1;
	buf = malloc(batch_blocks * bsize);
	if (!buf)
		return -1;
	posix_fadvise(ctx->device_fd, 0, 0, POSIX_FADV_SEQUENTIAL);
	for (size_t i = 0; i < ctx->scan_space.n; i++)
		total += ctx->scan_space.r[i].len;

	for (size_t i = 0; i < ctx->scan_space.n; i++) {
		struct sweep_state st = { 0 };
		uint64_t bad_run = 0;
		uint64_t start = ctx->scan_space.r[i].start;
		uint64_t end = start + ctx->scan_space.r[i].len;
		for (uint64_t blk = start; blk < end; ) {
			uint64_t want = min(batch_blocks, end - blk);
			ssize_t got;
			do {
				got = pread(ctx->device_fd, buf, want * bsize,
					    (off_t)(blk * bsize));
			} while (got < 0 && errno == EINTR);
			uint64_t got_blocks = got > 0 ? (uint64_t)got / bsize : 0;
			for (uint64_t b = 0; b < got_blocks; b++)
				sweep_block(ctx, &st, buf + b * bsize, blk + b,
					    end - blk - b);
			if (got_blocks)
				bad_run = 0;
			if (got < 0)
				recover_read_errors++;
			if (got_blocks < want) {
				/* unreadable tail: end the segment and skip it.  A dying
				 * disk can take seconds per failed read, so skip further
				 * each time in a row (the blocks of files are copied
				 * and retried one by one later, whatever is skipped here). */
				seg_flush(ctx, &st);
				bad_run = bad_run ? min(bad_run * 2, SWEEP_MAX_SKIP / bsize + 1) : 1;
				got_blocks = min(got_blocks + bad_run, end - blk);
			}
			blk += got_blocks;
			done += got_blocks;
			recover_progress(ctx, "  sweep %.1f / %.1f GiB",
				(double)done * bsize / (1 << 30),
				(double)total * bsize / (1 << 30));
		}
		seg_flush(ctx, &st);
	}
	free(buf);
	return 0;
}

/* Free space that reads back entirely as zeros was most likely discarded
 * (TRIM: SSD, thin volume, mkfs/fstrim/discard mount): nothing there can be
 * recovered, and the user should know why the result is empty. */
static void
report_discarded(recovery_context_t *ctx)
{
	uint64_t free_blocks = 0, data_blocks = 0;
	for (size_t i = 0; i < ctx->scan_space.n; i++)
		free_blocks += ctx->scan_space.r[i].len;
	for (size_t i = 0; i < ctx->segments.n; i++)
		data_blocks += ctx->segments.r[i].len;
	if (free_blocks < 1024 || data_blocks * 1000 > free_blocks)
		return;
	fprintf(stderr, "NOTE: %.1f%% of the free space reads as zeros (%llu of %llu blocks hold data).\n"
		"  Either it was never written, or it was discarded (TRIM by mkfs, fstrim or a\n"
		"  discard mount on an SSD/thin volume); file contents in such space are gone.\n",
		100.0 - 100.0 * data_blocks / free_blocks, (unsigned long long)data_blocks,
		(unsigned long long)free_blocks);
}

static int
pass3_free_space(recovery_context_t *ctx)
{
	struct xfs_mount *mp = ctx->mp;
	xfs_agnumber_t agno, agcount = mp->m_sb.sb_agcount;
	uint64_t free_blocks = 0;

	for (agno = 0; agno < agcount; agno++) {
		xfs_agblock_t root = ctx->ag_info[agno].bno_root;
		int nlevels = ctx->ag_info[agno].bno_levels;
		size_t before = ctx->scan_space.n;

		if (nlevels > 0 && !collect_bno_tree(ctx, agno, root, nlevels - 1))
			continue;
		/* The free-space map of this AG cannot be trusted: sweep the
		 * whole AG so carving and the physical backstops still see it. */
		ctx->scan_space.n = before;
		uint64_t ag_start = (uint64_t)agno * mp->m_sb.sb_agblocks;
		uint64_t ag_len = min((uint64_t)mp->m_sb.sb_agblocks,
				      mp->m_sb.sb_dblocks - ag_start);
		fprintf(stderr, "Pass 3: AG %u free-space btree unreadable; sweeping whole AG\n",
			agno);
		range_list_add(&ctx->scan_space, ag_start, ag_len);
	}
	/* mkfs on part of the device: an earlier, larger filesystem left its
	 * inodes and data in the rest. */
	off_t devend = lseek(ctx->device_fd, 0, SEEK_END);
	uint64_t devblocks = devend > 0 ? (uint64_t)devend / mp->m_sb.sb_blocksize : 0;
	if (devblocks > mp->m_sb.sb_dblocks) {
		fprintf(stderr, "Pass 3: the device continues %llu blocks past the filesystem; "
			"sweeping them too\n", (unsigned long long)(devblocks - mp->m_sb.sb_dblocks));
		range_list_add(&ctx->scan_space, mp->m_sb.sb_dblocks, devblocks - mp->m_sb.sb_dblocks);
	}
	range_list_normalize(&ctx->scan_space);
	for (size_t i = 0; i < ctx->scan_space.n; i++)
		free_blocks += ctx->scan_space.r[i].len;
	if (ctx->flags & RECOV_FLAG_VERBOSE)
		printf("Pass 3: %zu free ranges, %llu blocks\n", ctx->scan_space.n,
			(unsigned long long)free_blocks);
	int ret = recover_sweep_space(ctx);
	report_discarded(ctx);
	return ret;
}
