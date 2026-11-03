#!/bin/bash
# Coverage run: build with gcov, run unit tests + regression (incl. the
# fault matrix) against the instrumented binaries, report db/ coverage.
#
#   bash testfw/coverage.sh [milestones...]     (default: all)
set -eu
REPO=$(cd "$(dirname "$0")/.." && pwd)
BUILD=${BUILD:-$REPO/build-cov}
cd "$REPO"
[ -d "$BUILD" ] || meson setup "$BUILD" -Db_coverage=true >/dev/null
meson compile -C "$BUILD" | tail -30; [ "${PIPESTATUS[0]}" = 0 ]
find "$BUILD" -name '*.gcda' -exec sudo rm -f {} +
# Create every .gcda as the invoking user first: later runs as root can
# still update them, and runs without sudo are not lost to EACCES.
"$BUILD/db/xfsrecover" -V >/dev/null 2>&1 || true
"$BUILD/test/xfsrecover-fi" -V >/dev/null 2>&1 || true
meson test -C "$BUILD" --print-errorlogs
MS=("$@"); [ ${#MS[@]} -gt 0 ] || MS=(M0 M1 M2 M3 M4 M5 M6 M7 M8 M9 M11 F1)
BUILD_DIR=$BUILD TOOL_FI=$BUILD/test/xfsrecover-fi SIZE_MB=${SIZE_MB:-2048} \
	WORK_LOCAL=${WORK_LOCAL:-/tmp/cov-reg} bash testfw/local-run.sh "${MS[@]}" || true
sudo chown -R "$USER" "$BUILD"
gcovr -r "$REPO" --filter "$REPO/db/" --gcov-ignore-parse-errors=all "$BUILD" \
	--txt "$BUILD/coverage.txt" --json-summary "$BUILD/coverage.json" --print-summary
