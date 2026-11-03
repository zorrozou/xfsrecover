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
  ['test_btree_addr.c', '../db/recover_util.c'],
  include_directories : common_test_inc,
  dependencies        : [libxfs_dep],
  install             : false)

test('btree_addr', test_btree_addr)

test_recover_data = executable('test_recover_data',
  ['test_recover_data.c', '../db/recover_data.c',
   '../db/recover_util.c', '../db/recover_pathutil.c'],
  include_directories : common_test_inc,
  install : false)
test('recover_data', test_recover_data)

test_journal = executable('test_journal',
  ['test_journal.c', '../db/recover_util.c', '../db/recover_pathutil.c'],
  include_directories : common_test_inc,
  dependencies : [libxfs_dep],
  install : false)
test('journal', test_journal)

test_metadata = executable('test_metadata',
  ['test_metadata.c', '../db/recover_dir.c', '../db/recover_attr.c',
   '../db/recover_util.c', '../db/recover_pathutil.c'],
  include_directories : common_test_inc,
  dependencies : [libxfs_dep],
  install : false)
test('metadata', test_metadata)

test_space = executable('test_space',
  ['test_space.c', '../db/recover_space.c'],
  include_directories : common_test_inc,
  install : false)
test('space', test_space)

# Fault-injection build of the full tool: the db/ sources are compiled with
# fault_inject.h force-included, so XFSR_FAULT can make the Nth malloc,
# pread, write, rename, ... fail.  Used by testfw/coverage tests to exercise
# error paths; never installed.
xfsrecover_fi = executable('xfsrecover-fi',
  [xfsrecover_sources, 'fault_inject.c'],
  c_args : ['-DDEBUG', '-include', meson.current_source_dir() / 'fault_inject.h'],
  dependencies : [libxlog_dep, libuuid_dep, libblkid_dep, librt_dep, libpthread_dep],
  include_directories : include_directories('../db'),
  install : false)
