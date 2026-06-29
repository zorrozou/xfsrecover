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
	rf->name = name ? strdup(name) : strdup("unknown");
	rf->path = path ? strdup(path) : strdup("unknown");
	rf->size = size;
	rf->next = NULL;

	/* Append to tail */
	if (!ctx->file_list) {
		ctx->file_list = rf;
	} else {
		recovered_file_t *p = ctx->file_list;
		while (p->next)
			p = p->next;
		p->next = rf;
	}
	ctx->file_count++;

	/* F3: track every output ino for O(1) already-recovered checks. */
	if (ino != 0)
		ino_lsn_map_insert(&ctx->recovered_inos, (uint64_t)ino, 0);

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

/* ─── C3 directory entry lookup ─── */

const char *
dir_lookup_name(recovery_context_t *ctx, xfs_ino_t ino)
{
	for (int i = 0; i < ctx->dir_entry_count; i++) {
		if (ctx->dir_entries[i].ino == ino)
			return ctx->dir_entries[i].name;
	}
	return NULL;
}

/* ─── M6: claim-extent dedup ─── */

int
recover_claim_extent(recovery_context_t *ctx,
		     xfs_fsblock_t start, xfs_filblks_t len, xfs_ino_t owner)
{
	int i;
	if (len == 0) return 1;
	for (i = 0; i < ctx->claimed_count; i++) {
		xfs_fsblock_t a_start = ctx->claimed[i].start;
		xfs_filblks_t a_len   = ctx->claimed[i].len;
		/* overlap: [a_start, a_start+a_len) ∩ [start, start+len) */
		if (start < a_start + a_len && a_start < start + len)
			return 0;
	}
	if (ctx->claimed_count >= ctx->claimed_cap) {
		int newcap = ctx->claimed_cap ? ctx->claimed_cap * 2 : 256;
		void *p = realloc(ctx->claimed,
				newcap * sizeof(*ctx->claimed));
		if (!p) return 1;  /* skip dedup, behave as no-op */
		ctx->claimed = p;
		ctx->claimed_cap = newcap;
	}
	ctx->claimed[ctx->claimed_count].start = start;
	ctx->claimed[ctx->claimed_count].len   = len;
	ctx->claimed[ctx->claimed_count].owner = owner;
	ctx->claimed_count++;
	return 1;
}

/* B4: release every claim owned by ino (compacts the array).  Called when
 * a journal replay supersedes a C1 inode so its old physical regions are
 * available to C2/C6 again. */
void
recover_unclaim_ino(recovery_context_t *ctx, xfs_ino_t ino)
{
	int i, j = 0;
	for (i = 0; i < ctx->claimed_count; i++) {
		if (ctx->claimed[i].owner == ino)
			continue;  /* drop */
		if (j != i)
			ctx->claimed[j] = ctx->claimed[i];
		j++;
	}
	ctx->claimed_count = j;
}

/* B5: has the recovered-output quota been reached?  0 = unlimited. */
int
recover_quota_exceeded(recovery_context_t *ctx)
{
	if (!ctx || ctx->max_output_bytes == 0)
		return 0;
	return ctx->stats.bytes_recovered >= ctx->max_output_bytes;
}

/* D5: record an inode owner seen in the rmap btree (data-fork extents),
 * for the post-recovery consistency cross-check.  Dedup'd growable set. */
void
rmap_owner_record(recovery_context_t *ctx, xfs_ino_t ino)
{
	int i;
	if (!ctx || ino == 0)
		return;
	for (i = 0; i < ctx->rmap_owner_count; i++)
		if (ctx->rmap_owners[i] == ino)
			return;  /* already recorded */
	if (ctx->rmap_owner_count >= ctx->rmap_owner_cap) {
		int nc = ctx->rmap_owner_cap ? ctx->rmap_owner_cap * 2 : 1024;
		void *p = realloc(ctx->rmap_owners,
				(size_t)nc * sizeof(*ctx->rmap_owners));
		if (!p)
			return;
		ctx->rmap_owners = p;
		ctx->rmap_owner_cap = nc;
	}
	ctx->rmap_owners[ctx->rmap_owner_count++] = ino;
}

/* ─── Output initialization ─── */

int
recover_output_init(recovery_context_t *ctx)
{
	char path[4096];
	int ret;

	if (!ctx->output_dir) {
		ctx->output_dir = "RECOVER";
	}

	/* M8: stamp the run start time and pre-compute checkpoint path */
	ctx->start_time = time(NULL);
	ctx->last_progress = ctx->start_time;
	snprintf(ctx->cp_path, sizeof(ctx->cp_path),
		"%s/.checkpoint", ctx->output_dir);

	/* Create output directory structure */
	snprintf(path, sizeof(path), "%s/files", ctx->output_dir);
	ret = mkdir(ctx->output_dir, 0755);
	if (ret < 0 && errno != EEXIST) {
		perror("mkdir output_dir");
		return -1;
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
	snprintf(path, sizeof(path), "%s/manifest.json", ctx->output_dir);
	manifest_fp = fopen(path, "w");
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
	case RECOV_TYPE_C2: return "C2";
	case RECOV_TYPE_C6: return "C6";
	case RECOV_TYPE_C7: return "C7";
	default:            return "??";
	}
}

int
recover_output_inode(recovery_context_t *ctx, recovered_inode_t *ri)
{
	char outpath[4096];
	char *buf;
	int bsize = ctx->mp->m_sb.sb_blocksize;

	/* B2: skip only if there's nothing to write.  LOCAL-format inodes have
	 * n_extents==0 but carry inline local_data, so must NOT be rejected here. */
	if (!ri || (ri->n_extents == 0 && ri->local_len == 0))
		return 0;

	/* B5: stop recovering once the output quota is reached. */
	if (recover_quota_exceeded(ctx))
		return 0;

	/* Build output filename */
	snprintf(outpath, sizeof(outpath), "%s/%lu_%s.recovered",
		output_files_dir,
		(unsigned long)ri->ino,
		del_tier_name(ri->del_tier));

	if (ri->fmt == XFS_DINODE_FMT_LOCAL) {
		/* Write inline data directly */
		int fd;

		fd = open(outpath, O_CREAT | O_WRONLY | O_TRUNC | O_LARGEFILE, 0644);
		if (fd < 0) {
			perror("open local output");
			return -1;
		}
		if (ri->local_data && ri->local_len > 0) {
			if (write_all(fd, ri->local_data, ri->local_len) < 0)
				perror("write local output");
		}
		close(fd);
	} else if (ri->n_extents > 0) {
		/* M6: claim regions to dedup against C2/C6 later */
		for (int i = 0; i < ri->n_extents; i++) {
			recover_claim_extent(ctx, ri->extents[i].startblock,
				ri->extents[i].blockcount, ri->ino);
		}

		/* Copy data blocks from device */
		buf = malloc(bsize);
		if (!buf)
			return -1;

		int outfd = open(outpath,
			O_CREAT | O_WRONLY | O_TRUNC | O_LARGEFILE, 0644);
		if (outfd < 0) {
			perror("open output");
			free(buf);
			return -1;
		}

		for (int i = 0; i < ri->n_extents; i++) {
			recovered_extent_t *ex = &ri->extents[i];
			off_t foff = (off_t)ex->startoff * bsize;

			if (lseek(outfd, foff, SEEK_SET) < 0)
				continue;

			/* D4: realtime inode — extents live on the rt device
			 * (startblock is an rtextent number; each rtextent is
			 * sb_rextsize fs blocks).  Read the whole extent from
			 * rtdev_fd and write it at the file offset. */
			if (ri->is_rt && ctx->rtdev_fd >= 0) {
				uint32_t rextsize = ctx->mp->m_sb.sb_rextsize;
				if (rextsize == 0) rextsize = 1;
				size_t rt_bytes = (size_t)ex->blockcount *
					(size_t)rextsize * bsize;
				off_t rt_off = (off_t)ex->startblock *
					(off_t)rextsize * bsize;
				char *rtbuf = malloc(rt_bytes);
				if (rtbuf) {
					ssize_t nread = pread(ctx->rtdev_fd,
						rtbuf, rt_bytes, rt_off);
					if (nread > 0)
						write_all(outfd, rtbuf, (size_t)nread);
					free(rtbuf);
				}
				/* B3: rt extents counted in rtextents; report in fs-block units
				 * (blockcount*rextsize) and bytes (blockcount*rextsize*bsize).
				 * The post-loop accumulator skips rt extents to avoid
				 * double-counting and the missing rextsize factor. */
				ctx->stats.blocks_recovered += (uint64_t)ex->blockcount * rextsize;
				ctx->stats.bytes_recovered +=
					(uint64_t)ex->blockcount * rextsize * bsize;
				continue;
			}

			for (uint64_t blk = 0; blk < ex->blockcount; blk++) {
				uint64_t dev_blk = ex->startblock + blk;
				ssize_t nread;

				/* D1: pread (offset-based) instead of lseek+read
				 * on the shared device fd — avoids mutating the
				 * fd position (parallel-safe for D6) and the extra
				 * syscall. */
				nread = pread(ctx->device_fd, buf, bsize,
					(off_t)dev_blk * bsize);
				if (nread != bsize)
					break;

				ssize_t remaining = bsize;
				ssize_t written = 0;
				while (remaining > 0) {
					ssize_t nw = write(outfd,
						buf + written, remaining);
					if (nw < 0)
						break;
					written += nw;
					remaining -= nw;
				}
			}
		}

		/* D1: set the recovered file to the original di_size.  This both
		 * truncates DOWN when the last extent runs past di_size (extent
		 * blocks larger than the file) AND extends UP when the extent
		 * map is sparse and ends before di_size — the tail becomes a
		 * sparse hole rather than a truncated file.  Always ftruncate
		 * so the recovered size matches the original exactly. */
		if (ftruncate(outfd, (off_t)ri->di_size) < 0)
			perror("ftruncate output");

		close(outfd);
		free(buf);

		/* Update block/byte stats (rt extents already counted above). */
		for (int i = 0; i < ri->n_extents; i++) {
			if (ri->is_rt && ctx->rtdev_fd >= 0)
				continue;
			ctx->stats.blocks_recovered += ri->extents[i].blockcount;
			ctx->stats.bytes_recovered +=
				(uint64_t)ri->extents[i].blockcount * bsize;
		}
	}

	/* Resolve C3 directory name */
	const char *dname = dir_lookup_name(ctx, ri->ino);
	char display_name[256];
	if (dname)
		snprintf(display_name, sizeof(display_name), "%s", dname);
	else
		snprintf(display_name, sizeof(display_name), "ino_%lu",
			(unsigned long)ri->ino);

	/* Register in unified manifest */
	char relpath[512];
	snprintf(relpath, sizeof(relpath), "files/%lu_%s.recovered",
		(unsigned long)ri->ino, del_tier_name(ri->del_tier));
	manifest_add_file(ctx, RECOV_TYPE_C1, ri->ino, display_name, relpath,
		ri->di_size);

	/* B1: per-channel counters and inodes_recovered are incremented by the
	 * caller (C1/G2/G1/C4) so each file is attributed to exactly one channel
	 * and counted once — previously this path double-counted C1 and
	 * inodes_recovered for every caller that also bumped them. */

	return 0;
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

	while (nseg < 64) {
		const char *name = NULL;
		xfs_ino_t parent = 0;
		for (i = 0; i < ctx->dir_entry_count; i++) {
			if (ctx->dir_entries[i].ino == cur) {
				name = ctx->dir_entries[i].name;
				parent = ctx->dir_entries[i].parent_ino;
				break;
			}
		}
		if (!name)
			break;
		if (path_segment_safe(name))
			segments[nseg++] = strdup(name);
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
		if (rf->ino == 0)
			continue;
		spath = build_path_for_ino(ctx, rf->ino);
		if (!spath)
			continue;

		/* mkdir -p <tree_dir>/<dirname(spath)> — via mkdir(2) only,
		 * never the shell, so recovered names with metachars are safe. */
		char tree_path[8192];
		snprintf(tree_path, sizeof(tree_path), "%s/%s", tree_dir, spath);
		char *slash = strrchr(tree_path, '/');
		if (slash) {
			*slash = '\0';
			mkdir_p(tree_path, 0755);
			*slash = '/';
		}

		/* symlink -f <output_dir>/<rf->path> tree/<spath>
		 * (use ../<rf->path> from tree dir) */
		char rel_target[8192];
		snprintf(rel_target, sizeof(rel_target), "../%s", rf->path);
		unlink(tree_path);  /* in case of re-run */
		if (symlink(rel_target, tree_path) == 0) {
			/* Update manifest's path to the synthesized one */
			char *new_path = malloc(strlen("tree/") + strlen(spath) + 1);
			if (new_path) {
				sprintf(new_path, "tree/%s", spath);
				free(rf->path);
				rf->path = new_path;
			}
		}
		free(spath);
	}
}

/* ─── Finalize ─── */

/* D5: cross-check rmap inode owners against the recovered file list, both
 * directions:
 *  - orphaned:  rmap maps an inode's data extents but the inode was NOT
 *    recovered (deleted + freed, or metadata-stale) — its blocks are
 *    potential carve targets.
 *  - missing-rmap: an inode was recovered but has NO rmap data-extent
 *    record (e.g. a stale dinode copy found by the physical scan whose
 *    ino doesn't match any rmap owner) — its extent map may be stale.
 * Written to rmap_consistency.txt for forensic follow-up. */
static void
rmap_consistency_report(recovery_context_t *ctx)
{
	char outpath[4096];
	FILE *f;
	int i, orphaned = 0, missing = 0;
	recovered_file_t *rf;

	if (!ctx || ctx->rmap_owner_count == 0)
		return;

	snprintf(outpath, sizeof(outpath), "%s/rmap_consistency.txt",
		ctx->output_dir);
	f = fopen(outpath, "w");
	if (!f)
		return;

	fprintf(f, "# RMAP consistency cross-check\n");
	fprintf(f, "# device: %s\n", ctx->device_path ? ctx->device_path : "");

	/* orphaned: rmap owner not recovered */
	fprintf(f, "# orphaned (rmap data extents, inode NOT recovered):\n");
	for (i = 0; i < ctx->rmap_owner_count; i++) {
		xfs_ino_t ino = ctx->rmap_owners[i];
		int found = 0;
		for (rf = ctx->file_list; rf; rf = rf->next)
			if (rf->ino == ino) { found = 1; break; }
		if (!found) {
			fprintf(f, "  orphaned ino=%llu\n", (unsigned long long)ino);
			orphaned++;
		}
	}

	/* missing-rmap: recovered inode with no rmap data record */
	fprintf(f, "# missing-rmap (recovered inode, NO rmap data extents):\n");
	for (rf = ctx->file_list; rf; rf = rf->next) {
		if (rf->ino == 0)
			continue;
		int found = 0;
		for (i = 0; i < ctx->rmap_owner_count; i++)
			if (ctx->rmap_owners[i] == rf->ino) { found = 1; break; }
		if (!found) {
			fprintf(f, "  missing-rmap ino=%llu (%s)\n",
				(unsigned long long)rf->ino,
				rf->path ? rf->path : "");
			missing++;
		}
	}

	fprintf(f, "# total rmap owners: %d, orphaned: %d, missing-rmap: %d\n",
		ctx->rmap_owner_count, orphaned, missing);
	fclose(f);

	if (orphaned > 0 || missing > 0) {
		char relpath[512];
		snprintf(relpath, sizeof(relpath), "rmap_consistency.txt");
		manifest_add_file(ctx, RECOV_TYPE_C7, 0,
			"rmap_consistency", relpath, 0);
	}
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
		fprintf(manifest_fp, "\"}");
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
	fprintf(manifest_fp, "      \"C7_attr\": %lu\n",
		(unsigned long)ctx->stats.chan[CHAN_C7]);
	fprintf(manifest_fp, "    }\n");
	fprintf(manifest_fp, "  }\n");

	fprintf(manifest_fp, "}\n");
	fclose(manifest_fp);
	manifest_fp = NULL;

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

	/* Free file list */
	recovered_file_t *next;
	for (rf = ctx->file_list; rf; rf = next) {
		next = rf->next;
		free(rf->name);
		free(rf->path);
		free(rf);
	}
	ctx->file_list = NULL;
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
 * Includes passes_done bitmap and, for finer-grained resume (D7), the
 * next AG to process within Pass 3. */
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
	f = fopen(tmp, "w");
	if (!f) return;
	fprintf(f,
		"{\"version\":1,\"device\":\"%s\","
		"\"passes_done\":%u,\"pass3_ag\":%u,"
		"\"start_time\":%ld,\"timestamp\":%ld}\n",
		ctx->device_path ? ctx->device_path : "",
		ctx->passes_done,
		(unsigned)ctx->cp_pass3_ag,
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
	/* D7: a completed pass clears its intra-pass resume point. */
	if (pass_idx == 3)
		ctx->cp_pass3_ag = 0;

	if (ctx->flags & RECOV_FLAG_NO_CHECKPOINT)
		return;
	if (!ctx->cp_path[0])
		return;

	write_checkpoint(ctx);
}

/* D7: persist finer-grained progress within a pass (currently Pass 3's
 * per-AG free-space scan).  ag is the next AG to process, so a crash
 * resumes there.  Keeps passes_done unchanged (the pass isn't complete). */
void
recover_checkpoint_progress(recovery_context_t *ctx, int pass_idx,
			     uint32_t ag)
{
	recover_check_interrupt(ctx);
	if (ctx->flags & RECOV_FLAG_NO_CHECKPOINT)
		return;
	if (!ctx->cp_path[0])
		return;
	if (pass_idx == 3)
		ctx->cp_pass3_ag = ag;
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

	p_pas += strlen("\"passes_done\":");
	uint32_t pd = (uint32_t)strtoul(p_pas, NULL, 10);
	ctx->passes_done = pd;

	/* D7: finer-grained Pass 3 resume point (next AG). */
	const char *p_ag = strstr(buf, "\"pass3_ag\":");
	if (p_ag) {
		p_ag += strlen("\"pass3_ag\":");
		ctx->cp_pass3_ag = (uint32_t)strtoul(p_ag, NULL, 10);
	}

	if (pd != 0 || ctx->cp_pass3_ag != 0) {
		fprintf(stderr,
			"resuming from .checkpoint (passes_done=0x%x, pass3_ag=%u)\n",
			pd, (unsigned)ctx->cp_pass3_ag);
		return 1;
	}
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

/* M11 — drop a previous C1 manifest entry for this ino so the journal
 * version replaces (rather than duplicates) the stale C1 output.
 * Also unclaims any extents previously claimed for this ino so that
 * the new extent list can re-claim its (correct) physical regions. */
static void
manifest_drop_c1_for_ino(recovery_context_t *ctx, xfs_ino_t ino)
{
	recovered_file_t **pp = &ctx->file_list;
	recovered_file_t *p;
	while ((p = *pp) != NULL) {
		if (p->type == RECOV_TYPE_C1 && p->ino == ino) {
			*pp = p->next;
			free(p->name);
			free(p->path);
			free(p);
			ctx->file_count--;
			continue;
		}
		pp = &p->next;
	}
}

int
recover_replace_inode(recovery_context_t *ctx, recovered_inode_t *ri)
{
	if (!ri)
		return -1;

	/* Drop existing stale C1 manifest entry for this ino so we don't
	 * end up with two entries pointing at the same recovered file. */
	manifest_drop_c1_for_ino(ctx, ri->ino);

	/* B4: release the old C1 inode's physical-region claims so the new
	 * (journal-derived) extent map can re-claim its correct regions and
	 * C2/C6 are free to recover anything the old map held but the new one
	 * does not. */
	recover_unclaim_ino(ctx, ri->ino);

	/* Output again — recover_output_inode overwrites the existing
	 * RECOVER/files/<ino>_<tier>.recovered (O_TRUNC) and re-registers a
	 * fresh manifest entry. */
	return recover_output_inode(ctx, ri);
}
