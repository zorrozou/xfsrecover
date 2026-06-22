/*
 * Copyright (c) Tencent, Inc.
 * All Rights Reserved.
 * Create add Edit by zorrozou 2020/03/30.
 */

#define _LARGEFILE_SOURCE
#define _LARGEFILE64_SOURCE
#define _FILE_OFFSET_BITS 64

#include "libxfs.h"
#include "libxlog.h"
#include <signal.h>
#include "init.h"
#include "recover.h"

#define RECOVER_DIR "./RECOVER"

/*
 * Module globals.  Kept to the minimum required by main() and by
 * symbols externally referenced through init.h (mp, x, cur_agno,
 * fsdevice, blkbb, exitcode, expert_mode) and by the AG cursor in
 * db/agf.c / db/agi.c (cur_agno).
 *
 * Historical dead globals (cmdline/ncmdline/recover_fd/dinode/offset)
 * and the unused st_extent typedef were removed in refactor R1.2 — they
 * were only referenced by the disk_traverse / btree_block_travel /
 * inode_extent_tree_travel / recover_block_to_file / xfs_get_block /
 * is_inode_used / select_child / bmap_one_extent dead bodies, which
 * were also removed.
 */
char			*fsdevice;
int			blkbb;
int			exitcode;
int			expert_mode;
static int		force;
static struct xfs_mount	xmount;
struct xfs_mount	*mp;
static struct xlog	xlog;
extern libxfs_init_t	x;
xfs_agnumber_t		cur_agno = NULLAGNUMBER;


int main(int argc, char **argv)
{
        struct xfs_buf  *bp;
        struct xfs_sb   *sbp;
        unsigned int    agcount;
		int retval;
		int extra_flags = 0;
		int argi;
		const char *output_dir_arg = NULL;
		const char *rtdev_arg = NULL;
		uint64_t max_mib = 0;

	/* M8/F6 — argv handling.  Long-form help / version are recognized
	 * even with no positional device argument. */
	if (argc < 2 ||
	    !strcmp(argv[1], "-h") || !strcmp(argv[1], "--help")) {
		fprintf(stderr,
			"xfsrecover — XFS data recovery tool\n"
			"\n"
			"Usage:\n"
			"  xfsrecover [options] <device>\n"
			"\n"
			"Options:\n"
			"  -r           scan freed inode slots (higher recall on dirty FS)\n"
			"  -s           strict dinode verification (uuid+ino self-id)\n"
			"  -q           quieter (suppress per-block VERBOSE)\n"
			"  -J           skip journal scan (Pass 5)\n"
			"  -R           skip journal-replay (use stale on-disk inode fields)\n"
			"  -P           skip full-device dinode magic scan (Pass 7 / G2)\n"
			"  -X           skip continuous-segment aggregation scan (Pass 8 / G4)\n"
			"  -o <dir>     output directory (default: ./RECOVER)\n"
			"  -M <MiB>     cap recovered output to <MiB> mebibytes (default: unlimited)\n"
			"  -T <rtdev>   realtime device path (to recover realtime inodes' extents)\n"
			"  -N           do not read/write .checkpoint (no resume)\n"
			"  -h, --help   show this help and exit\n"
			"  -V, --version show version and exit\n"
			"\n"
			"Output layout:\n"
			"  <output>/files/         recovered file data (C1, C2, C6)\n"
			"  <output>/symlinks/      recovered symlink targets (C7)\n"
			"  <output>/xattr/         recovered xattr entries (C7)\n"
			"  <output>/cow_blocks/    CoW staging extents (E3)\n"
			"  <output>/tree/          synthesized path tree (M4)\n"
			"  <output>/manifest.json  unified recovery manifest\n"
			"  <output>/.checkpoint    per-pass progress (M8)\n");
		exit(argc < 2 ? 1 : 0);
	}
	if (!strcmp(argv[1], "-V") || !strcmp(argv[1], "--version")) {
		fprintf(stderr, "xfsrecover (M8) — built on top of xfsprogs db\n");
		exit(0);
	}

	/* Parse leading options.  Last positional arg is device.
	 * We allow argi to scan through argv[1..argc-1]; the last
	 * non-option arg (or argv[argc-1]) is the device. */
	for (argi = 1; argi < argc; argi++) {
		const char *a = argv[argi];
		if (a[0] != '-') break;  /* hit the device positional */
		if (!strcmp(a, "-r")) extra_flags |= RECOV_FLAG_SCAN_FREED;
		else if (!strcmp(a, "-F")) force = 1;
		else if (!strcmp(a, "-s")) extra_flags |= RECOV_FLAG_STRICT_VERIFY;
		else if (!strcmp(a, "-J")) extra_flags |= RECOV_FLAG_NO_JOURNAL;
		else if (!strcmp(a, "-R")) extra_flags |= RECOV_FLAG_NO_REPLAY;
		else if (!strcmp(a, "-P")) extra_flags |= RECOV_FLAG_NO_PHYSSCAN;
		else if (!strcmp(a, "-X")) extra_flags |= RECOV_FLAG_NO_SEGSCAN;
		else if (!strcmp(a, "-N")) extra_flags |= RECOV_FLAG_NO_CHECKPOINT;
		else if (!strcmp(a, "-q")) extra_flags |= 0x10000;  /* quiet sentinel */
		else if (!strcmp(a, "-o")) {
			if (argi + 1 >= argc) {
				fprintf(stderr, "-o requires an argument\n");
				exit(2);
			}
			output_dir_arg = argv[++argi];
		}
		else if (!strcmp(a, "-M")) {
			if (argi + 1 >= argc) {
				fprintf(stderr, "-M requires an argument (MiB)\n");
				exit(2);
			}
			max_mib = strtoull(argv[++argi], NULL, 10);
			if (max_mib == 0) {
				fprintf(stderr, "-M: invalid size (must be > 0 MiB)\n");
				exit(2);
			}
		}
		else if (!strcmp(a, "-T")) {
			if (argi + 1 >= argc) {
				fprintf(stderr, "-T requires an argument (rt device)\n");
				exit(2);
			}
			rtdev_arg = argv[++argi];
		}
		else { fprintf(stderr, "unknown option %s — try -h\n", a); exit(2); }
	}

	if (argi >= argc) {
		fprintf(stderr, "missing device argument — try -h\n");
		exit(2);
	}

        fsdevice = argv[argi];
        if (!x.disfile)
                x.volname = fsdevice;
        else
                x.dname = fsdevice;

        x.bcache_flags = CACHE_MISCOMPARE_PURGE;
        if (!libxfs_init(&x)) {
                fputs(_("\nfatal error -- couldn't initialize XFS library\n"),
                        stderr);
                exit(1);
        }
         /*
          * Read the superblock, but don't validate it - we are a diagnostic
          * tool and so need to be able to mount busted filesystems.
          */
        memset(&xmount, 0, sizeof(struct xfs_mount));
        libxfs_buftarg_init(&xmount, x.ddev, x.logdev, x.rtdev);
        bp = libxfs_readbuf(xmount.m_ddev_targp, XFS_SB_DADDR,
                            1 << (XFS_MAX_SECTORSIZE_LOG - BBSHIFT), 0, NULL);

        if (!bp || bp->b_error) {
                fprintf(stderr, _("%s: %s is invalid (cannot read first 512 "
                        "bytes)\n"), progname, fsdevice);
                exit(1);
        }

       /* copy SB from buffer to in-core, converting architecture as we go */
        libxfs_sb_from_disk(&xmount.m_sb, XFS_BUF_TO_SBP(bp));
        libxfs_putbuf(bp);
        libxfs_purgebuf(bp);

        sbp = &xmount.m_sb;
        if (sbp->sb_magicnum != XFS_SB_MAGIC) {
                fprintf(stderr, _("%s: %s is not a valid XFS filesystem (unexpected SB magic number 0x%08x)\n"),
                        progname, fsdevice, sbp->sb_magicnum);
                if (!force) {
                        fprintf(stderr, _("Use -F to force a read attempt.\n"));
                        exit(EXIT_FAILURE);
                }
        }

        agcount = sbp->sb_agcount;
        mp = libxfs_mount(&xmount, sbp, x.ddev, x.logdev, x.rtdev,
                          LIBXFS_MOUNT_DEBUGGER);
        if (!mp) {
                fprintf(stderr,
                        _("%s: device %s unusable (not an XFS filesystem?)\n"),
                        progname, fsdevice);
                exit(1);
        }
        mp->m_log = &xlog;
        blkbb = 1 << mp->m_blkbb_log;

       /* Did we limit a broken agcount in libxfs_mount? */
        if (sbp->sb_agcount != agcount)
                exitcode = 1;

        /*
 *          * xfs_check needs corrected incore superblock values
 *                   */
        if (sbp->sb_rootino != NULLFSINO &&
            xfs_sb_version_haslazysbcount(&mp->m_sb)) {
                int error = -libxfs_initialize_perag_data(mp, sbp->sb_agcount);
                if (error) {
                        fprintf(stderr,
        _("%s: cannot init perag data (%d). Continuing anyway.\n"),
                                progname, error);
                }
        }

        /*
         * R1.3 — Removed call to type_set_tab_crc()/type_set_tab_spcrc().
         *
         * Those helpers (in db/type.c) only swap the global `typtab`
         * cursor used by the original interactive xfs_db commands
         * (db/agi.c, db/agf.c, db/agfl.c, db/block.c, ...).  xfsrecover
         * never enters the command loop and recover_*.c never touches
         * `typtab`, so the call was a no-op for our recovery path and
         * was the *only* reason db/type.c was being linked in (which
         * in turn dragged in all 49 db/<topic>.c modules transitively).
         *
         * Verified by post-link `nm -u init.o recover_*.o`: after this
         * removal, our objects have zero undefined references against
         * any non-recover db/ symbol — only libxfs/libxlog/libfrog/libc.
         */

	printf("agcount: %u\n", agcount);
	printf("agblocks: %u\n", sbp->sb_agblocks);
	printf("isize: %u\n", sbp->sb_inodesize);
	printf("bsize: %u\n", sbp->sb_blocksize);
	printf("rootinode: %lu\n", sbp->sb_rootino);
	printf("inopblock: %u\n", sbp->sb_inopblock);
	printf("sb_icount: %lu\n", sbp->sb_icount);

	/* ─── Phase 1: New recovery engine ─── */
	{
		recovery_context_t rctx;

		memset(&rctx, 0, sizeof(rctx));
		rctx.mp = mp;
		rctx.device_path = fsdevice;
		rctx.output_dir = output_dir_arg ? (char *)output_dir_arg : RECOVER_DIR;
		rctx.max_output_bytes = max_mib * 1024ULL * 1024ULL;  /* B5 */
		rctx.flags = RECOV_FLAG_VERBOSE | extra_flags;
		if (extra_flags & 0x10000)
			rctx.flags &= ~RECOV_FLAG_VERBOSE;
		rctx.device_fd = open(fsdevice, O_RDONLY);
		if (rctx.device_fd < 0) {
			perror("open(device)");
			exit(1);
		}
		/* D4: realtime device (-T) for recovering rt inodes' extents. */
		rctx.rtdev_fd = -1;
		if (rtdev_arg) {
			rctx.rtdev_fd = open(rtdev_arg, O_RDONLY);
			if (rctx.rtdev_fd < 0) {
				perror("open(rtdev)");
				exit(1);
			}
		}

		if (xfs_sb_version_hasrmapbt(&mp->m_sb))
			rctx.flags |= RECOV_FLAG_HAS_RMAPBT;

		retval = run_recovery(&rctx);

		close(rctx.device_fd);
		if (rctx.rtdev_fd >= 0)
			close(rctx.rtdev_fd);
		free(rctx.ag_info);
		ino_lsn_map_free(&rctx.disk_lsn);
	}

	exit(retval ? 1 : 0);
}

/*
 * R1.3 — Stub for libxlog's external reference.
 *
 * `libxlog.a` (xlog_recover_commit_trans, in xfs_log_recover.c) declares
 * but never actually calls `xlog_recover_do_trans` — the recovery code
 * path it lives on is gated off in our usage.  The original db/sb.c
 * provided a 3-line `return 0;` stub; we inline it here so dropping
 * sb.c (and the other 48 db/<topic>.c modules) from CFILES leaves a
 * clean link.
 *
 * If a future libxlog upgrade actually calls this, we'll need to provide
 * a real implementation — but as of xfsprogs 6.10 it's a phantom hook.
 */
int xlog_recover_do_trans(struct xlog *log, xlog_recover_t *t, int p)
{
	(void)log; (void)t; (void)p;
	return 0;
}
