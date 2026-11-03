xfsrecover_sources = files(
    'init.c',
    'recover_scan.c',
    'recover_inode.c',
    'recover_data.c',
    'recover_bmbt.c',
    'recover_correlate.c',
    'recover_dir.c',
    'recover_rmap.c',
    'recover_journal.c',
    'recover_carve.c',
    'recover_attr.c',
    'recover_refcount.c',
    'recover_repair.c',
    'recover_physscan.c',
    'recover_segscan.c',
    'recover_util.c',
    'recover_pathutil.c',
    'recover_space.c',
    'recover_evidence.c',
    'recover_prevfs.c',
)

xfsrecover = executable('xfsrecover',
  xfsrecover_sources,
  c_args : ['-DDEBUG'],
  dependencies : [
    libxlog_dep,         # transitively brings libxfs + libfrog
    libuuid_dep,
    libblkid_dep,        # foreign-filesystem signatures (init.c)
    librt_dep,
    libpthread_dep,
  ],
  include_directories : include_directories('.'),
  install     : true,
  install_dir : get_option('sbindir'))
