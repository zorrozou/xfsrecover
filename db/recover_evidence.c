/*
 * Deleted-file reconstruction from scattered metadata evidence (C8).
 *
 * On current kernels a deleted inode is cleared (mode, size, extent count
 * and data fork zeroed), so C1 has nothing to read.  The mapping of the
 * deleted file nevertheless survives in other places:
 *
 *   - stale reverse-mapping records: rmapbt blocks freed when the tree
 *     shrank, and slots past bb_numrecs in live rmapbt leaves, still hold
 *     (owner inode, file offset, physical extent) tuples;
 *   - orphan BMBT leaves of deleted BTREE-format files (bb_owner on V5);
 *   - the data fork of freed inodes on kernels that do not clear it;
 *   - committed journal inode cores, which keep the last file size.
 *
 * Evidence is grouped per inode.  After the authoritative channels ran,
 * each inode that is neither live nor already recovered is rebuilt from
 * the extents whose blocks are still free (blocks reallocated since the
 * delete belong to someone else and are left as holes, marking the result
 * partial).  The exact size comes from the journal when it agrees with the
 * mapping, otherwise from trimming the zero padding that the page cache
 * writes past EOF in the last block (reported as size_estimated).
 */
#include "libxfs.h"
#include "recover.h"
#include "recover_util.h"
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define EV_MAX_EXTENTS_PER_INO 1000000

static struct ev_owner *
ev_owner_get(recovery_context_t *ctx, xfs_ino_t ino, int create)
{
	struct evidence_store *ev = &ctx->evidence;
	uint64_t idx;

	if (ino_lsn_map_lookup(&ev->index, ino, &idx))
		return &ev->owners[idx - 1];
	if (!create)
		return NULL;
	if (ev->n == ev->cap) {
		size_t cap = ev->cap ? ev->cap * 2 : 1024;
		void *p = realloc(ev->owners, cap * sizeof(*ev->owners));
		if (!p)
			return NULL;
		ev->owners = p;
		ev->cap = cap;
	}
	struct ev_owner *o = &ev->owners[ev->n++];
	memset(o, 0, sizeof(*o));
	o->ino = ino;
	ino_lsn_map_insert(&ev->index, ino, ev->n);
	return o;
}

/* Is ino a plausible inode number of this filesystem? */
static int
ev_ino_valid(struct xfs_mount *mp, xfs_ino_t ino)
{
	if (!ino || XFS_RMAP_NON_INODE_OWNER(ino))
		return 0;
	xfs_agnumber_t agno = XFS_INO_TO_AGNO(mp, ino);
	xfs_agino_t agino = XFS_INO_TO_AGINO(mp, ino);
	return agno < mp->m_sb.sb_agcount &&
	       (ino >> (mp->m_sb.sb_inopblog + mp->m_sb.sb_agblklog)) == agno &&
	       XFS_AGINO_TO_AGBNO(mp, agino) < mp->m_sb.sb_agblocks &&
	       XFS_AGINO_TO_AGBNO(mp, agino) != 0;
}

void
recover_evidence_add(recovery_context_t *ctx, xfs_ino_t ino, uint64_t fileoff,
		     uint64_t linear, uint64_t len, int unwritten, int src)
{
	if (!len || len > UINT32_MAX || !ev_ino_valid(ctx->mp, ino) ||
	    fileoff > XFS_RMAP_OFF_MASK ||
	    linear >= ctx->mp->m_sb.sb_dblocks ||
	    len > ctx->mp->m_sb.sb_dblocks - linear)
		return;
	struct ev_owner *o = ev_owner_get(ctx, ino, 1);
	if (!o || o->n >= EV_MAX_EXTENTS_PER_INO)
		return;
	if (o->n == o->cap) {
		int cap = o->cap ? o->cap * 2 : 4;
		void *p = realloc(o->ext, cap * sizeof(*o->ext));
		if (!p)
			return;
		o->ext = p;
		o->cap = cap;
	}
	o->ext[o->n++] = (struct ev_ext){ fileoff, linear, (uint32_t)len,
					  (uint8_t)!!unwritten, (uint8_t)src };
	o->sources |= src;
	ctx->evidence.records++;
}

/* Remember the newest committed size of a regular file incarnation. */
void
recover_evidence_size(recovery_context_t *ctx, xfs_ino_t ino, uint32_t gen,
		      uint64_t size, uint64_t lsn)
{
	if (!size || !ev_ino_valid(ctx->mp, ino))
		return;
	struct ev_owner *o = ev_owner_get(ctx, ino, 1);
	if (!o || (o->size_lsn && lsn < o->size_lsn))
		return;
	o->size = size;
	o->size_gen = gen;
	o->size_lsn = lsn ? lsn : 1;
}

/* Parse rmap records [from, to) of an rmapbt leaf belonging to agno.
 * Slots past bb_numrecs (or any slot of a freed block) are stale: every
 * record is validated on its own before it is believed. */
void
recover_rmap_records(recovery_context_t *ctx, struct xfs_btree_block *block,
		     xfs_agnumber_t agno, int from, int to, int src)
{
	struct xfs_mount *mp = ctx->mp;
	int maxrecs = xfs_rmapbt_maxrecs(mp->m_sb.sb_blocksize, 1);

	if (agno >= mp->m_sb.sb_agcount)
		return;
	if (to > maxrecs)
		to = maxrecs;
	for (int i = from < 0 ? 0 : from; i < to; i++) {
		struct xfs_rmap_rec *rec = XFS_RMAP_REC_ADDR(block, i + 1);
		uint32_t start = be32_to_cpu(rec->rm_startblock);
		uint32_t len = be32_to_cpu(rec->rm_blockcount);
		uint64_t owner = be64_to_cpu(rec->rm_owner);
		uint64_t off = be64_to_cpu(rec->rm_offset);

		if (!len || start >= mp->m_sb.sb_agblocks ||
		    len > mp->m_sb.sb_agblocks - start ||
		    (off & ~(XFS_RMAP_OFF_FLAGS | XFS_RMAP_OFF_MASK)) ||
		    XFS_RMAP_NON_INODE_OWNER(owner) ||
		    (off & (XFS_RMAP_OFF_ATTR_FORK | XFS_RMAP_OFF_BMBT_BLOCK)))
			continue;
		recover_evidence_add(ctx, owner, XFS_RMAP_OFF(off),
			(uint64_t)agno * mp->m_sb.sb_agblocks + start, len,
			!!(off & XFS_RMAP_OFF_UNWRITTEN), src);
	}
}

/* A freed rmapbt block found in free space / AGFL (V5 only). */
void
recover_rmap_stale_block(recovery_context_t *ctx, void *buf)
{
	struct xfs_btree_block *block = buf;
	struct xfs_mount *mp = ctx->mp;

	if (be32_to_cpu(block->bb_magic) != XFS_RMAP_CRC_MAGIC ||
	    be16_to_cpu(block->bb_level) != 0 ||
	    memcmp(&block->bb_u.s.bb_uuid, &mp->m_sb.sb_meta_uuid, sizeof(uuid_t)))
		return;
	recover_rmap_records(ctx, block, be32_to_cpu(block->bb_u.s.bb_owner), 0,
		xfs_rmapbt_maxrecs(mp->m_sb.sb_blocksize, 1), EV_RMAP_STALE);
	ctx->stats.chan[CHAN_C5]++;
}

/* Freed inode whose data fork was not cleared (older kernels). */
void
recover_inode_residue(recovery_context_t *ctx, struct xfs_dinode *dip,
		      xfs_ino_t ino)
{
	struct xfs_mount *mp = ctx->mp;

	if (dip->di_format != XFS_DINODE_FMT_EXTENTS ||
	    !recover_dinode_fork_valid(mp, dip))
		return;
	int maxrecs = XFS_DFORK_DSIZE(dip, mp) / sizeof(xfs_bmbt_rec_t);
	xfs_bmbt_rec_t *rec = (xfs_bmbt_rec_t *)XFS_DFORK_DPTR(dip);
	uint64_t prev_end = 0;
	for (int i = 0; i < maxrecs; i++) {
		xfs_bmbt_irec_t irec;
		uint64_t linear;
		if (!rec[i].l0 && !rec[i].l1)
			break;
		libxfs_bmbt_disk_get_all(&rec[i], &irec);
		/* residue must still look like a sorted, valid extent list */
		if (irec.br_startoff < prev_end ||
		    !recover_extent_device_block(mp, irec.br_startblock,
				irec.br_blockcount, 0, &linear))
			break;
		prev_end = irec.br_startoff + irec.br_blockcount;
		recover_evidence_add(ctx, ino, irec.br_startoff, linear,
			irec.br_blockcount, irec.br_state == XFS_EXT_UNWRITTEN,
			EV_INODE_RESIDUE);
	}
}

static int
ev_ext_cmp(const void *a, const void *b)
{
	const struct ev_ext *x = a, *y = b;
	if (x->fileoff != y->fileoff)
		return x->fileoff < y->fileoff ? -1 : 1;
	if (x->linear != y->linear)
		return x->linear < y->linear ? -1 : 1;
	return (int)y->len - (int)x->len;
}

/* The inode number is live: what its evidence adds is older content, of this
 * file (truncated, replaced) or of an earlier file with the same inode number.
 * Keep the records whose blocks are free.  Without the start of the file it is
 * not such content: every written file has a record of the preallocation that
 * was trimmed at close, whose free tail must not become a file.  Returns the
 * number of records left. */
static int
ev_keep_prior(recovery_context_t *ctx, struct ev_owner *o, int *dropped)
{
	int n = 0, start = 0;

	for (int i = 0; i < o->n; i++) {
		if (!recover_free_run(ctx, o->ext[i].linear, 1)) {
			*dropped = 1;
			continue;
		}
		start |= !o->ext[i].fileoff;
		o->ext[n++] = o->ext[i];
	}
	o->n = n;
	return start ? n : 0;
}

/* Rebuild one deleted inode from its evidence.  Returns 1 if emitted. */
static int
ev_emit_owner(recovery_context_t *ctx, struct ev_owner *o, int prior)
{
	struct xfs_mount *mp = ctx->mp;
	uint64_t bsize = mp->m_sb.sb_blocksize;
	int dropped = 0;

	if (prior && !ev_keep_prior(ctx, o, &dropped))
		return 0;

	qsort(o->ext, o->n, sizeof(*o->ext), ev_ext_cmp);
	recovered_inode_t *ri = calloc(1, sizeof(*ri));
	if (!ri)
		return 0;
	ri->extents = calloc(o->n * 2 + 1, sizeof(*ri->extents));
	if (!ri->extents) {
		free(ri);
		return 0;
	}
	uint64_t covered = 0;   /* file blocks already mapped */
	for (int i = 0; i < o->n; i++) {
		struct ev_ext *e = &o->ext[i];
		uint64_t off = e->fileoff, blk = e->linear, len = e->len;
		/* A later incarnation or a duplicate copy maps the same file
		 * range again: keep the first, record the conflict. */
		if (off + len <= covered) {
			if (i && (e->fileoff != o->ext[i - 1].fileoff ||
				  e->linear != o->ext[i - 1].linear))
				dropped = 1;
			continue;
		}
		if (off < covered) {
			blk += covered - off;
			len -= covered - off;
			off = covered;
			dropped = 1;
		}
		/* Keep only the pieces that are still free space. */
		while (len) {
			uint64_t run = recover_free_run(ctx, blk, len);
			if (run) {
				if (ri->n_extents >= o->n * 2)
					break;
				ri->extents[ri->n_extents++] = (recovered_extent_t){
					off, XFS_AGB_TO_FSB(mp, blk / mp->m_sb.sb_agblocks,
							    blk % mp->m_sb.sb_agblocks),
					run, e->unwritten ? XFS_EXT_UNWRITTEN : XFS_EXT_NORM };
			} else {
				run = 1;
				dropped = 1;
			}
			off += run; blk += run; len -= run;
		}
		covered = e->fileoff + e->len;
	}
	int emitted = 0;
	if (ri->n_extents && recover_mapping_is_metadata(ctx, ri)) {
		/* a deleted directory / symlink: its blocks were already
		 * parsed for names and targets by the sweep */
		ri->n_extents = 0;
	}
	if (ri->n_extents) {
		ri->ino = o->ino;
		ri->di_mode = S_IFREG | 0600;
		ri->fmt = XFS_DINODE_FMT_EXTENTS;
		ri->nextents = ri->n_extents;
		ri->del_tier = DEL_HIGH;
		ri->from_evidence = o->sources;
		ri->mapping_incomplete = dropped;
		ri->prior_version = prior;
		/* The journal size is authoritative when it fits the mapping:
		 * the last mapped block must contain EOF. */
		if (o->size && o->size <= covered * bsize &&
		    o->size > (covered - 1) * bsize) {
			ri->di_size = o->size;
			ri->generation = o->size_gen;
		} else {
			ri->di_size = recover_estimate_eof(ctx, ri);
			ri->size_estimated = 1;
			ri->size_max = recover_mapped_end(ctx, ri);
		}
		if (ri->di_size) {
			recover_output_inode(ctx, ri);
			emitted = 1;
		}
	}
	free(ri->extents);
	free(ri);
	return emitted;
}

int
recover_evidence_emit(recovery_context_t *ctx)
{
	struct evidence_store *ev = &ctx->evidence;
	int emitted = 0;

	for (size_t i = 0; i < ev->n; i++) {
		struct ev_owner *o = &ev->owners[i];
		int live = recover_is_live(ctx, o->ino, NULL);
		if (!o->n || (live && (ctx->flags & RECOV_FLAG_SALVAGE_ALL)) ||
		    recover_ino_already_output(ctx, o->ino))
			continue;
		emitted += ev_emit_owner(ctx, o, live);
		recover_progress(ctx, "  C8 %zu / %zu inodes with evidence (%d rebuilt)",
			i + 1, ev->n, emitted);
	}
	if (ctx->flags & RECOV_FLAG_VERBOSE)
		printf("C8: %zu inodes with evidence (%llu records), %d rebuilt\n",
			ev->n, (unsigned long long)ev->records, emitted);
	return emitted;
}

void
recover_evidence_free(recovery_context_t *ctx)
{
	struct evidence_store *ev = &ctx->evidence;
	for (size_t i = 0; i < ev->n; i++)
		free(ev->owners[i].ext);
	free(ev->owners);
	ino_lsn_map_free(&ev->index);
	memset(ev, 0, sizeof(*ev));
}
