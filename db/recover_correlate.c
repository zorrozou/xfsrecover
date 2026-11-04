/*
 * Output module — unified manifest for all channels
 *
 * Creates RECOVER/ directory with:
 *   RECOVER/files/       — recovered data files (C1, C2, C6)
 *   RECOVER/symlinks/    — recovered symlink targets (C7)
 *   RECOVER/xattr/       — recovered xattr entries (C7)
 *   RECOVER/manifest.json — recovery manifest (all channels)
 *
 * Each channel registers recovered files via manifest_add_file().
 * C3 directory names are resolved to C1 inodes at output time.
 */
#include "libxfs.h"
#include "recover.h"
#include "recover_util.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <signal.h>

static char  *output_files_dir = NULL;
/* realtime files that could not be copied because -T was not given */
unsigned long rt_skipped;
static FILE  *manifest_fp = NULL;

/* ─── Manifest entry registration (called by all channels) ─── */

int
manifest_add_file(recovery_context_t *ctx, int type,
		   xfs_ino_t ino, const char *name,
		   const char *path, uint64_t size)
{
	recovered_file_t *rf;

	rf = calloc(1, sizeof(*rf));
	if (!rf)
		return -1;

	rf->type = type;
	rf->ino  = ino;
	rf->name = strdup(name ? name : "unknown");
	rf->path = strdup(path ? path : "unknown");
	if (!rf->name || !rf->path) {
		/* the entry would be unprintable; drop it, the data file stays */
		free(rf->name);
		free(rf->path);
		free(rf);
		return -1;
	}
	rf->size = size;
	rf->partial = path && strlen(path) >= 8 &&
		!strcmp(path + strlen(path) - 8, ".partial");
	rf->next = NULL;

	if (!ctx->file_list) ctx->file_list = rf;
	else ctx->file_tail->next = rf;
	ctx->file_tail = rf;
	ctx->file_count++;

	return 0;
}

/* F3: O(1) already-output test (replaces O(n) file_list walks). */
int
recover_ino_already_output(recovery_context_t *ctx, xfs_ino_t ino)
{
	if (!ctx || ino == 0)
		return 0;
	return ino_lsn_map_lookup(&ctx->recovered_inos, (uint64_t)ino, NULL);
}

/* Was this incarnation (or an output of unknown generation, e.g. RMAP)
 * already written completely by an inode-based channel? */
int
recover_ino_gen_output(recovery_context_t *ctx, xfs_ino_t ino, uint32_t gen)
{
	uint64_t v;
	if (!ctx || ino == 0 ||
	    !ino_lsn_map_lookup(&ctx->recovered_inos, (uint64_t)ino, &v))
		return 0;
	return v == 0 || v == (uint64_t)gen + 1;
}

int
recover_ino_complete(recovery_context_t *ctx, xfs_ino_t ino)
{
	uint64_t v;
	return ino_lsn_map_lookup(&ctx->recovered_inos, ino, &v) &&
	       v != RECOVERED_PARTIAL;
}

/* ─── C3 directory entry lookup ─── */

const char *
dir_lookup_name(recovery_context_t *ctx, xfs_ino_t ino)
{
	uint64_t idx;
	if (!ino_lsn_map_lookup(&ctx->dir_index, ino, &idx) ||
	    idx == 0 || idx > (uint64_t)ctx->dir_entry_count)
		return NULL;
	return ctx->dir_entries[idx - 1].name;
}

/* ─── M6: claim-extent dedup ─── */

/* Convert a block range of the filesystem in ctx->mp to the block size of the
 * claim bitmap, covering every block it touches. */
static void
claim_range(recovery_context_t *ctx, uint64_t *start, uint64_t *len, int inward)
{
	uint64_t bs = ctx->mp->m_sb.sb_blocksize, unit = ctx->scan_bsize;
	if (!unit || unit == bs || !*len)
		return;
	uint64_t first = *start * bs, end = (*start + *len) * bs;
	/* inward: only blocks entirely inside, so that two small blocks of an
	 * earlier filesystem sharing one of ours do not exclude each other */
	first = inward ? (first + unit - 1) / unit : first / unit;
	end = inward ? end / unit : (end + unit - 1) / unit;
	*start = first;
	*len = end > first ? end - first : 0;
}

int
recover_claim_extent(recovery_context_t *ctx,
		     xfs_fsblock_t start, xfs_filblks_t len, xfs_ino_t owner)
{
	(void)owner;
	if (len == 0) return 1;
	uint64_t ts = start, tl = len, ss = start, sl = len;
	claim_range(ctx, &ts, &tl, 1);
	claim_range(ctx, &ss, &sl, 0);
	if (tl && bitmap_test_any(&ctx->claims, ts, tl))
		return 0;
	bitmap_set(&ctx->claims, ss, sl);
	return 1;
}

void
recover_claim_force(recovery_context_t *ctx, uint64_t start, uint64_t len)
{
	claim_range(ctx, &start, &len, 0);
	bitmap_set(&ctx->claims, start, len);
}

void
recover_unclaim_extent(recovery_context_t *ctx, uint64_t start, uint64_t len)
{
	claim_range(ctx, &start, &len, 1);
	bitmap_clear(&ctx->claims, start, len);
}

int
recover_block_claimed(recovery_context_t *ctx, uint64_t blk)
{
	return bitmap_test_any(&ctx->claims, blk, 1);
}

/* B5: has the recovered-output quota been reached?  0 = unlimited. */
int
recover_quota_exceeded(recovery_context_t *ctx)
{
	if (recover_output_full)
		return 1;
	if (!ctx || ctx->max_output_bytes == 0)
		return 0;
	return ctx->stats.bytes_recovered >= ctx->max_output_bytes;
}

/* D5: record an inode owner seen in the rmap btree (data-fork extents). */
void
rmap_owner_record(recovery_context_t *ctx, xfs_ino_t ino)
{
	if (!ctx || ino == 0)
		return;
	ino_lsn_map_insert(&ctx->rmap_owners, ino, 1);
}

/* Generation is stored +1 so that a live inode with generation 0 is still
 * distinguishable from an empty value. */
void
recover_live_record(recovery_context_t *ctx, xfs_ino_t ino, uint32_t gen)
{
	ino_lsn_map_insert(&ctx->live_inos, ino, (uint64_t)gen + 1);
}

void
recover_live_revoke(recovery_context_t *ctx, xfs_ino_t ino)
{
	if (ino_lsn_map_lookup(&ctx->live_inos, ino, NULL))
		ino_lsn_map_insert(&ctx->live_inos, ino, 0);
}

/* Found live on disk, but the journal says it was unlinked afterwards. */
int
recover_live_revoked(recovery_context_t *ctx, xfs_ino_t ino)
{
	uint64_t v;
	return ino_lsn_map_lookup(&ctx->live_inos, ino, &v) && !v;
}

int
recover_is_live(recovery_context_t *ctx, xfs_ino_t ino, uint32_t *gen)
{
	uint64_t v;
	if (!ino_lsn_map_lookup(&ctx->live_inos, ino, &v) || !v)
		return 0;
	if (gen)
		*gen = (uint32_t)(v - 1);
	return 1;
}

void
recover_context_free(recovery_context_t *ctx)
{
	for (int i = 0; i < ctx->dir_entry_count; i++)
		free(ctx->dir_entries[i].name);
	free(ctx->dir_entries);
	ctx->dir_entries = NULL;
	ctx->dir_entry_count = ctx->dir_entry_cap = 0;
	for (size_t i = 0; i < ctx->dinode_hit_count; i++)
		free(ctx->dinode_hits[i].raw);
	free(ctx->dinode_hits);
	free(ctx->carve_hits);
	ctx->dinode_hits = NULL;
	ctx->carve_hits = NULL;
	ctx->dinode_hit_count = ctx->carve_hit_count = 0;
	range_list_free(&ctx->scan_space);
	range_list_free(&ctx->segments);
	bitmap_free(&ctx->claims);
	ino_lsn_map_free(&ctx->dir_index);
	ino_lsn_map_free(&ctx->live_inos);
	ino_lsn_map_free(&ctx->live_dirs);
	ino_lsn_map_free(&ctx->rmap_owners);
	ino_lsn_map_free(&ctx->disk_lsn);
	ino_lsn_map_free(&ctx->disk_generation);
	ino_lsn_map_free(&ctx->recovered_inos);
	recover_evidence_free(ctx);
	recover_prev_free(ctx);
	free(ctx->ag_info);
	ctx->ag_info = NULL;
}

/* ─── Output initialization ─── */

int
recover_output_init(recovery_context_t *ctx)
{
	char path[4096];
	int ret;
	struct stat source, dest;

	if (!ctx->output_dir) {
		ctx->output_dir = "RECOVER";
	}
	/* Check the nearest existing destination ancestor before creating it. */
	if (strlen(ctx->output_dir) >= sizeof(path) - 64) return -1;
	snprintf(path, sizeof(path), "%s", ctx->output_dir);
	while (stat(path, &dest) < 0) {
		if (errno != ENOENT) return -1;
		char *slash = strrchr(path, '/');
		if (!slash) { strcpy(path, "."); break; }
		if (slash == path) { path[1] = 0; break; }
		*slash = 0;
	}
	if (stat(path, &dest) || fstat(ctx->device_fd, &source)) return -1;
	/* run through a loop device: the disk underneath is the real source */
	const char *outer = getenv("XFSR_OUTER_DEVICE");
	struct stat outer_st;
	if (outer && !stat(outer, &outer_st) &&
	    ((S_ISBLK(outer_st.st_mode) && outer_st.st_rdev == dest.st_dev) ||
	     (S_ISREG(outer_st.st_mode) && outer_st.st_dev == dest.st_dev &&
	      outer_st.st_ino == dest.st_ino))) {
		fprintf(stderr, "output directory is on a recovery source device; refusing writes\n");
		return -1;
	}
	if ((S_ISBLK(source.st_mode) && source.st_rdev == dest.st_dev) ||
	    (ctx->rtdev_fd >= 0 && !fstat(ctx->rtdev_fd, &source) &&
	     S_ISBLK(source.st_mode) && source.st_rdev == dest.st_dev) ||
	    (ctx->logdev_fd >= 0 && !fstat(ctx->logdev_fd, &source) &&
	     S_ISBLK(source.st_mode) && source.st_rdev == dest.st_dev)) {
		fprintf(stderr, "output directory is on a recovery source device; refusing writes\n");
		return -1;
	}

	/* the sweep also covers a device longer than the filesystem */
	off_t devend = lseek(ctx->device_fd, 0, SEEK_END);
	uint64_t claim_blocks = max((uint64_t)ctx->mp->m_sb.sb_dblocks,
				    devend > 0 ? (uint64_t)devend / ctx->mp->m_sb.sb_blocksize : 0);
	if (bitmap_init(&ctx->claims, claim_blocks)) return -1;

	/* M8: stamp the run start time and pre-compute checkpoint path */
	ctx->start_time = time(NULL);
	ctx->last_progress = ctx->start_time;
	snprintf(ctx->cp_path, sizeof(ctx->cp_path),
		"%s/.checkpoint", ctx->output_dir);

	/* Create output directory structure */
	snprintf(path, sizeof(path), "%s/files", ctx->output_dir);
	ret = mkdir(ctx->output_dir, 0755);
	if (ret < 0 && errno == ENOENT) {
		/* The user's own path, so symlinks in it are fine (unlike mkdir_p,
		 * which is for recovered names). */
		char parent[4096];
		snprintf(parent, sizeof(parent), "%s", ctx->output_dir);
		for (char *p = strchr(parent + 1, '/'); p; p = strchr(p + 1, '/')) {
			*p = 0;
			mkdir(parent, 0755);
			*p = '/';
		}
		ret = mkdir(ctx->output_dir, 0755);
	}
	if (ret < 0 && errno != EEXIST) {
		perror("mkdir output_dir");
		return -1;
	}
	char *output_path = realpath(ctx->output_dir, NULL);
	const char *sources[] = { ctx->device_path, ctx->rtdevice_path, ctx->logdevice_path,
				  getenv("XFSR_OUTER_DEVICE") };
	for (size_t i = 0; i < sizeof(sources) / sizeof(sources[0]); i++) {
		char *source_path = sources[i] ? realpath(sources[i], NULL) : NULL;
		if (source_path && output_path &&
		    !strncmp(source_path, output_path, strlen(output_path)) &&
		    (!strcmp(output_path, "/") || source_path[strlen(output_path)] == '/' ||
		     source_path[strlen(output_path)] == 0)) {
			fprintf(stderr, "source image is inside output directory; refusing writes\n");
			free(source_path); free(output_path); return -1;
		}
		free(source_path);
	}
	free(output_path);
	/* Reject pre-existing symlinks for tool-owned subdirectories. */
	const char *subdirs[] = { "files", "symlinks", "xattr", "cow_blocks", "raw", "tree" };
	for (size_t i = 0; i < sizeof(subdirs) / sizeof(subdirs[0]); i++) {
		char sub[4096];
		struct stat st;
		snprintf(sub, sizeof(sub), "%s/%s", ctx->output_dir, subdirs[i]);
		if (!lstat(sub, &st) && !S_ISDIR(st.st_mode)) {
			fprintf(stderr, "output subdirectory is not a real directory: %s\n", sub);
			return -1;
		}
	}

	ret = mkdir(path, 0755);
	if (ret < 0 && errno != EEXIST) {
		perror("mkdir files dir");
		return -1;
	}

	output_files_dir = strdup(path);

	/* Create symlinks output directory */
	snprintf(path, sizeof(path), "%s/symlinks", ctx->output_dir);
	ret = mkdir(path, 0755);
	if (ret < 0 && errno != EEXIST) {
		perror("mkdir symlinks dir");
		return -1;
	}

	/* Create xattr output directory */
	snprintf(path, sizeof(path), "%s/xattr", ctx->output_dir);
	ret = mkdir(path, 0755);
	if (ret < 0 && errno != EEXIST) {
		perror("mkdir xattr dir");
		return -1;
	}

	/* Open manifest for writing */
	snprintf(path, sizeof(path), "%s/manifest.json.tmp", ctx->output_dir);
	manifest_fp = recover_fopen_output(path);
	if (!manifest_fp) {
		perror("fopen manifest");
		return -1;
	}

	fprintf(manifest_fp, "{\n");
	fprintf(manifest_fp, "  \"tool\": \"xfsrecover\",\n");
	fprintf(manifest_fp, "  \"version\": 3,\n");
	fprintf(manifest_fp, "  \"entries\": [\n");

	return 0;
}

/* ─── Write a single recovered inode (C1) ─── */

static const char *
type_name(int type)
{
	switch (type) {
	case RECOV_TYPE_C1: return "C1";
	case RECOV_TYPE_C4: return "C4";
	case RECOV_TYPE_C5: return "C5";
	case RECOV_TYPE_C2: return "C2";
	case RECOV_TYPE_C6: return "C6";
	case RECOV_TYPE_C7: return "C7";
	case RECOV_TYPE_C8: return "C8";
	default:            return "??";
	}
}

int
recover_output_inode(recovery_context_t *ctx, recovered_inode_t *ri)
{
	char outpath[4096], tmp[4120], relpath[512], display_name[256];
	uint64_t before = ctx->stats.bytes_recovered;
	int fd, result;
	struct stat st;

	if (!ri || (ri->n_extents == 0 && ri->local_len == 0 &&
	    !(S_ISREG(ri->di_mode) && ri->fmt == XFS_DINODE_FMT_EXTENTS)))
		return 0;
	if (recover_quota_exceeded(ctx)) return 0;
	if (ri->is_rt && ctx->rtdev_fd < 0) {
		if (!rt_skipped++)
			fprintf(stderr, "ino=%llu: realtime data requires -T <rtdev>; "
				"realtime files are skipped\n", (unsigned long long)ri->ino);
		return -1;
	}
	snprintf(relpath, sizeof(relpath), "files/%lu_%s.recovered",
		(unsigned long)ri->ino, del_tier_name(ri->del_tier));
	if (ri->from_rmap)
		snprintf(relpath, sizeof(relpath), "files/%lu_rmap.recovered", (unsigned long)ri->ino);
	if (ri->from_journal)
		snprintf(relpath, sizeof(relpath), "files/%lu_gen%u_lsn%llx.recovered",
			(unsigned long)ri->ino, ri->generation, (unsigned long long)ri->di_lsn);
	if (ri->from_evidence)
		snprintf(relpath, sizeof(relpath), "files/%lu_%s.recovered",
			(unsigned long)ri->ino, ri->prior_version ? "prior" : "deleted");
	/* Another incarnation of this inode number was already written: keep
	 * both (journal names already carry the generation). */
	if (!ri->from_journal && recover_ino_already_output(ctx, ri->ino)) {
		char *dot = strstr(relpath, ".recovered");
		if (dot)
			snprintf(dot, sizeof(relpath) - (dot - relpath),
				 "_gen%u.recovered", ri->generation);
	}
	if (ctx->cur_prev) {
		char base[512];
		snprintf(base, sizeof(base), "%s", relpath + strlen("files/"));
		snprintf(relpath, sizeof(relpath), "files/prev%d_%s", ctx->cur_prev, base);
	}
	snprintf(outpath, sizeof(outpath), "%s/%s", ctx->output_dir, relpath);
	snprintf(tmp, sizeof(tmp), "%s.tmp.XXXXXX", outpath);
	fd = mkstemp(tmp);
	if (fd < 0) {
		recover_note_output_error(errno);
		return -1;
	}
	result = recover_write_inode_data(ctx, ri, fd);
	if (fstat(fd, &st) < 0) { close(fd); unlink(tmp); return -1; }
	if (close(fd) < 0) result = -1;
	if (result < 0) {
		/* Keep useful bytes but never silently label a failed copy complete. */
		strcat(relpath, ".partial");
		snprintf(outpath, sizeof(outpath), "%s/%s", ctx->output_dir, relpath);
		fprintf(stderr, "ino=%llu: partial output (mapping, I/O or quota)\n",
			(unsigned long long)ri->ino);
	}
	if (rename(tmp, outpath) < 0) {
		recover_note_output_error(errno);
		unlink(tmp);
		return -1;
	}

	/* Claims use linear data-device blocks, matching C6 and raw scanning.
	 * RT blocks occupy a separate address space; do not claim data blocks. */
	if (!result && !ri->is_rt) {
		for (int i = 0; i < ri->n_extents; i++) {
			recovered_extent_t *ex = &ri->extents[i];
			uint64_t linear, bsize = ctx->mp->m_sb.sb_blocksize;
			if (ex->flag == XFS_EXT_NORM &&
			    ex->startoff <= INT64_MAX / bsize &&
			    ex->startoff * bsize < ri->di_size &&
			    recover_extent_device_block(ctx->mp, ex->startblock,
				ex->blockcount, 0, &linear)) {
				uint64_t bytes = ri->di_size - ex->startoff * bsize;
				recover_claim_force(ctx, linear,
					min(ex->blockcount, (bytes + bsize - 1) / bsize));
			}
		}
	}
	const char *dname = dir_lookup_name(ctx, ri->ino);
	if (dname) snprintf(display_name, sizeof(display_name), "%s", dname);
	else snprintf(display_name, sizeof(display_name), "ino_%lu", (unsigned long)ri->ino);
	int type = ri->from_journal ? RECOV_TYPE_C4 : ri->from_rmap ? RECOV_TYPE_C5 :
		ri->from_evidence ? RECOV_TYPE_C8 : RECOV_TYPE_C1;
	if (manifest_add_file(ctx, type, ri->ino, display_name, relpath, st.st_size))
		return -1;
	/* Append has set file_tail, so no O(n) lookup is needed here. */
	ctx->file_tail->partial = result < 0;
	ctx->file_tail->copied_bytes = ctx->stats.bytes_recovered - before;
	ctx->file_tail->expected_size = ri->di_size;
	ctx->file_tail->generation = ri->generation;
	ctx->file_tail->lsn = ri->di_lsn;
	/* F3: complete inode-based outputs block weaker duplicates later.
	 * RMAP rebuilds carry no generation (stored as 0 = any). */
	if (result == 0)
		ino_lsn_map_insert(&ctx->recovered_inos, ri->ino,
			ri->from_rmap || ri->size_estimated ? 0 :
			(uint64_t)ri->generation + 1);
	else if (!ino_lsn_map_lookup(&ctx->recovered_inos, ri->ino, NULL))
		/* attempted, incomplete: weaker channels (C5/C8) would only
		 * produce another incomplete copy from the same blocks */
		ino_lsn_map_insert(&ctx->recovered_inos, ri->ino, RECOVERED_PARTIAL);
	ctx->file_tail->size_estimated = ri->size_estimated || ri->from_rmap;
	ctx->file_tail->size_max = ri->size_max;
	ctx->file_tail->prev_fs = ctx->cur_prev;
	ctx->file_tail->prior_version = ri->prior_version;
	ctx->file_tail->sources = ri->from_evidence;
	ctx->stats.inodes_recovered++;
	ctx->stats.chan[ri->from_journal ? CHAN_C4 : ri->from_rmap ? CHAN_C5 :
		ri->from_evidence ? CHAN_C8 : CHAN_C1]++;
	return result;
}

/* ─── M4: path-tree synthesis ─── */

/* mkdir_p() and path_segment_safe() live in recover_pathutil.c (libc-only,
 * unit-tested) — see recover.h. */

/* For each ino in dir_entries[], walk up via parent_ino to root.
 * Returns malloc'd string like "a/b/c/file.txt", or NULL if no path.
 * Caller frees.  Uses simple cycle guard (max 64 levels).  Unsafe
 * segments (".", "..", embedded '/') are skipped rather than aborting
 * the walk, so a partially-recovered path is still produced. */
static char *
build_path_for_ino(recovery_context_t *ctx, xfs_ino_t target_ino)
{
	xfs_ino_t cur = target_ino;
	char *segments[64];
	int nseg = 0;
	int i;

	for (int depth = 0; depth < 64; depth++) {
		const char *name = NULL;
		xfs_ino_t parent = 0;
		uint64_t idx;
		int stale = 0;
		if (ino_lsn_map_lookup(&ctx->dir_index, cur, &idx) &&
		    idx && idx <= (uint64_t)ctx->dir_entry_count) {
			name = ctx->dir_entries[idx - 1].name;
			parent = ctx->dir_entries[idx - 1].parent_ino;
			stale = ctx->dir_entries[idx - 1].stale_blk;
		}
		if (!name) {
			/* The directory's own name is gone (e.g. its inode was
			 * overwritten) but its entries survive: keep them grouped
			 * under the directory's inode number. */
			if (nseg && cur != ctx->mp->m_sb.sb_rootino &&
			    cur != target_ino && nseg < 64) {
				char seg[32];
				snprintf(seg, sizeof(seg), "ino%llu", (unsigned long long)cur);
				segments[nseg] = strdup(seg);
				if (segments[nseg]) nseg++;
			}
			break;
		}
		if (path_segment_safe(name))
			{
			segments[nseg] = strdup(name);
			if (!segments[nseg]) break;
			nseg++;
		}
		/* A directory block in free space cannot belong to a live
		 * directory: if its owner number is live now, that inode was
		 * reused and its current name is not this file's path. */
		/* A live *directory* owner is the same directory (one of its
		 * blocks emptied and was freed): keep walking its real path. */
		if (stale && !ctx->cur_prev && parent && parent != cur && nseg < 64 &&
		    recover_is_live(ctx, parent, NULL) &&
		    !ino_lsn_map_lookup(&ctx->live_dirs, parent, NULL)) {
			char old[48];
			snprintf(old, sizeof(old), "ino%llu.old", (unsigned long long)parent);
			segments[nseg] = strdup(old);
			if (segments[nseg]) nseg++;
			break;
		}
		if (parent == 0 || parent == cur)
			break;
		cur = parent;
	}

	if (nseg == 0)
		return NULL;

	/* Concatenate in reverse order */
	size_t total = 0;
	for (i = 0; i < nseg; i++)
		total += strlen(segments[i]) + 1;
	char *path = malloc(total + 1);
	if (!path) {
		for (i = 0; i < nseg; i++) free(segments[i]);
		return NULL;
	}
	path[0] = '\0';
	for (i = nseg - 1; i >= 0; i--) {
		strcat(path, segments[i]);
		if (i > 0) strcat(path, "/");
		free(segments[i]);
	}
	return path;
}

/* For every recovered file with non-zero ino, try to fill in a
 * synthesized "tree path".  Updates rf->path if a path was built.
 * Also creates symlinks under <output>/tree/<path> → <output>/<rf->path>
 */
static void
synthesize_tree(recovery_context_t *ctx)
{
	recovered_file_t *rf;
	char tree_dir[4096];
	snprintf(tree_dir, sizeof(tree_dir), "%s/tree", ctx->output_dir);
	mkdir(tree_dir, 0755);  /* may already exist */

	for (rf = ctx->file_list; rf; rf = rf->next) {
		char *spath;
		/* Only file data gets a place in the tree: metadata records
		 * attributed to an inode (a directory's index blocks, xattr
		 * fragments, ...) would occupy the directory's own path and
		 * hide every file below it. */
		if (rf->ino == 0 || rf->type == RECOV_TYPE_C7)
			continue;
		/* Names of an earlier filesystem live in its own inode space. */
		struct ino_lsn_map saved = ctx->dir_index;
		if (rf->prev_fs)
			ctx->dir_index = ctx->prev[rf->prev_fs - 1].dir_index;
		ctx->cur_prev = rf->prev_fs;
		spath = build_path_for_ino(ctx, rf->ino);
		ctx->cur_prev = 0;
		ctx->dir_index = saved;
		if (spath && rf->prev_fs) {
			char *p2 = malloc(strlen(spath) + 16);
			if (p2) sprintf(p2, "prev%d/%s", rf->prev_fs, spath);
			free(spath);
			spath = p2;
		}
		/* The live file keeps the plain name. */
		if (spath && rf->prior_version) {
			char *p2 = malloc(strlen(spath) + 8);
			if (p2) sprintf(p2, "%s.prior", spath);
			free(spath);
			spath = p2;
		}
		if (!spath)
			continue;

		/* mkdir -p <tree_dir>/<dirname(spath)> — via mkdir(2) only,
		 * never the shell, so recovered names with metachars are safe. */
		char tree_path[8192];
		snprintf(tree_path, sizeof(tree_path), "%s/%s", tree_dir, spath);
		char *slash = strrchr(tree_path, '/');
		if (slash) {
			*slash = '\0';
			if (mkdir_p(tree_path, 0755)) {
				fprintf(stderr, "tree: cannot create %s\n", tree_path);
				free(spath);
				continue;
			}
			*slash = '/';
		}

		/* symlink -f <output_dir>/<rf->path> tree/<spath>
		 * (use ../<rf->path> from tree dir) */
		char rel_target[8192] = "../";
		for (const char *c = spath; *c; c++)
			if (*c == '/') strcat(rel_target, "../");
		if (strlen(rel_target) + strlen(rf->path) >= sizeof(rel_target)) {
			free(spath); continue;
		}
		strcat(rel_target, rf->path);
		/* Keep the raw file path authoritative. Different historical
		 * candidates can share a name; never replace their first tree link. */
		int linked = symlink(rel_target, tree_path) == 0;
		if (!linked && errno == EEXIST) {
			char previous[8192];
			ssize_t len = readlink(tree_path, previous, sizeof(previous) - 1);
			if (len >= 0) { previous[len] = 0; linked = !strcmp(previous, rel_target); }
		}
		if (linked) {
			rf->tree_path = malloc(strlen("tree/") + strlen(spath) + 1);
			if (rf->tree_path) sprintf(rf->tree_path, "tree/%s", spath);
		}
		free(spath);
	}
}

/* ─── Finalize ─── */

/* D5: rmap owners whose inode Pass 2 did not find live.  Their blocks are
 * still allocated, so the inode is damaged or unreachable; Pass 6 rebuilds
 * them from RMAP unless another channel already recovered them
 * ("recovered"); otherwise they stay "orphaned".  Written to
 * rmap_consistency.txt for forensic follow-up. */
static void
rmap_consistency_report(recovery_context_t *ctx)
{
	char outpath[4096];
	FILE *f;
	size_t rebuilt = 0, orphaned = 0;

	if (!ctx || ctx->rmap_owners.count == 0)
		return;
	for (size_t i = 0; i < ctx->rmap_owners.cap; i++) {
		xfs_ino_t ino = ctx->rmap_owners.buckets[i].ino;
		if (ino && !recover_is_live(ctx, ino, NULL))
			orphaned++;
	}
	if (!orphaned)
		return;
	orphaned = 0;

	snprintf(outpath, sizeof(outpath), "%s/rmap_consistency.txt",
		ctx->output_dir);
	f = recover_fopen_output(outpath);
	if (!f)
		return;

	fprintf(f, "# RMAP consistency cross-check\n");
	fprintf(f, "# device: %s\n", ctx->device_path ? ctx->device_path : "");
	fprintf(f, "# rmap-only inodes (data extents allocated, inode not live):\n");
	for (size_t i = 0; i < ctx->rmap_owners.cap; i++) {
		xfs_ino_t ino = ctx->rmap_owners.buckets[i].ino;
		if (!ino || recover_is_live(ctx, ino, NULL))
			continue;
		int ok = recover_ino_complete(ctx, ino);
		fprintf(f, "  rmap-only ino=%llu %s\n", (unsigned long long)ino,
			ok ? "recovered" : "orphaned");
		if (ok) rebuilt++; else orphaned++;
	}
	fprintf(f, "# total rmap owners: %zu, rmap-only: %zu (recovered %zu, orphaned %zu)\n",
		ctx->rmap_owners.count, rebuilt + orphaned, rebuilt, orphaned);
	recover_fclose_output(f);
	manifest_add_file(ctx, RECOV_TYPE_C7, 0,
		"rmap_consistency", "rmap_consistency.txt", 0);
}

int
recover_output_finish(recovery_context_t *ctx)
{
	recovered_file_t *rf;
	int first = 1;

	if (!manifest_fp)
		return 0;

	/* M4: synthesize path tree before writing manifest, so the path
	 * field reflects the symbolic location. */
	synthesize_tree(ctx);

	/* D5: rmap consistency cross-check — flag rmap-mapped inodes whose
	 * data extents exist in the rmap btree but that were NOT recovered
	 * (orphaned data: the inode is gone/metadata-stale but its blocks
	 * are still mapped).  Written to rmap_consistency.txt. */
	rmap_consistency_report(ctx);

	/* Write all entries from file_list */
	for (rf = ctx->file_list; rf; rf = rf->next) {
		if (!first)
			fprintf(manifest_fp, ",\n");
		first = 0;

		fprintf(manifest_fp, "    {\"type\": \"%s\", ",
			type_name(rf->type));
		if (rf->ino)
			fprintf(manifest_fp, "\"ino\": %lu, ",
				(unsigned long)rf->ino);
		/* B8: name/path come from recovered directory entries and may
		 * contain JSON metacharacters — escape them. */
		fprintf(manifest_fp, "\"name\": \"");
		json_fwrite(manifest_fp, rf->name);
		fprintf(manifest_fp, "\", ");
		fprintf(manifest_fp, "\"size\": %lu, ",
			(unsigned long)rf->size);
		fprintf(manifest_fp, "\"file\": \"");
		json_fwrite(manifest_fp, rf->path);
		fprintf(manifest_fp, "\", \"status\": \"%s\"",
			rf->partial ? "PARTIAL" : "UNVERIFIED");
		if (rf->type == RECOV_TYPE_C1 || rf->type == RECOV_TYPE_C4 ||
		    rf->type == RECOV_TYPE_C5 || rf->type == RECOV_TYPE_C8)
			fprintf(manifest_fp, ", \"copied_bytes\": %llu, \"expected_size\": %llu",
				(unsigned long long)rf->copied_bytes,
				(unsigned long long)rf->expected_size);
		if (rf->type == RECOV_TYPE_C1 || rf->type == RECOV_TYPE_C4)
			fprintf(manifest_fp, ", \"generation\": %u, \"lsn\": \"%llx\"",
				rf->generation, (unsigned long long)rf->lsn);
		if (rf->size_estimated) fprintf(manifest_fp, ", \"size_estimated\": true");
		if (rf->size_estimated && rf->size_max > rf->size)
			fprintf(manifest_fp, ", \"size_max\": %llu", (unsigned long long)rf->size_max);
		if (rf->prev_fs) fprintf(manifest_fp, ", \"previous_fs\": %d", rf->prev_fs);
		if (rf->prior_version) fprintf(manifest_fp, ", \"prior_version\": true");
		if (rf->sources)
			fprintf(manifest_fp, ", \"evidence\": \"%s%s%s%s\"",
				rf->sources & EV_RMAP_STALE ? "rmap-stale " : "",
				rf->sources & EV_RMAP_SLACK ? "rmap-slack " : "",
				rf->sources & EV_BMBT ? "bmbt " : "",
				rf->sources & EV_INODE_RESIDUE ? "inode-residue" : "");
		if (rf->tree_path) {
			fprintf(manifest_fp, ", \"tree\": \"");
			json_fwrite(manifest_fp, rf->tree_path);
			fprintf(manifest_fp, "\"");
		}
		fprintf(manifest_fp, "}");
	}

	fprintf(manifest_fp, "\n  ],\n");

	/* Statistics */
	fprintf(manifest_fp, "  \"stats\": {\n");
	fprintf(manifest_fp, "    \"inodes_total\": %lu,\n",
		(unsigned long)ctx->stats.inodes_total);
	fprintf(manifest_fp, "    \"inodes_deleted\": %lu,\n",
		(unsigned long)ctx->stats.inodes_deleted);
	fprintf(manifest_fp, "    \"inodes_high_conf\": %lu,\n",
		(unsigned long)ctx->stats.inodes_high_conf);
	fprintf(manifest_fp, "    \"inodes_recovered\": %lu,\n",
		(unsigned long)ctx->stats.inodes_recovered);
	fprintf(manifest_fp, "    \"extents_recovered\": %lu,\n",
		(unsigned long)ctx->stats.extents_recovered);
	fprintf(manifest_fp, "    \"blocks_recovered\": %lu,\n",
		(unsigned long)ctx->stats.blocks_recovered);
	fprintf(manifest_fp, "    \"bytes_recovered\": %lu,\n",
		(unsigned long)ctx->stats.bytes_recovered);
	fprintf(manifest_fp, "    \"crc_mismatches\": %lu,\n",
		(unsigned long)ctx->stats.crc_mismatches);
	fprintf(manifest_fp, "    \"channels\": {\n");
	fprintf(manifest_fp, "      \"C1_inode\": %lu,\n",
		(unsigned long)ctx->stats.chan[CHAN_C1]);
	fprintf(manifest_fp, "      \"C2_bmbt\": %lu,\n",
		(unsigned long)ctx->stats.chan[CHAN_C2]);
	fprintf(manifest_fp, "      \"C3_dir\": %lu,\n",
		(unsigned long)ctx->stats.chan[CHAN_C3]);
	fprintf(manifest_fp, "      \"C4_journal\": %lu,\n",
		(unsigned long)ctx->stats.chan[CHAN_C4]);
	fprintf(manifest_fp, "      \"C5_rmap\": %lu,\n",
		(unsigned long)ctx->stats.chan[CHAN_C5]);
	fprintf(manifest_fp, "      \"C6_carve\": %lu,\n",
		(unsigned long)ctx->stats.chan[CHAN_C6]);
	fprintf(manifest_fp, "      \"C7_attr\": %lu,\n",
		(unsigned long)ctx->stats.chan[CHAN_C7]);
	fprintf(manifest_fp, "      \"C8_reconstructed\": %lu\n",
		(unsigned long)ctx->stats.chan[CHAN_C8]);
	fprintf(manifest_fp, "    }\n");
	fprintf(manifest_fp, "  }\n");

	fprintf(manifest_fp, "}\n");
	int failed = ferror(manifest_fp);
	if (fflush(manifest_fp) || fsync(fileno(manifest_fp))) failed = 1;
	if (fclose(manifest_fp)) failed = 1;
	manifest_fp = NULL;
	char manifest_tmp[4096], manifest_path[4096];
	snprintf(manifest_tmp, sizeof(manifest_tmp), "%s/manifest.json.tmp", ctx->output_dir);
	snprintf(manifest_path, sizeof(manifest_path), "%s/manifest.json", ctx->output_dir);
	if (failed || rename(manifest_tmp, manifest_path)) {
		recover_note_output_error(errno);
		fprintf(stderr, "cannot write %s\n", manifest_path);
		return -1;
	}

	printf("\nRecovery complete:\n");
	printf("  Inodes scanned:    %lu\n",
		(unsigned long)ctx->stats.inodes_total);
	printf("  Inodes deleted:    %lu\n",
		(unsigned long)ctx->stats.inodes_deleted);
	printf("  High-confidence:   %lu\n",
		(unsigned long)ctx->stats.inodes_high_conf);
	printf("  Files recovered:   %lu\n",
		(unsigned long)ctx->stats.inodes_recovered);
	printf("  Extents recovered: %lu\n",
		(unsigned long)ctx->stats.extents_recovered);
	printf("  Blocks recovered:  %lu\n",
		(unsigned long)ctx->stats.blocks_recovered);
	printf("  Bytes recovered:   %lu\n",
		(unsigned long)ctx->stats.bytes_recovered);
	printf("  CRC mismatches:    %lu\n",
		(unsigned long)ctx->stats.crc_mismatches);
	printf("  ── by channel ──\n");
	printf("  C1 (inode):    %lu\n",
		(unsigned long)ctx->stats.chan[CHAN_C1]);
	printf("  C2 (bmbt):     %lu\n",
		(unsigned long)ctx->stats.chan[CHAN_C2]);
	printf("  C3 (dir):      %lu\n",
		(unsigned long)ctx->stats.chan[CHAN_C3]);
	printf("  C4 (journal):  %lu\n",
		(unsigned long)ctx->stats.chan[CHAN_C4]);
	printf("  C5 (rmap):     %lu\n",
		(unsigned long)ctx->stats.chan[CHAN_C5]);
	printf("  C6 (carve):    %lu\n",
		(unsigned long)ctx->stats.chan[CHAN_C6]);
	printf("  C7 (attr):     %lu\n",
		(unsigned long)ctx->stats.chan[CHAN_C7]);
	printf("  C8 (rebuilt):  %lu\n",
		(unsigned long)ctx->stats.chan[CHAN_C8]);

	/* Free file list */
	recovered_file_t *next;
	for (rf = ctx->file_list; rf; rf = next) {
		next = rf->next;
		free(rf->name);
		free(rf->path);
		free(rf->tree_path);
		free(rf);
	}
	ctx->file_list = NULL;
	ctx->file_tail = NULL;
	ctx->file_count = 0;

	free(output_files_dir);
	output_files_dir = NULL;

	/* M8: clean up checkpoint on successful finish */
	recover_checkpoint_clear(ctx);

	return 0;
}

/* ─── M8: progress + checkpoint ─── */

static void write_checkpoint(recovery_context_t *ctx);  /* F6 forward decl */

/* F6 — graceful interrupt.  SIGINT/SIGTERM set a flag (async-signal-safe);
 * the recovery loops poll recover_check_interrupt() at pass boundaries and
 * per-AG/per-GB progress ticks, then flush the checkpoint and exit so a
 * Ctrl-C mid-Pass-3/7/8 resumes on the next run instead of losing the AG. */
static volatile sig_atomic_t g_recover_interrupt = 0;
static void recover_on_signal(int s) { (void)s; g_recover_interrupt = 1; }
void recover_install_signal_handlers(void)
{
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = recover_on_signal;
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = SA_RESTART;   /* don't EINTR in-flight pread/pwrite */
	sigaction(SIGINT,  &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
}
static void recover_check_interrupt(recovery_context_t *ctx)
{
	if (!g_recover_interrupt)
		return;
	write_checkpoint(ctx);
	fprintf(stderr, "\nInterrupted — checkpoint saved to %s\n",
		ctx->cp_path);
	exit(130);
}

/* Throttled progress line.  In VERBOSE mode always prints.  In quiet
 * mode, prints only if ≥5 s elapsed since last call.  A msg starting
 * with "Pass" forces emission so that pass boundaries are always
 * visible (cheap callers in pass init).  Format:
 *   [HH:MM:SS] <msg>
 */
void
recover_progress(recovery_context_t *ctx, const char *fmt, ...)
{
	recover_check_interrupt(ctx);
	time_t now = time(NULL);
	int verbose = !!(ctx->flags & RECOV_FLAG_VERBOSE);
	int force = (fmt && strncmp(fmt, "Pass", 4) == 0);

	if (!verbose && !force && now - ctx->last_progress < 5)
		return;
	ctx->last_progress = now;

	long elapsed = (long)(now - ctx->start_time);
	long h = elapsed / 3600;
	long m = (elapsed % 3600) / 60;
	long s = elapsed % 60;

	fprintf(stderr, "[%02ld:%02ld:%02ld] ", h, m, s);
	va_list ap;
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
	fflush(stderr);
}

/* M8/D7 — atomically write the checkpoint (temp + fsync + rename).
 * Records the passes_done bitmap for progress reporting. */
static void
write_checkpoint(recovery_context_t *ctx)
{
	char tmp[4096 + 8];
	FILE *f;

	if (ctx->flags & RECOV_FLAG_NO_CHECKPOINT)
		return;
	if (!ctx->cp_path[0])
		return;

	snprintf(tmp, sizeof(tmp), "%s.tmp", ctx->cp_path);
	f = recover_fopen_output(tmp);
	if (!f) return;
	fprintf(f,
		"{\"version\":1,\"device\":\"%s\","
		"\"passes_done\":%u,"
		"\"start_time\":%ld,\"timestamp\":%ld}\n",
		ctx->device_path ? ctx->device_path : "",
		ctx->passes_done,
		(long)ctx->start_time,
		(long)time(NULL));
	fflush(f);
	fsync(fileno(f));
	fclose(f);
	if (rename(tmp, ctx->cp_path) != 0)
		unlink(tmp);
}

void
recover_pass_done(recovery_context_t *ctx, int pass_idx)
{
	if (pass_idx < 0 || pass_idx > 31)
		return;
	ctx->passes_done |= (1u << pass_idx);

	if (ctx->flags & RECOV_FLAG_NO_CHECKPOINT)
		return;
	if (!ctx->cp_path[0])
		return;

	write_checkpoint(ctx);
}

/* Parse .checkpoint and populate ctx->passes_done.  Returns 1 on hit
 * (existing checkpoint with matching device), 0 if absent / mismatch. */
int
recover_checkpoint_load(recovery_context_t *ctx)
{
	if (ctx->flags & RECOV_FLAG_NO_CHECKPOINT)
		return 0;
	if (!ctx->cp_path[0])
		return 0;

	FILE *f = fopen(ctx->cp_path, "r");
	if (!f)
		return 0;
	char buf[4096];
	size_t n = fread(buf, 1, sizeof(buf) - 1, f);
	fclose(f);
	if (n == 0)
		return 0;
	buf[n] = '\0';

	/* Hand-rolled JSON-ish parser — match "passes_done":N and "device":"..." */
	const char *p_dev = strstr(buf, "\"device\":\"");
	const char *p_pas = strstr(buf, "\"passes_done\":");
	if (!p_dev || !p_pas)
		return 0;

	p_dev += strlen("\"device\":\"");
	const char *q = strchr(p_dev, '"');
	if (!q) return 0;
	if (ctx->device_path) {
		size_t dl = strlen(ctx->device_path);
		if ((size_t)(q - p_dev) != dl ||
		    memcmp(p_dev, ctx->device_path, dl) != 0) {
			fprintf(stderr,
				"checkpoint device mismatch — ignoring stale .checkpoint\n");
			return 0;
		}
	}

	/* Version 1 never persisted manifests, claims, directory entries or
	 * disk-LSNs. Skipping passes loses results and may replay stale data.
	 * Rebuild all state deterministically until a complete checkpoint
	 * format exists; old output files remain available during the scan. */
	ctx->passes_done = 0;
	fprintf(stderr, "checkpoint found: restarting scan to rebuild recovery state\n");
	return 0;
}

void
recover_checkpoint_clear(recovery_context_t *ctx)
{
	if (ctx->flags & RECOV_FLAG_NO_CHECKPOINT)
		return;
	if (ctx->cp_path[0])
		unlink(ctx->cp_path);
}

/* ─── M11: disk-LSN map + replay ─── */

void
recover_disk_lsn_record(recovery_context_t *ctx,
			xfs_ino_t ino, uint64_t di_lsn)
{
	ino_lsn_map_insert(&ctx->disk_lsn, ino, di_lsn);
}

int
recover_disk_lsn_lookup(recovery_context_t *ctx,
			xfs_ino_t ino, uint64_t *out_lsn)
{
	return ino_lsn_map_lookup(&ctx->disk_lsn, ino, out_lsn);
}
