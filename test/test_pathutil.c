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

int
main(void)
{
	test_path_segment_safe();
	test_mkdir_p_basic();
	test_mkdir_p_injection();
	if (fails) {
		printf("pathutil: %d FAILURE(S)\n", fails);
		return 1;
	}
	printf("pathutil: all tests passed\n");
	return 0;
}
