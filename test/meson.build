# ─────────────────────────────────────────────────────────────────
#   Unit tests for pure helpers (recover_util.c, …)
#
# These executables are compiled with the project-wide coverage flags
# (-Db_coverage=true → -fprofile-arcs -ftest-coverage) so gcovr attributes
# coverage of the helpers to `meson test`.  They link no libxfs runtime —
# the helpers under test touch only on-disk structs and CPU-endian macros.
# ─────────────────────────────────────────────────────────────────

common_test_inc = include_directories('..', '../include', '../libxfs', '../db')

test_recover_util = executable('test_recover_util',
  ['test_recover_util.c', '../db/recover_util.c'],
  include_directories : common_test_inc,
  install            : false)

test('recover_util', test_recover_util)

# B1: shell-free path helpers (mkdir_p, path_segment_safe).  libc-only —
# links recover_pathutil.c directly.  Includes the deterministic
# command-injection proof (metachar directory name, no /tmp/PWNED_B1).
test_pathutil = executable('test_pathutil',
  ['test_pathutil.c', '../db/recover_pathutil.c'],
  include_directories : common_test_inc,
  install            : false)

test('pathutil', test_pathutil)

# test_btree_addr uses xfs_rmapbt_maxrecs() (a libxfs function) and the
# XFS_RMAP_PTR_ADDR macro, so it links libxfs.
test_btree_addr = executable('test_btree_addr',
  ['test_btree_addr.c'],
  include_directories : common_test_inc,
  dependencies        : [libxfs_dep],
  install             : false)

test('btree_addr', test_btree_addr)
