/*
 * B1 — shell-free path helpers for recovery output tree synthesis.
 *
 * These are deliberately kept in a translation unit with no libxfs
 * dependency (libc only) so they can be unit-tested in isolation and so
 * the unit test can prove, deterministically, that no shell is ever
 * invoked for a path containing shell metacharacters.
 */
#include "recover.h"
#include <stdlib.h>
#include <string.h>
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
