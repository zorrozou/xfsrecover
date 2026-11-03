/*
 * fault_inject.h — force-included (-include) into the db/ sources of the
 * xfsrecover-fi test binary only.  Redirects libc calls that can fail to
 * counting wrappers so tests can make the Nth call fail deterministically:
 *
 *   XFSR_FAULT="pread:37"        37th pread fails (EIO)
 *   XFSR_FAULT="malloc:5:3"      5th, 6th and 7th malloc fail (ENOMEM)
 *   XFSR_FAULT="write:1:0"       every write from the 1st on fails (ENOSPC)
 *
 * Several specs may be joined with ','.  The product binary never sees
 * this header.
 */
#ifndef XFSR_FAULT_INJECT_H
#define XFSR_FAULT_INJECT_H
#include <stddef.h>
#include <stdio.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

void   *fi_malloc(size_t);
void   *fi_calloc(size_t, size_t);
void   *fi_realloc(void *, size_t);
char   *fi_strdup(const char *);
char   *fi_strndup(const char *, size_t);
ssize_t fi_pread(int, void *, size_t, off_t);
ssize_t fi_write(int, const void *, size_t);
int     fi_open(const char *, int, ...);
int     fi_close(int);
int     fi_mkstemp(char *);
int     fi_rename(const char *, const char *);
int     fi_fsync(int);
int     fi_ftruncate(int, off_t);
int     fi_mkdir(const char *, mode_t);
int     fi_symlink(const char *, const char *);
FILE   *fi_fdopen(int, const char *);
FILE   *fi_fopen(const char *, const char *);
int     fi_fclose(FILE *);
int     fi_fflush(FILE *);
char   *fi_realpath(const char *, char *);
off_t   fi_lseek(int, off_t, int);
int     fi_fstat(int, struct stat *);

#define malloc(n)            fi_malloc(n)
#define calloc(n, s)         fi_calloc(n, s)
#define realloc(p, n)        fi_realloc(p, n)
#define strdup(s)            fi_strdup(s)
#define strndup(s, n)        fi_strndup(s, n)
#define pread(f, b, n, o)    fi_pread(f, b, n, o)
#define write(f, b, n)       fi_write(f, b, n)
#define open(...)            fi_open(__VA_ARGS__)
#define close(f)             fi_close(f)
#define mkstemp(t)           fi_mkstemp(t)
#define rename(a, b)         fi_rename(a, b)
#define fsync(f)             fi_fsync(f)
#define ftruncate(f, n)      fi_ftruncate(f, n)
#define mkdir(p, m)          fi_mkdir(p, m)
#define symlink(a, b)        fi_symlink(a, b)
#define fdopen(f, m)         fi_fdopen(f, m)
#define fopen(p, m)          fi_fopen(p, m)
#define fclose(f)            fi_fclose(f)
#define fflush(f)            fi_fflush(f)
#define realpath(p, r)       fi_realpath(p, r)
#define lseek(f, o, w)       fi_lseek(f, o, w)
#define fstat(f, s)          fi_fstat(f, s)
#endif
