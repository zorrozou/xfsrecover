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
	snprintf(tmp, sizeof(tmp), "%s", path);
	len = strlen(tmp);
	if (len > 0 && tmp[len - 1] == '/')
		tmp[--len] = '\0';

	for (char *p = tmp + 1; *p; p++) {
		if (*p == '/') {
			*p = '\0';
			if (stat(tmp, &st) != 0) {
				if (mkdir(tmp, mode) != 0 && errno != EEXIST)
					return -1;
			}
			*p = '/';
		}
	}
	if (stat(tmp, &st) != 0) {
		if (mkdir(tmp, mode) != 0 && errno != EEXIST)
			return -1;
	}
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
			return -1;
		}
		if (n == 0)
			return -1;
		total += (size_t)n;
	}
	return (ssize_t)total;
}
