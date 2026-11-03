/* Counting libc wrappers for the xfsrecover-fi test binary.  The target's
 * -include applies to this file too, so drop the redirections first: the
 * wrappers must reach the real functions. */
#undef malloc
#undef calloc
#undef realloc
#undef strdup
#undef strndup
#undef pread
#undef write
#undef open
#undef close
#undef mkstemp
#undef rename
#undef fsync
#undef ftruncate
#undef mkdir
#undef symlink
#undef fdopen
#undef fopen
#undef fclose
#undef fflush
#undef realpath
#undef lseek
#undef fstat
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>

enum { F_MALLOC, F_CALLOC, F_REALLOC, F_STRDUP, F_STRNDUP, F_PREAD, F_WRITE,
       F_OPEN, F_CLOSE, F_MKSTEMP, F_RENAME, F_FSYNC, F_FTRUNCATE, F_MKDIR,
       F_SYMLINK, F_FDOPEN, F_FOPEN, F_FCLOSE, F_FFLUSH, F_REALPATH, F_LSEEK,
       F_FSTAT, F_MAX };
static const char *names[F_MAX] = { "malloc", "calloc", "realloc", "strdup",
	"strndup", "pread", "write", "open", "close", "mkstemp", "rename",
	"fsync", "ftruncate", "mkdir", "symlink", "fdopen", "fopen", "fclose",
	"fflush", "realpath", "lseek", "fstat" };
static unsigned long calls[F_MAX], first[F_MAX], span[F_MAX];
static int parsed;

static void parse(void)
{
	const char *env = getenv("XFSR_FAULT");
	parsed = 1;
	if (!env) return;
	char *copy = strdup(env), *save = NULL;
	for (char *tok = strtok_r(copy, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
		char name[32]; unsigned long n = 0, c = 1;
		if (sscanf(tok, "%31[a-z]:%lu:%lu", name, &n, &c) < 2) continue;
		for (int i = 0; i < F_MAX; i++)
			if (!strcmp(name, names[i])) { first[i] = n; span[i] = c; }
	}
	free(copy);
}

/* 1 if this call of function f must fail. */
static int hit(int f)
{
	if (!parsed) parse();
	unsigned long n = ++calls[f];
	if (!first[f] || n < first[f]) return 0;
	return span[f] == 0 || n < first[f] + span[f];
}

#define FAIL(f, err, ret) do { if (hit(f)) { errno = err; return ret; } } while (0)

void *fi_malloc(size_t n) { FAIL(F_MALLOC, ENOMEM, NULL); return malloc(n); }
void *fi_calloc(size_t n, size_t s) { FAIL(F_CALLOC, ENOMEM, NULL); return calloc(n, s); }
void *fi_realloc(void *p, size_t n) { FAIL(F_REALLOC, ENOMEM, NULL); return realloc(p, n); }
char *fi_strdup(const char *s) { FAIL(F_STRDUP, ENOMEM, NULL); return strdup(s); }
char *fi_strndup(const char *s, size_t n) { FAIL(F_STRNDUP, ENOMEM, NULL); return strndup(s, n); }
ssize_t fi_pread(int f, void *b, size_t n, off_t o) { FAIL(F_PREAD, EIO, -1); return pread(f, b, n, o); }
ssize_t fi_write(int f, const void *b, size_t n) { FAIL(F_WRITE, ENOSPC, -1); return write(f, b, n); }
int fi_open(const char *p, int fl, ...)
{
	mode_t m = 0;
	if (fl & O_CREAT) { va_list ap; va_start(ap, fl); m = va_arg(ap, int); va_end(ap); }
	FAIL(F_OPEN, EACCES, -1);
	return open(p, fl, m);
}
int fi_close(int f) { if (hit(F_CLOSE)) { close(f); errno = EIO; return -1; } return close(f); }
int fi_mkstemp(char *t) { FAIL(F_MKSTEMP, ENOSPC, -1); return mkstemp(t); }
int fi_rename(const char *a, const char *b) { FAIL(F_RENAME, EIO, -1); return rename(a, b); }
int fi_fsync(int f) { FAIL(F_FSYNC, EIO, -1); return fsync(f); }
int fi_ftruncate(int f, off_t n) { FAIL(F_FTRUNCATE, EIO, -1); return ftruncate(f, n); }
int fi_mkdir(const char *p, mode_t m) { FAIL(F_MKDIR, EACCES, -1); return mkdir(p, m); }
int fi_symlink(const char *a, const char *b) { FAIL(F_SYMLINK, EIO, -1); return symlink(a, b); }
FILE *fi_fdopen(int f, const char *m) { FAIL(F_FDOPEN, ENOMEM, NULL); return fdopen(f, m); }
FILE *fi_fopen(const char *p, const char *m) { FAIL(F_FOPEN, EACCES, NULL); return fopen(p, m); }
int fi_fclose(FILE *f) { if (hit(F_FCLOSE)) { fclose(f); errno = EIO; return EOF; } return fclose(f); }
int fi_fflush(FILE *f) { FAIL(F_FFLUSH, EIO, EOF); return fflush(f); }
char *fi_realpath(const char *p, char *r) { FAIL(F_REALPATH, ENOENT, NULL); return realpath(p, r); }
off_t fi_lseek(int f, off_t o, int w) { FAIL(F_LSEEK, EINVAL, (off_t)-1); return lseek(f, o, w); }
int fi_fstat(int f, struct stat *s) { FAIL(F_FSTAT, EIO, -1); return fstat(f, s); }
