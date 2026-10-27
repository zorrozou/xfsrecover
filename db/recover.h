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
	case DEL_NONE:      return "none";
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

/* ─── Recovery context (the "master struct") ─── */
typedef struct {
	struct xfs_mount *mp;
	char            *device_path;
	const char      *rtdevice_path;
	int             device_fd;
	int             rtdev_fd;     /* D4: realtime device (-T), -1 if none */
	char            *output_dir;
	int             flags;
#define RECOV_FLAG_HAS_RMAPBT    (1 << 0)
#define RECOV_FLAG_HAS_JOURNAL   (1 << 1)
#define RECOV_FLAG_VERBOSE       (1 << 2)
#define RECOV_FLAG_NO_CARVE      (1 << 3)
#define RECOV_FLAG_SCAN_FREED    (1 << 4)  /* M1: also scan freed inode slots */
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
	} *dir_entries;
	int             dir_entry_count;
	int             dir_entry_cap;

	/* M6 — claimed (startblock, len) interval set, used to dedup
	 * across C1/C2/C6 so the same physical region isn't recovered
	 * multiple times.  owner is the claiming inode (0 = unknown, for
	 * C2/C6) so that B4 can release a superseded C1 inode's claims. */
	struct claimed_extent {
		xfs_fsblock_t start;
		xfs_filblks_t len;
		xfs_ino_t      owner;
	} *claimed;
	int             claimed_count;
	int             claimed_cap;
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

	/* D7 — finer-grained resume: next AG to process within Pass 3 (the
	 * slow per-AG free-space scan).  Persisted in .checkpoint so a crash
	 * mid-Pass-3 resumes at the last completed AG instead of AG 0. */
	uint32_t cp_pass3_ag;

	/* D5 — set of inode owners that have data-fork rmap records, for the
	 * post-recovery consistency cross-check (orphaned extents: rmap maps
	 * an inode's data but the inode itself was not recovered). */
	xfs_ino_t *rmap_owners;
	int      rmap_owner_count;
	int      rmap_owner_cap;
} recovery_context_t;

/* ─── API ─── */

/* recover_scan.c — main entry point */
int run_recovery(recovery_context_t *ctx);

/* recover_inode.c — C1 inode classification + extent walk */
int recover_inode_process(recovery_context_t *ctx,
			  struct xfs_dinode *dip,
			  xfs_ino_t ino,
			  xfs_agnumber_t agno,
			  uint32_t ag_offset,
			  uint32_t inode_index);
int recover_inode_walk_extents(recovery_context_t *ctx,
			       recovered_inode_t *ri,
			       struct xfs_dinode *dip);
/* G2 physscan BTREE support (exposed from recover_inode.c). */
int walk_extents_btree(recovery_context_t *ctx, recovered_inode_t *ri,
		      struct xfs_dinode *dip);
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

/* recover_rmap.c — C5 RMAP btree walk (Pass 4) */
int recover_rmap_walk(recovery_context_t *ctx);

/* recover_refcount.c — D2 refcountbt + E3 OWN_COW (M7) */
int recover_refcount_walk(recovery_context_t *ctx);

/* recover_repair.c — M9/G1 RMAP→BMBT extent reconstruction (B5: dedup'd). */
int recover_repair_rmap_to_bmbt(recovery_context_t *ctx);

/* recover_physscan.c — G2 full-device dinode magic scan (Pass 7) */
int recover_phys_scan(recovery_context_t *ctx);

/* recover_segscan.c — G4 continuous non-zero segment aggregation (Pass 8) */
int recover_seg_scan(recovery_context_t *ctx);

/* recover_carve.c — C6 file signature carving */
int recover_carve_check(recovery_context_t *ctx, void *buf,
		xfs_agnumber_t agno, xfs_agblock_t agbno);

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
int recover_output_finish(recovery_context_t *ctx);
int manifest_add_file(recovery_context_t *ctx, int type,
		xfs_ino_t ino, const char *name, const char *path, uint64_t size);
const char *dir_lookup_name(recovery_context_t *ctx, xfs_ino_t ino);

/* M6 — claim a LINEAR data-device block region; returns 1 if newly claimed,
 * 0 if any overlap with previously claimed regions (caller should skip).
 * owner is the claiming inode (0 = unknown, e.g. C2/C6). */
int recover_claim_extent(recovery_context_t *ctx,
		xfs_fsblock_t start, xfs_filblks_t len, xfs_ino_t owner);

/* B4 — release all claims owned by ino (used when a journal replay
 * supersedes a C1 inode whose old extent map should no longer block
 * C2/C6 from recovering those regions). */
void recover_unclaim_ino(recovery_context_t *ctx, xfs_ino_t ino);

/* M8 — progress + checkpoint (recover_correlate.c). */
void recover_progress(recovery_context_t *ctx, const char *fmt, ...);
void recover_pass_done(recovery_context_t *ctx, int pass_idx);
/* D7: persist intra-pass progress (Pass 3 next-AG) without marking the
 * pass complete, so a crash resumes mid-pass. */
void recover_checkpoint_progress(recovery_context_t *ctx, int pass_idx,
				  uint32_t ag);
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
/* Re-emit a recovered inode that was previously output by Pass 2 but
 * is now superseded by a journal replay (LSN newer).  Removes the old
 * manifest entry for this ino (type C1) and re-runs the C1 output path. */
int  recover_replace_inode(recovery_context_t *ctx, recovered_inode_t *ri);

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
FILE *recover_fopen_output(const char *path);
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

/* B5: returns 1 once the recovered-output quota (ctx->max_output_bytes)
 * has been reached; 0 when unlimited or not yet reached.  Channels poll
 * this before writing recovered data so a runaway recovery stops early. */
int recover_quota_exceeded(recovery_context_t *ctx);

/* D5: record an inode owner seen in the rmap btree (data-fork extents). */
void rmap_owner_record(recovery_context_t *ctx, xfs_ino_t ino);

/* B6: verify the CRC of a V5 metadata block (or returns 1 for v2 / unknown
 * magics that carry no CRC).  magic = 4-byte field at offset 0; magic8 =
 * 2-byte field at offset 8 (where attr3-leaf magic lives).  Returns 1 if
 * the CRC is valid (or N/A), 0 if a CRC-bearing block fails verification. */
int recover_crc_ok(void *buf, int bsize, uint32_t magic, uint16_t magic8);

int recover_short_btree_valid(recovery_context_t *, struct xfs_btree_block *, xfs_agnumber_t);

#endif /* __RECOVER_H__ */
