/*
 * XFS Data Recovery Engine — shared types and constants
 *
 * Single-pass I/O architecture with 7 processing channels (C1-C7).
 * See the plan for details on the 5-pass scan design.
 */
#ifndef __RECOVER_H__
#define __RECOVER_H__

#include "libxfs.h"
#include "libxlog.h"

/* ─── Deletion confidence tiers (C1 inode classification) ─── */
enum {
	DEL_NONE      = 0,  /* not deleted: di_nlink > 0, di_mode valid */
	DEL_LOW       = 1,  /* atime zero on noatime fs — weak signal */
	DEL_MEDIUM    = 2,  /* di_mode == 0 but di_nextents > 0 — has data */
	DEL_HIGH      = 3,  /* di_nlink == 0 && di_mode != 0 — unlinked */
	DEL_UNLINKED  = 4,  /* on unlinked list — almost certainly deleted */
};

static inline const char *del_tier_name(int tier) {
	switch (tier) {
	case DEL_NONE:      return "live";
	case DEL_LOW:       return "low";
	case DEL_MEDIUM:    return "medium";
	case DEL_HIGH:      return "high";
	case DEL_UNLINKED:  return "unlinked";
	default:            return "unknown";
	}
}

/* ─── Recovery channels ─── */
enum recover_channel {
	CHAN_C1 = 0,  /* inode-based recovery */
	CHAN_C2 = 1,  /* orphan BMBT block */
	CHAN_C3 = 2,  /* orphan directory block */
	CHAN_C4 = 3,  /* journal recovery */
	CHAN_C5 = 4,  /* RMAP reverse-mapping */
	CHAN_C6 = 5,  /* file signature carving */
	CHAN_C7 = 6,  /* symlink + xattr */
	CHAN_C8 = 7,  /* deleted-file reconstruction from scattered evidence */
	CHAN_MAX,
};

/* ─── Recovered extent ─── */
typedef struct {
	xfs_fileoff_t   startoff;    /* logical offset in file (blocks) */
	xfs_fsblock_t   startblock;  /* encoded XFS fsblock; linear fs block on RT */
	xfs_filblks_t   blockcount;  /* length in blocks */
	int             flag;        /* extent flag (unwritten etc.) */
} recovered_extent_t;

/* ─── Recovered inode (C1 output) ─── */
typedef struct {
	xfs_ino_t       ino;
	xfs_agnumber_t  agno;
	uint32_t        ag_offset;   /* inode offset within AG (blocks) */
	uint32_t        inode_index; /* index within chunk (0..63) */
	uint16_t        di_mode;     /* original mode (may be zero) */
	uint64_t        di_size;     /* original size */
	int             del_tier;    /* deletion confidence */
	int             fmt;         /* XFS_DINODE_FMT_EXTENTS/BTREE/LOCAL */
	int             nextents;    /* number of extents */
	int             is_rt;       /* D4: realtime inode (XFS_DIFLAG_REALTIME) */
	recovered_extent_t *extents; /* dynamically allocated */
	int             n_extents;
	int             mapping_incomplete;
	char            *local_data; /* for LOCAL format, raw inline data */
	size_t          local_len;
	uint64_t        di_lsn;      /* M11: on-disk inode flush LSN (for replay cross-check) */
	int             from_rmap;
	uint32_t        generation;
	int             from_journal; /* M11: 1 if extents/data came from journal replay */
	int             from_evidence; /* C8: EV_* source bits of a reconstruction */
	int             size_estimated; /* di_size derived from data, not metadata */
	uint64_t        size_max;     /* estimated: end of the last mapped block */
	int             prior_version; /* older content of a live inode (truncated, rewritten) */

	/* For correlation (filled in later passes) */
	char            *name;       /* filename from directory (C3) */
	xfs_ino_t       parent_ino; /* parent directory inode */
} recovered_inode_t;

/* Generic recovered file entry (all channels) */
enum recover_file_type {
	RECOV_TYPE_C1 = 0,
	RECOV_TYPE_C2 = 1,
	RECOV_TYPE_C6 = 2,
	RECOV_TYPE_C7 = 3,
	RECOV_TYPE_C4 = 4,
	RECOV_TYPE_C5 = 5,
	RECOV_TYPE_C8 = 6,
};

typedef struct recovered_file {
	int             type;
	xfs_ino_t       ino;
	char            *name;
	char            *path;
	char            *tree_path;
	uint64_t        size;
	int             partial;
	uint64_t        copied_bytes, expected_size;
	uint64_t        lsn;
	uint32_t        generation;
	int             size_estimated;
	int             sources;      /* C8: EV_* bits */
	int             prev_fs;      /* 1..n: file of an earlier filesystem */
	uint64_t        size_max;     /* size_estimated: largest possible size */
	int             prior_version;
	struct recovered_file *next;
} recovered_file_t;

/* ─── Statistics ─── */
typedef struct {
	uint64_t        ag_scanned;
	uint64_t        inodes_total;
	uint64_t        inodes_deleted;
	uint64_t        inodes_high_conf;  /* DEL_HIGH + DEL_UNLINKED */
	uint64_t        inodes_recovered;
	uint64_t        extents_recovered;
	uint64_t        blocks_recovered;
	uint64_t        bytes_recovered;
	uint64_t        crc_mismatches;  /* B6: V5 blocks failing CRC verify */
	/* per-channel counters */
	uint64_t        chan[CHAN_MAX];
} recovery_stats_t;

/* C2: ino→lsn open-addressing hash map (replaces the O(n) disk_lsn scan).
 * Defined here so recovery_context_t can embed it.  ino == 0 is the empty
 * sentinel. */
struct ino_lsn_entry { uint64_t ino; uint64_t lsn; };
struct ino_lsn_map {
	struct ino_lsn_entry *buckets;
	size_t cap;    /* power of 2 */
	size_t count;
};

/* Sparse bitmap over linear data-device blocks.  Chunks of
 * CLAIM_CHUNK_BLOCKS bits are allocated on first use, so memory follows
 * the claimed footprint rather than the device size. */
#define CLAIM_CHUNK_SHIFT  20
#define CLAIM_CHUNK_BLOCKS (1ULL << CLAIM_CHUNK_SHIFT)
struct block_bitmap {
	uint64_t  nblocks;
	uint64_t **chunks;
	size_t    nchunks;
};

/* A linear data-device block range [start, start + len). */
struct block_range { uint64_t start, len; };
struct range_list {
	struct block_range *r;
	size_t n, cap;
};

/* Carving hit recorded during the free-space sweep and emitted after all
 * metadata channels have claimed their blocks.  avail = blocks remaining
 * in the free region that contains start (carving never crosses it). */
struct carve_hit { uint64_t start, avail; int sig; };

/* C8 evidence: one physical extent believed to belong to a deleted inode. */
#define EV_RMAP_STALE    0x1   /* freed rmapbt block */
#define EV_RMAP_SLACK    0x2   /* slot past bb_numrecs of a live rmapbt leaf */
#define EV_BMBT          0x4   /* orphan BMBT leaf (V5 bb_owner) */
#define EV_INODE_RESIDUE 0x8   /* data fork of a freed, uncleared inode */
struct ev_ext {
	uint64_t fileoff, linear;
	uint32_t len;
	uint8_t  unwritten, src;
};
struct ev_owner {
	xfs_ino_t ino;
	int       n, cap, sources;
	struct ev_ext *ext;
	uint64_t  size, size_lsn;   /* newest committed size from the journal */
	uint32_t  size_gen;
};
struct evidence_store {
	struct ev_owner *owners;
	size_t n, cap;
	uint64_t records;
	struct ino_lsn_map index;   /* ino -> owners[] index + 1 */
};

/* Metadata of an earlier filesystem on the same device (reformatted):
 * V5 structures whose UUID is neither the current one nor zero.  Only
 * positions are kept; blocks are re-read when the old geometry is known. */
#define PREV_MAX_FS 4
struct prev_fs {
	uuid_t   uuid;
	uint64_t votes;               /* dinodes seen with this UUID */
	uint64_t *dinodes; size_t ndinodes, cap_dinodes;   /* byte offsets */
	uint64_t *blocks;  size_t nblocks,  cap_blocks;    /* byte offsets */
	uint64_t blocklen[17];           /* btree blocks seen per log2(CRC-covered length) */
	struct xfs_sb sb; int have_sb;   /* a surviving old superblock */
	int isize, inodelog;             /* its inode size (from dinode CRCs) */
	int is_v4;                       /* V4: no UUID in its blocks, one slot for all */
	uint64_t v4_align;               /* OR of the V4 dinodes' offsets: gives the inode size */
	uint64_t v4_agblocks;            /* AG size inferred from its directory entries */
	struct ino_lsn_map dir_index;    /* names in this fs's inode space */
};

/* Dinode found by the sweep (or in a free inobt slot: home = 1); processed
 * in Pass 7 once C1/C4/C5, the live set and free space are known. */
struct dinode_hit { uint64_t byteoff; char *raw; int home; };

/* ─── Recovery context (the "master struct") ─── */
typedef struct {
	struct xfs_mount *mp;
	char            *device_path;
	const char      *rtdevice_path;
	int             device_fd;
	int             rtdev_fd;     /* D4: realtime device (-T), -1 if none */
	int             logdev_fd;    /* external log device (-L), -1 if none */
	const char      *logdevice_path;
	int             log_fd;       /* fd the journal is read from */
	char            *output_dir;
	int             flags;
#define RECOV_FLAG_HAS_RMAPBT    (1 << 0)
#define RECOV_FLAG_HAS_JOURNAL   (1 << 1)
#define RECOV_FLAG_VERBOSE       (1 << 2)
#define RECOV_FLAG_NO_CARVE      (1 << 3)
/* (1 << 4) was RECOV_FLAG_SCAN_FREED: freed inobt slots are always examined */
#define RECOV_FLAG_STRICT_VERIFY (1 << 5)  /* M1: reject inodes failing dinode_verify_fast */
#define RECOV_FLAG_NO_JOURNAL    (1 << 6)  /* M2: skip journal scan (debug/M5) */
#define RECOV_FLAG_HAS_REFLINK   (1 << 7)  /* M7: refcount btree present */
#define RECOV_FLAG_NO_CHECKPOINT (1 << 8)  /* M8: don't read/write .checkpoint */
#define RECOV_FLAG_NO_REPLAY     (1 << 9)  /* M11: skip journal-replay (use stale on-disk fields) */
#define RECOV_FLAG_NO_PHYSSCAN   (1 << 10) /* G2: skip full-device dinode magic scan */
#define RECOV_FLAG_NO_SEGSCAN    (1 << 11) /* G4: skip continuous-segment aggregation scan */
#define RECOV_FLAG_RAW_SCAN      (1 << 12) /* R1: raw/force mode — SB invalid or foreign FS;
					    * skip structured Pass 1-6, run only G2+G4
					    * over the whole device with fabricated geometry. */
#define RECOV_FLAG_SALVAGE_ALL   (1 << 14) /* -A: also export live files (damaged,
					    * unmountable filesystem) */
#define RECOV_FLAG_RAW_TRUSTED_SB (1 << 13) /* raw scan, but the geometry and UUID
					     * come from a surviving backup SB */

	/* collected during Pass 1 */
	struct {
		xfs_agblock_t   bno_root;   /* per-AG? No, single root per AG */
		xfs_agblock_t   cnt_root;
		xfs_agblock_t   rmap_root;
		xfs_agblock_t   refc_root;   /* M7: refcount btree root */
		int             bno_levels;
		int             cnt_levels;
		int             refc_levels; /* M7 */
	} *ag_info;                     /* indexed by agno */

	/* statistics */
	recovery_stats_t stats;

	/* output list (linked list of recovered_inode_t) */
	void            *inode_list;    /* internal use */
	int             inode_count;
	/* unified recovered file list (all channels) */
	recovered_file_t *file_list;
	recovered_file_t *file_tail;
	int             file_count;

	/* C3 directory entry correlation */
	struct {
		xfs_ino_t   ino;        /* child inode */
		xfs_ino_t   parent_ino; /* parent dir inode (M3+) */
		char        *name;
		int         deleted;    /* harvested from a free dir region */
		int         stale_blk;  /* from a dir block found in free space */
	} *dir_entries;
	/* set while dispatching blocks that lie in free space */
	int             in_free_space;
	int             dir_entry_count;
	int             dir_entry_cap;
	/* ino -> index+1 of its first dir_entries[] record (O(1) lookups). */
	struct ino_lsn_map dir_index;

	/* M6 — claimed linear data-device blocks, used to dedup across
	 * channels so the same physical region isn't recovered twice. */
	struct block_bitmap claims;

	/* Inodes that Pass 2 found allocated and in use: ino -> generation.
	 * Physical and metadata backstops must not re-export live files. */
	struct ino_lsn_map live_inos;
	struct ino_lsn_map live_dirs;   /* the live inodes that are directories */

	/* Space the physical channels examine: free extents from the bnobt
	 * (or whole AGs whose free-space metadata is unreadable, or the whole
	 * device in raw mode).  Sorted by start after Pass 3. */
	struct range_list scan_space;
	/* Non-zero runs seen inside scan_space (G4 candidates). */
	struct range_list segments;
	struct carve_hit *carve_hits;
	size_t          carve_hit_count, carve_hit_cap;
	struct dinode_hit *dinode_hits;
	size_t          dinode_hit_count, dinode_hit_cap;
	/* C8: per-inode evidence for deleted files (recover_evidence.c). */
	struct evidence_store evidence;
	/* Earlier filesystems found on the device (recover_prevfs.c).
	 * cur_prev is 1..n while one of them is being reconstructed. */
	struct prev_fs  prev[PREV_MAX_FS];
	uint32_t        scan_bsize;  /* block size of scan_space and claims: an earlier
				      * filesystem being rebuilt may use another one */
	int             nprev, cur_prev;
	unsigned        ag_headers_bad;  /* AGs with unreadable AGF/AGI (Pass 1) */
	/* M8 — checkpoint state.  Each completed pass is recorded so
	 * that a restart can skip ahead.  passes_done is a bitmap of
	 * pass indices (0..7).  start_time captures when the *current
	 * run* began for ETA estimates.  cp_path points into output_dir. */
	uint32_t        passes_done;
	time_t          start_time;
	time_t          last_progress;  /* last time we emitted a progress line */
	char            cp_path[4096];

	/* B5 — output quota.  max_output_bytes == 0 means unlimited.  When
	 * nonzero, channels stop writing recovered data once stats.bytes_recovered
	 * reaches this ceiling, so a runaway recovery cannot fill the disk. */
	uint64_t        max_output_bytes;

	/* M11 — disk-LSN map for journal-aware replay.
	 *
	 * Pass 2 records (ino, di_lsn) for every alive/recovered inode
	 * it processed.  Pass 5 (journal scan) consults this table when
	 * deciding whether to override the C1 output with a journal-derived
	 * snapshot: if journal_lsn > disk_lsn the journal version wins
	 * (since the on-disk inode buffer is stale relative to the journal
	 * commit).  An inode whose ino is not in the table is treated as
	 * "no on-disk version" → journal version always wins. */
	/* C2: hash map (ino→di_lsn) replacing the O(n) linear array+scan. */
	struct ino_lsn_map disk_lsn;
	struct ino_lsn_map disk_generation;

	/* F3: hash set of every ino that has been output to the manifest (any
	 * channel), replacing the O(file_count) linear scans in
	 * phys_already_recovered / inode_already_recovered.  Zero-init'd by
	 * main()'s memset; freed via ino_lsn_map_free. */
	struct ino_lsn_map recovered_inos;

	/* D5 — set of inode owners that have data-fork rmap records, for the
	 * post-recovery consistency cross-check (orphaned extents: rmap maps
	 * an inode's data but the inode itself was neither live nor recovered). */
	struct ino_lsn_map rmap_owners;
} recovery_context_t;

/* ─── API ─── */

/* recover_scan.c — main entry point */
int run_recovery(recovery_context_t *ctx);
/* Sequentially examine every range of ctx->scan_space (Pass 3 / raw). */
int recover_sweep_space(recovery_context_t *ctx);

/* recover_inode.c — C1 inode classification + extent walk */
int recover_inode_process(recovery_context_t *ctx,
			  struct xfs_dinode *dip,
			  xfs_ino_t ino,
			  xfs_agnumber_t agno,
			  uint32_t ag_offset,
			  uint32_t inode_index,
			  int slot_free);
/* G2 physscan BTREE support (exposed from recover_inode.c). */
int walk_extents_btree(recovery_context_t *ctx, recovered_inode_t *ri,
		      struct xfs_dinode *dip);
void recover_dir_inode_names(recovery_context_t *ctx, struct xfs_dinode *dip,
			     xfs_ino_t ino);
void recover_sf_dir_parse(recovery_context_t *ctx, xfs_ino_t dir_ino,
			  const void *fork, int fork_size, int historical);
int recover_inode_local(recovery_context_t *ctx,
			recovered_inode_t *ri,
			struct xfs_dinode *dip);

/* recover_bmbt.c — C2 orphan BMBT block processing */
int recover_bmbt_process(recovery_context_t *ctx,
			 struct xfs_btree_block *block,
			 xfs_agnumber_t agno,
			 xfs_agblock_t agbno);

/* recover_dir.c — C3 orphan directory block processing */
int recover_dir_process(recovery_context_t *ctx, void *buf,
			xfs_agnumber_t agno, xfs_agblock_t agbno);
int recover_dir_process_len(recovery_context_t *ctx, void *buf, int len,
			    xfs_agnumber_t agno, xfs_agblock_t agbno);
int recover_dir_add_entry(recovery_context_t *ctx, xfs_ino_t ino,
			  xfs_ino_t parent_ino, const char *name, int namelen);
/* Same, for a name recovered from an unused (deleted) directory region:
 * never displaces the index entry of a live name for the same inode. */
void recover_note_dotdot(recovery_context_t *ctx, xfs_ino_t dir, xfs_ino_t dotdot);
int recover_dir_add_deleted(recovery_context_t *ctx, xfs_ino_t ino,
			    xfs_ino_t parent_ino, const char *name, int namelen);
void recover_dir_harvest_logged(recovery_context_t *ctx, const void *buf, int bsize,
				int have_hdr);

/* recover_evidence.c — C8 deleted-file reconstruction */
void recover_evidence_add(recovery_context_t *ctx, xfs_ino_t ino, uint64_t fileoff,
			  uint64_t linear, uint64_t len, int unwritten, int src);
void recover_evidence_size(recovery_context_t *ctx, xfs_ino_t ino, uint32_t gen,
			   uint64_t size, uint64_t lsn);
void recover_rmap_records(recovery_context_t *ctx, struct xfs_btree_block *block,
			  xfs_agnumber_t agno, int from, int to, int src);
void recover_rmap_stale_block(recovery_context_t *ctx, void *buf);
void recover_inode_residue(recovery_context_t *ctx, struct xfs_dinode *dip,
			   xfs_ino_t ino);
int  recover_evidence_emit(recovery_context_t *ctx);

/* recover_prevfs.c — earlier (reformatted-over) filesystem on the device */
int  recover_uuid_foreign(recovery_context_t *ctx, const uuid_t *uuid);
int  recover_prev_uuid(recovery_context_t *ctx, const uuid_t *uuid);
int  recover_prev_dir_len(recovery_context_t *ctx, char *buf, int avail, uint64_t byteoff, char **full);
int  recover_prev_crc_len(recovery_context_t *ctx, const char *buf, int avail, uint64_t byteoff,
			  int crcoff);
int  recover_prev_v4_applies(recovery_context_t *ctx);
void recover_prev_v4_dinode(recovery_context_t *ctx, uint64_t byteoff);
void recover_prev_v4_dirblock(recovery_context_t *ctx, uint64_t byteoff);
int  recover_prev_v4_sb(recovery_context_t *ctx, const void *buf, uint64_t byteoff);
void recover_prev_v4_take_hits(recovery_context_t *ctx);
void recover_prev_dinode(recovery_context_t *ctx, const struct xfs_dinode *dip,
			 uint64_t byteoff, int isize);
int  recover_dinode_v3_size(const struct xfs_dinode *dip, int avail);
void recover_prev_block(recovery_context_t *ctx, const void *buf, uint64_t byteoff,
			const uuid_t *uuid, int blocklen);
int  recover_prev_fs_emit(recovery_context_t *ctx);
int  recover_raw_infer_geometry(recovery_context_t *ctx);
void recover_prev_free(recovery_context_t *ctx);
void recover_evidence_free(recovery_context_t *ctx);

/* recover_rmap.c — C5 RMAP btree walk (Pass 4) */
int recover_rmap_walk(recovery_context_t *ctx);

/* recover_refcount.c — D2 refcountbt + E3 OWN_COW (M7) */
int recover_refcount_walk(recovery_context_t *ctx);

/* recover_repair.c — M9/G1 RMAP→BMBT extent reconstruction (B5: dedup'd). */
int recover_repair_rmap_to_bmbt(recovery_context_t *ctx);

/* recover_physscan.c — G2: process dinodes found by the sweep + log region (Pass 7) */
int recover_phys_scan(recovery_context_t *ctx);
/* Sweep helper: remember a plausible dinode at device byte offset byteoff. */
void recover_dinode_hit(recovery_context_t *ctx, const void *dip, uint64_t byteoff);
/* Free inobt slot that still holds an uncleared dinode (stale cluster). */
void recover_dinode_home_hit(recovery_context_t *ctx, const void *dip, xfs_ino_t ino);
/* Blocks from blk that are known free (whole device in raw mode), capped
 * at len; 0 if blk itself is allocated.  Valid after Pass 3. */
uint64_t recover_free_run(recovery_context_t *ctx, uint64_t blk, uint64_t len);

/* recover_segscan.c — G4: emit non-zero free-space runs not claimed by any
 * other channel (Pass 8). */
int recover_seg_scan(recovery_context_t *ctx);

/* recover_carve.c — C6 file signature carving.  The sweep records hits via
 * recover_carve_match(); recover_carve_emit_all() writes them after every
 * metadata channel has claimed its blocks. */
int recover_carve_match(const void *buf, int bsize);
int recover_carve_emit_all(recovery_context_t *ctx);

/* recover_attr.c — C7 symlink + xattr recovery */
int recover_symlink_process(recovery_context_t *ctx, void *buf,
		xfs_agnumber_t agno, xfs_agblock_t agbno);
int recover_attr_leaf_process(recovery_context_t *ctx, void *buf,
		xfs_agnumber_t agno, xfs_agblock_t agbno);
int recover_attr_remote_process(recovery_context_t *ctx, void *buf,
		xfs_agnumber_t agno, xfs_agblock_t agbno);

/* recover_journal.c — C4 journal recovery (Pass 5) */
int recover_journal_scan(recovery_context_t *ctx);

/* recover_correlate.c — output */
int recover_output_init(recovery_context_t *ctx);
int recover_output_inode(recovery_context_t *ctx, recovered_inode_t *ri);
int recover_bmdr_walk(recovery_context_t *ctx, recovered_inode_t *ri,
		struct xfs_bmdr_block *root, int fork_size);
int recover_write_inode_data(recovery_context_t *ctx, recovered_inode_t *ri, int fd);
uint64_t recover_estimate_eof(recovery_context_t *ctx, const recovered_inode_t *ri);
uint64_t recover_mapped_end(recovery_context_t *ctx, const recovered_inode_t *ri);
void recover_prefetch_inode(recovery_context_t *ctx, const recovered_inode_t *ri);
int recover_mapping_is_metadata(recovery_context_t *ctx, const recovered_inode_t *ri);
int recover_output_finish(recovery_context_t *ctx);
int manifest_add_file(recovery_context_t *ctx, int type,
		xfs_ino_t ino, const char *name, const char *path, uint64_t size);
const char *dir_lookup_name(recovery_context_t *ctx, xfs_ino_t ino);

/* M6 — claims over LINEAR data-device blocks.
 * recover_claim_extent: returns 1 and claims the range if no block of it was
 *   claimed before, else 0 (nothing changes).  owner is informational.
 * recover_claim_force: claims the range unconditionally (authoritative
 *   inode-based output wins over earlier heuristic claims).
 * recover_block_claimed: 1 if blk is claimed. */
int recover_claim_extent(recovery_context_t *ctx,
		xfs_fsblock_t start, xfs_filblks_t len, xfs_ino_t owner);
void recover_claim_force(recovery_context_t *ctx, uint64_t start, uint64_t len);
void recover_unclaim_extent(recovery_context_t *ctx, uint64_t start, uint64_t len);
int recover_block_claimed(recovery_context_t *ctx, uint64_t blk);

/* recover_space.c — pure block-set helpers (libc only, unit-tested). */
int  bitmap_init(struct block_bitmap *bm, uint64_t nblocks);
void bitmap_free(struct block_bitmap *bm);
int  bitmap_test_any(const struct block_bitmap *bm, uint64_t start, uint64_t len);
int  bitmap_set(struct block_bitmap *bm, uint64_t start, uint64_t len);
void bitmap_clear(struct block_bitmap *bm, uint64_t start, uint64_t len);
int  range_list_add(struct range_list *rl, uint64_t start, uint64_t len);
void range_list_normalize(struct range_list *rl);  /* sort + merge overlaps */
void range_list_free(struct range_list *rl);

/* Live-inode registry filled by Pass 2. */
void recover_live_record(recovery_context_t *ctx, xfs_ino_t ino, uint32_t gen);
int  recover_is_live(recovery_context_t *ctx, xfs_ino_t ino, uint32_t *gen);
int  recover_live_revoked(recovery_context_t *ctx, xfs_ino_t ino);
void recover_keep_free_pieces(recovery_context_t *ctx, recovered_inode_t *ri);
/* The journal proves this "live" disk inode was unlinked afterwards. */
void recover_live_revoke(recovery_context_t *ctx, xfs_ino_t ino);
/* Re-read an on-disk inode and recover it as deleted (journal-unlinked). */
int  recover_inode_reread(recovery_context_t *ctx, xfs_ino_t ino);
#define SLOT_ALLOCATED        0
#define SLOT_FREE             1
#define SLOT_JOURNAL_UNLINKED 2

/* M8 — progress + checkpoint (recover_correlate.c). */
void recover_progress(recovery_context_t *ctx, const char *fmt, ...);
void recover_pass_done(recovery_context_t *ctx, int pass_idx);
int  recover_checkpoint_load(recovery_context_t *ctx);
void recover_checkpoint_clear(recovery_context_t *ctx);
/* F6: install SIGINT/SIGTERM handlers for graceful checkpoint-and-exit. */
void recover_install_signal_handlers(void);

/* M11 — journal-aware inode replay (recover_correlate.c).
 *
 * disk_lsn_record(): called by Pass 2 for each alive/recovered inode
 *   to remember the on-disk di_lsn (so Pass 5 knows whether journal is newer).
 * disk_lsn_lookup(): returns 1 + sets *out_lsn if ino was seen on disk;
 *   returns 0 if absent (meaning "no on-disk record" → journal wins).
 */
void recover_disk_lsn_record(recovery_context_t *ctx,
		xfs_ino_t ino, uint64_t di_lsn);
int  recover_disk_lsn_lookup(recovery_context_t *ctx,
		xfs_ino_t ino, uint64_t *out_lsn);
/* shared buffer helper */
struct xfs_buf *read_meta_buf(struct xfs_mount *mp, xfs_daddr_t daddr, int nbbs);

/* B1 — shell-free path helpers (recover_correlate.c).
 * mkdir_p: recursively create dirs along path via mkdir(2) only (never the
 *   shell), so recovered filenames with shell metacharacters are safe.
 *   Returns 0 on success or if the dir already exists, -1 on error.
 * path_segment_safe: non-zero if a recovered dir-entry name may be embedded
 *   in a synthesized path without escaping the tree root (rejects "", ".",
 *   "..", and any name containing '/'). */
int  mkdir_p(const char *path, mode_t mode);
int recover_open_output(const char *path, mode_t mode);
/* Count of output-side failures (open/write/rename/close) in this run, and a
 * flag set once the output filesystem reported ENOSPC/EDQUOT. */
extern unsigned long recover_output_errors;
extern unsigned long recover_read_errors;   /* device reads that failed (EIO) */
extern unsigned long rt_skipped;
extern int recover_output_full;
void recover_note_output_error(int err);
FILE *recover_fopen_output(const char *path);
int recover_fclose_output(FILE *f);
int  path_segment_safe(const char *name);
/* B8: write s to fp with JSON string escaping (caller emits the quotes). */
void json_fwrite(FILE *fp, const char *s);
/* B7: write the full buffer, retrying partial writes/EINTR.  Returns
 * bytes written (== len) or -1. */
ssize_t write_all(int fd, const void *buf, size_t len);

/* C2: ino→lsn hash-map API (struct ino_lsn_map defined above, near the
 * recovery context that embeds it).  ino == 0 is the empty sentinel. */
void ino_lsn_map_init(struct ino_lsn_map *m);
void ino_lsn_map_free(struct ino_lsn_map *m);
void ino_lsn_map_insert(struct ino_lsn_map *m, uint64_t ino, uint64_t lsn);
int  ino_lsn_map_lookup(const struct ino_lsn_map *m, uint64_t ino, uint64_t *out);
/* F3: O(1) test for whether <ino> has already been emitted to the manifest. */
int  recover_ino_already_output(recovery_context_t *ctx, xfs_ino_t ino);
int  recover_ino_gen_output(recovery_context_t *ctx, xfs_ino_t ino, uint32_t gen);
/* recovered_inos value for an incomplete (PARTIAL) inode-based output */
#define RECOVERED_PARTIAL UINT64_MAX
int  recover_ino_complete(recovery_context_t *ctx, xfs_ino_t ino);

/* B5: returns 1 once the recovered-output quota (ctx->max_output_bytes)
 * has been reached; 0 when unlimited or not yet reached.  Channels poll
 * this before writing recovered data so a runaway recovery stops early. */
int recover_quota_exceeded(recovery_context_t *ctx);

/* D5: record an inode owner seen in the rmap btree (data-fork extents). */
void rmap_owner_record(recovery_context_t *ctx, xfs_ino_t ino);
/* Release every per-run allocation held by the context. */
void recover_context_free(recovery_context_t *ctx);

/* B6: verify the CRC of a V5 metadata block (or returns 1 for v2 / unknown
 * magics that carry no CRC).  magic = 4-byte field at offset 0; magic8 =
 * 2-byte field at offset 8 (where attr3-leaf magic lives).  Returns 1 if
 * the CRC is valid (or N/A), 0 if a CRC-bearing block fails verification. */
int recover_crc_ok(void *buf, int bsize, uint32_t magic, uint16_t magic8);

int recover_short_btree_valid(recovery_context_t *, struct xfs_btree_block *, xfs_agnumber_t);

#endif /* __RECOVER_H__ */
