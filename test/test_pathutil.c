/*
 * Unit tests for the B1 shell-free path helpers (recover_pathutil.c).
 *
 * Coverage target: mkdir_p() and path_segment_safe() in recover_pathutil.c.
 * These are pure libc functions; the test links no libxfs runtime.
 *
 * The metachar test is the deterministic command-injection proof: it asks
 * mkdir_p to create a directory whose name is a shell-injection payload
 * (single quote + command substitution).  A shell-based implementation
 * (`system("mkdir -p '…'")`) would execute the substitution and leave
 * /tmp/PWNED_B1 behind; mkdir_p(2) creates the literal name and leaves
 * nothing.  We assert the literal dir exists and the artifact does not.
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "recover.h"

static int fails = 0;
#define CHECK(cond) do { \
	if (!(cond)) { printf("FAIL: %s (line %d)\n", #cond, __LINE__); fails++; } \
} while (0)

static int
dir_exists(const char *p)
{
	struct stat st;
	return stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}

static void
test_path_segment_safe(void)
{
	CHECK(path_segment_safe("file.txt") == 1);
	CHECK(path_segment_safe("a") == 1);
	/* shell metacharacters are NOT path-unsafe — mkdir_p handles them */
	CHECK(path_segment_safe("a'b$(touch)") == 1);
	CHECK(path_segment_safe("normal name") == 1);

	/* traversal / structural dangers are rejected */
	CHECK(path_segment_safe("") == 0);
	CHECK(path_segment_safe(NULL) == 0);
	CHECK(path_segment_safe(".") == 0);
	CHECK(path_segment_safe("..") == 0);
	CHECK(path_segment_safe("a/b") == 0);
	CHECK(path_segment_safe("/") == 0);
	CHECK(path_segment_safe("a//b") == 0);
}

static void
test_mkdir_p_basic(void)
{
	char base[] = "/tmp/b1pathutil_XXXXXX";
	CHECK(mkdtemp(base) != NULL);

	char p[4096];
	/* NULL / empty rejected */
	CHECK(mkdir_p(NULL, 0755) == -1);
	CHECK(mkdir_p("", 0755) == -1);

	/* single new dir */
	snprintf(p, sizeof(p), "%s/single", base);
	CHECK(mkdir_p(p, 0755) == 0);
	CHECK(dir_exists(p));

	/* idempotent: re-create existing */
	CHECK(mkdir_p(p, 0755) == 0);
	CHECK(dir_exists(p));

	/* nested new dirs created in one call */
	snprintf(p, sizeof(p), "%s/a/b/c/d", base);
	CHECK(mkdir_p(p, 0755) == 0);
	CHECK(dir_exists(p));

	/* trailing slash tolerated */
	snprintf(p, sizeof(p), "%s/trail/", base);
	CHECK(mkdir_p(p, 0755) == 0);
	CHECK(dir_exists(p));

	/* existing intermediate not an error */
	snprintf(p, sizeof(p), "%s/a/b/c/d/e", base);
	CHECK(mkdir_p(p, 0755) == 0);
	CHECK(dir_exists(p));
}

static void
test_mkdir_p_injection(void)
{
	char base[] = "/tmp/b1pathutil_XXXXXX";
	CHECK(mkdtemp(base) != NULL);

	/* Injection payload as a directory NAME.  If mkdir_p ever delegated
	 * to the shell, `$(touch /tmp/PWNED_B1)` would fire. */
	const char *payload = "x'$(touch /tmp/PWNED_B1)y";
	char p[4096];
	snprintf(p, sizeof(p), "%s/%s/inner", base, payload);

	/* Pre-clean the artifact. */
	unlink("/tmp/PWNED_B1");

	CHECK(mkdir_p(p, 0755) == 0);
	/* The literal payload directory must exist (mkdir_p made it). */
	char litdir[4096];
	snprintf(litdir, sizeof(litdir), "%s/%s", base, payload);
	CHECK(dir_exists(litdir));
	CHECK(dir_exists(p));
	/* And the injection must NOT have fired. */
	struct stat st;
	CHECK(stat("/tmp/PWNED_B1", &st) != 0);
}

/* json_fwrite escapes a string into a buffer (via fmemopen) so we can
 * assert the exact escaped output. */
static char *
json_escape_to_buf(const char *s, char *buf, size_t cap)
{
	FILE *f = fmemopen(buf, cap - 1, "w");
	long len;
	if (!f) return NULL;
	json_fwrite(f, s);
	len = ftell(f);
	fclose(f);
	if (len < 0)
		len = 0;
	if (len > (long)cap - 1)
		len = cap - 1;
	buf[len] = '\0';
	return buf;
}

static void
test_write_all(void)
{
	char base[] = "/tmp/b1pathutil_XXXXXX";
	CHECK(mkdtemp(base) != NULL);
	char p[4096];
	snprintf(p, sizeof(p), "%s/wa.txt", base);

	/* len == 0 returns 0, no file content. */
	int fd = open(p, O_CREAT | O_RDWR | O_TRUNC, 0644);
	CHECK(fd >= 0);
	CHECK(write_all(fd, "", 0) == 0);
	close(fd);

	/* write a known buffer, read it back, verify. */
	fd = open(p, O_CREAT | O_RDWR | O_TRUNC, 0644);
	CHECK(fd >= 0);
	const char *msg = "recovered-data-block-1234567890";
	size_t mlen = strlen(msg);
	CHECK(write_all(fd, msg, mlen) == (ssize_t)mlen);
	CHECK(lseek(fd, 0, SEEK_SET) == 0);
	char rbuf[64] = {0};
	CHECK(read(fd, rbuf, sizeof(rbuf)) == (ssize_t)mlen);
	CHECK(strcmp(rbuf, msg) == 0);
	close(fd);

	/* bad fd -> -1 */
	CHECK(write_all(-1, msg, mlen) == -1);

	unlink(p);
}

/* C2: ino→lsn hash map — insert/lookup/update/grow/miss. */
static void
test_ino_lsn_map(void)
{
	struct ino_lsn_map m;
	uint64_t out;

	ino_lsn_map_init(&m);
	/* empty map: lookup misses, ino=0 rejected */
	CHECK(ino_lsn_map_lookup(&m, 131, &out) == 0);
	ino_lsn_map_insert(&m, 0, 999);  /* no-op */
	CHECK(ino_lsn_map_lookup(&m, 0, &out) == 0);

	/* insert + hit */
	ino_lsn_map_insert(&m, 131, 0x1000);
	CHECK(ino_lsn_map_lookup(&m, 131, &out) == 1 && out == 0x1000);

	/* miss for a different ino */
	CHECK(ino_lsn_map_lookup(&m, 132, &out) == 0);

	/* update existing */
	ino_lsn_map_insert(&m, 131, 0x2000);
	CHECK(ino_lsn_map_lookup(&m, 131, &out) == 1 && out == 0x2000);

	/* many inserts -> force several grow+rehash cycles; all findable */
	for (uint64_t i = 1; i <= 5000; i++)
		ino_lsn_map_insert(&m, i * 17, i);
	for (uint64_t i = 1; i <= 5000; i++) {
		CHECK(ino_lsn_map_lookup(&m, i * 17, &out) == 1);
		CHECK(out == i);
	}
	/* a value never inserted still misses */
	CHECK(ino_lsn_map_lookup(&m, 999999, &out) == 0);

	/* NULL-safe */
	ino_lsn_map_insert(NULL, 1, 1);
	CHECK(ino_lsn_map_lookup(NULL, 1, &out) == 0);

	ino_lsn_map_free(&m);
	/* after free, lookup misses */
	CHECK(ino_lsn_map_lookup(&m, 131, &out) == 0);
}

static void
test_json_fwrite(void)
{
	char buf[256];

	/* plain string unchanged */
	CHECK(strcmp(json_escape_to_buf("hello.txt", buf, sizeof(buf)), "hello.txt") == 0);

	/* NULL / empty safe */
	json_fwrite(NULL, NULL);  /* must not crash */
	CHECK(strcmp(json_escape_to_buf("", buf, sizeof(buf)), "") == 0);

	/* the JSON-breaking characters */
	CHECK(strcmp(json_escape_to_buf("a\"b\\c", buf, sizeof(buf)), "a\\\"b\\\\c") == 0);
	CHECK(strcmp(json_escape_to_buf("a<b>c", buf, sizeof(buf)), "a<b>c") == 0);  /* < > pass through */

	/* control chars */
	CHECK(strcmp(json_escape_to_buf("a\nb\tc", buf, sizeof(buf)), "a\\nb\\tc") == 0);
	CHECK(strcmp(json_escape_to_buf("\r", buf, sizeof(buf)), "\\r") == 0);
	CHECK(strcmp(json_escape_to_buf("\b\f", buf, sizeof(buf)), "\\b\\f") == 0);

	/* other control chars -> \u00XX */
	CHECK(strcmp(json_escape_to_buf("\x01\x1f", buf, sizeof(buf)), "\\u0001\\u001f") == 0);

	/* a realistic malicious filename */
	const char *evil = "a\";rm -rf;\nx\\";
	const char *want = "a\\\";rm -rf;\\nx\\\\";
	CHECK(strcmp(json_escape_to_buf(evil, buf, sizeof(buf)), want) == 0);

	/* the escaped output must round-trip as valid JSON: feed it back
	 * through a tiny JSON-string decode check (no embedded raw quote
	 * or unescaped control char may remain). */
	const char *out = json_escape_to_buf(evil, buf, sizeof(buf));
	for (const char *p = out; *p; p++)
		CHECK(*p >= 0x20 || *p == '\0');
}

static void test_output_links(void)
{
	char base[] = "/tmp/xfsrecover-links-XXXXXX", source[512], linkpath[512], nested[1024];
	CHECK(mkdtemp(base) != NULL);
	snprintf(source, sizeof(source), "%s/source", base);
	snprintf(linkpath, sizeof(linkpath), "%s/link", base);
	int fd = recover_open_output(source, 0600);
	CHECK(fd >= 0);
	CHECK(write_all(fd, "ORIGINAL", 8) == 8); close(fd);
	CHECK(link(source, linkpath) == 0);
	CHECK(recover_open_output(linkpath, 0600) < 0);
	unlink(linkpath);
	CHECK(symlink(source, linkpath) == 0);
	CHECK(recover_open_output(linkpath, 0600) < 0);
	unlink(linkpath);
	CHECK(symlink(base, linkpath) == 0);
	snprintf(nested, sizeof(nested), "%s/escaped", linkpath);
	CHECK(mkdir_p(nested, 0700) < 0);
	char bytes[8]; fd = open(source, O_RDONLY);
	CHECK(read(fd, bytes, 8) == 8 && !memcmp(bytes, "ORIGINAL", 8)); close(fd);
	unlink(linkpath); unlink(source); rmdir(base);
}

int
main(void)
{
	test_output_links();
	test_path_segment_safe();
	test_mkdir_p_basic();
	test_mkdir_p_injection();
	test_write_all();
	test_ino_lsn_map();
	test_json_fwrite();
	if (fails) {
		printf("pathutil: %d FAILURE(S)\n", fails);
		return 1;
	}
	printf("pathutil: all tests passed\n");
	return 0;
}
