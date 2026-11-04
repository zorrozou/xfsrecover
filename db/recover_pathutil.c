/*
 * B1 — shell-free path helpers for recovery output tree synthesis.
 *
 * These are deliberately kept in a translation unit with no libxfs
 * dependency (libc only) so they can be unit-tested in isolation and so
 * the unit test can prove, deterministically, that no shell is ever
 * invoked for a path containing shell metacharacters.
 */
#include "recover.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <errno.h>
#include <fcntl.h>

/* Output failures are counted so the run can end with a non-zero status;
 * a full output filesystem additionally stops further output. */
unsigned long recover_output_errors;
unsigned long recover_read_errors;
int recover_output_full;

void
recover_note_output_error(int err)
{
	recover_output_errors++;
	if (err == ENOSPC || err == EDQUOT)
		recover_output_full = 1;
}

/* Refuse symlinks, hardlinks and special files before truncating an output.
 * This keeps a pre-existing output link from damaging the recovery source. */
int recover_open_output(const char *path, mode_t mode)
{
	int fd = open(path, O_CREAT | O_WRONLY | O_NOFOLLOW | O_NONBLOCK, mode);
	struct stat st;
	if (fd < 0) {
		recover_note_output_error(errno);
		return -1;
	}
	if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_nlink != 1 ||
	    ftruncate(fd, 0)) {
		close(fd);
		recover_note_output_error(EINVAL);
		errno = EINVAL;
		return -1;
	}
	return fd;
}

FILE *recover_fopen_output(const char *path)
{
	int fd = recover_open_output(path, 0644);
	if (fd < 0) return NULL;
	FILE *f = fdopen(fd, "w");
	if (!f) {
		recover_note_output_error(errno);
		close(fd);
	}
	return f;
}

/* Close a text report opened with recover_fopen_output, counting any
 * buffered write failure. */
int
recover_fclose_output(FILE *f)
{
	int bad = ferror(f);
	if (fclose(f) != 0)
		bad = 1;
	if (bad)
		recover_note_output_error(errno ? errno : EIO);
	return bad ? -1 : 0;
}

/* Recursively create every directory along path (equivalent to mkdir -p).
 * Uses mkdir(2) only — never invokes the shell — so recovered filenames
 * containing shell metacharacters cannot escape or inject commands.
 * Returns 0 on success or if the final dir already exists, -1 on error. */
int
mkdir_p(const char *path, mode_t mode)
{
	char tmp[8192];
	size_t len;
	struct stat st;

	if (!path || !*path)
		return -1;
	if (strlen(path) >= sizeof(tmp)) return -1;
	snprintf(tmp, sizeof(tmp), "%s", path);
	len = strlen(tmp);
	if (len > 0 && tmp[len - 1] == '/')
		tmp[--len] = '\0';

	for (char *p = tmp + 1; *p; p++) {
		if (*p == '/') {
			*p = '\0';
			if (lstat(tmp, &st) != 0) {
				if (mkdir(tmp, mode) != 0 && errno != EEXIST)
					return -1;
			} else if (!S_ISDIR(st.st_mode)) return -1;
			*p = '/';
		}
	}
	if (lstat(tmp, &st) != 0) {
		if (mkdir(tmp, mode) != 0 && errno != EEXIST)
			return -1;
	} else if (!S_ISDIR(st.st_mode)) return -1;
	return 0;
}

/* A recovered directory-entry name is safe to embed in a synthesized path
 * only if it cannot escape the tree root or collapse path levels.  XFS dir
 * names never contain '/', but recovered metadata may be corrupt. */
int
path_segment_safe(const char *name)
{
	if (!name || !*name)
		return 0;
	if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
		return 0;
	if (strchr(name, '/'))
		return 0;
	return 1;
}

/* B8: write a string to fp with JSON string escaping (the surrounding
 * quotes are NOT written — the caller emits them).  Recovered filenames
 * are arbitrary byte sequences from disk and may contain '"', '\', or
 * control characters that would otherwise break the manifest JSON. */
void
json_fwrite(FILE *fp, const char *s)
{
	const unsigned char *p;

	if (!fp || !s)
		return;
	for (p = (const unsigned char *)s; *p; p++) {
		switch (*p) {
		case '"':  fputs("\\\"", fp); break;
		case '\\': fputs("\\\\", fp); break;
		case '\n': fputs("\\n", fp); break;
		case '\r': fputs("\\r", fp); break;
		case '\t': fputs("\\t", fp); break;
		case '\b': fputs("\\b", fp); break;
		case '\f': fputs("\\f", fp); break;
		default:
			if (*p < 0x20)
				fprintf(fp, "\\u%04x", *p);
			else
				fputc(*p, fp);
		}
	}
}

/* B7: write the full buffer, retrying on partial writes and EINTR.
 * Returns the number of bytes written (== len) on success, or -1 on
 * failure (errno set).  Replaces bare write() calls whose
 * warn_unused_result return was ignored and which could silently lose a
 * short write of recovered data. */
ssize_t
write_all(int fd, const void *buf, size_t len)
{
	const char *p = buf;
	size_t total = 0;

	while (total < len) {
		ssize_t n = write(fd, p + total, len - total);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			recover_note_output_error(errno);
			return -1;
		}
		if (n == 0) {
			recover_note_output_error(EIO);
			return -1;
		}
		total += (size_t)n;
	}
	return (ssize_t)total;
}

/* ─── C2: ino→lsn hash map (replaces the O(n) linear disk_lsn scan) ───
 *
 * Open-addressing hash table with linear probing, keyed by inode number.
 * ino == 0 is the empty-sentinel (record() rejects it).  Grows + rehashes
 * at 70% load.  Kept libc-only so it can be unit-tested in isolation. */

#define INO_LSN_INIT_CAP 1024  /* power of 2 */

static uint32_t
ino_lsn_hash(uint64_t ino)
{
	uint64_t h = ino;
	h ^= h >> 33;
	h *= 0xff51afd7ed558ccdULL;
	h ^= h >> 33;
	h *= 0xc4ceb9fe1a85ec53ULL;
	h ^= h >> 33;
	return (uint32_t)h;
}

static int
ino_lsn_grow(struct ino_lsn_map *m, size_t newcap)
{
	struct ino_lsn_entry *old = m->buckets;
	size_t oldcap = m->cap, i;
	struct ino_lsn_entry *nb = calloc(newcap, sizeof(*nb));
	if (!nb)
		return -1;
	m->buckets = nb;
	m->cap = newcap;
	m->count = 0;
	for (i = 0; i < oldcap; i++) {
		if (old[i].ino != 0)
			ino_lsn_map_insert(m, old[i].ino, old[i].lsn);
	}
	free(old);
	return 0;
}

void
ino_lsn_map_init(struct ino_lsn_map *m)
{
	if (!m) return;
	m->buckets = NULL;
	m->cap = 0;
	m->count = 0;
}

void
ino_lsn_map_free(struct ino_lsn_map *m)
{
	if (!m) return;
	free(m->buckets);
	m->buckets = NULL;
	m->cap = m->count = 0;
}

void
ino_lsn_map_insert(struct ino_lsn_map *m, uint64_t ino, uint64_t lsn)
{
	size_t mask, i, pos;
	if (!m || ino == 0)
		return;
	if (m->cap == 0)
		ino_lsn_grow(m, INO_LSN_INIT_CAP);
	/* grow at 70% load */
	if (m->count * 10 >= m->cap * 7)
		ino_lsn_grow(m, m->cap * 2);
	if (m->cap == 0)
		return;  /* grow failed — drop the entry */
	mask = m->cap - 1;
	pos = ino_lsn_hash(ino) & mask;
	for (i = 0; i < m->cap; i++) {
		size_t b = (pos + i) & mask;
		if (m->buckets[b].ino == 0) {
			m->buckets[b].ino = ino;
			m->buckets[b].lsn = lsn;
			m->count++;
			return;
		}
		if (m->buckets[b].ino == ino) {
			m->buckets[b].lsn = lsn;  /* update */
			return;
		}
	}
}

int
ino_lsn_map_lookup(const struct ino_lsn_map *m, uint64_t ino, uint64_t *out)
{
	size_t mask, i, pos;
	if (!m || ino == 0 || m->cap == 0)
		return 0;
	mask = m->cap - 1;
	pos = ino_lsn_hash(ino) & mask;
	for (i = 0; i < m->cap; i++) {
		size_t b = (pos + i) & mask;
		if (m->buckets[b].ino == 0)
			return 0;  /* empty → miss */
		if (m->buckets[b].ino == ino) {
			if (out)
				*out = m->buckets[b].lsn;
			return 1;
		}
	}
	return 0;
}
