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
#include "command.h"
#include "init.h"
#include "input.h"
#include "io.h"
#include "init.h"
#include "sig.h"
#include "output.h"
#include "malloc.h"
#include "type.h"
#include "bmap.h"
#include "recover.h"

#define RECOVER_DIR "./RECOVER"

static char		**cmdline;
static int		ncmdline;
char			*fsdevice;
static int recover_fd, device_fd;
int			blkbb;
int			exitcode;
int			expert_mode;
static int		force;
static struct xfs_mount	xmount;
struct xfs_mount	*mp;
static struct xlog	xlog;
extern libxfs_init_t	x;
xfs_agnumber_t		cur_agno = NULLAGNUMBER;
xfs_dinode_t *dinode;
struct xfs_sb   *sbp;
ssize_t offset;
typedef struct st_extent {
	uint32_t state:1;
	uint64_t startoff:54;
	uint64_t startblock:52;
	uint32_t blockcount:21;
} st_extent_t;

static xfs_fsblock_t
select_child(
        xfs_fileoff_t   off,
        xfs_bmbt_key_t  *kp,
        xfs_bmbt_ptr_t  *pp,
        int             nrecs)
{
        int             i;

        for (i = 0; i < nrecs; i++) {
                if (be64_to_cpu(kp[i].br_startoff) == off)
                        return be64_to_cpu(pp[i]);
                if (be64_to_cpu(kp[i].br_startoff) > off) {
                        if (i == 0)
                                return be64_to_cpu(pp[i]);
                        else
                                return be64_to_cpu(pp[i - 1]);
                }
        }
        return be64_to_cpu(pp[nrecs - 1]);
}

static int
bmap_one_extent(
        xfs_bmbt_rec_t          *ep,
        xfs_fileoff_t           *offp,
        xfs_fileoff_t           eoff,
        int                     *idxp,
        bmap_ext_t              *bep)
{
        xfs_filblks_t           c;
        xfs_fileoff_t           curoffset;
        int                     f;
        int                     idx;
        xfs_fileoff_t           o;
        xfs_fsblock_t           s;

        convert_extent(ep, &o, &s, &c, &f);
        curoffset = *offp;
        idx = *idxp;
        if (o + c <= curoffset)
                return 1;
        if (o > eoff)
                return 0;
        if (o < curoffset) {
                c -= curoffset - o;
                s += curoffset - o;
                o = curoffset;
        }
        if (o + c - 1 > eoff)
                c -= (o + c - 1) - eoff;
        bep[idx].startoff = o;
        bep[idx].startblock = s;
        bep[idx].blockcount = c;
        bep[idx].flag = f;
        *idxp = idx + 1;
        *offp = o + c;
        return 1;
}

static int recover_block_to_file(int devfd, int inofd, __u64 block, __u64 len, __u64 start)
{
    off_t offset_dev, offset_ino, offset;
    ssize_t size, ret;
    char buf[sbp->sb_blocksize];
    int i;

    offset_dev = lseek(devfd, start * sbp->sb_blocksize, SEEK_SET);
    if (offset_dev < 0) {
        perror("lseek(devfd)");
        return 0;
    }

    offset_ino = lseek(inofd, block * sbp->sb_blocksize, SEEK_SET);
    if (offset_ino < 0) {
        perror("lseek(inofd)");
        return 0;
    }

    for (i=0;i<len;i++) {
        offset = 0;
        size = 0;
        while (offset < sbp->sb_blocksize) {
            size = read(devfd, buf + offset, sbp->sb_blocksize - offset);
            if (size < 0) {
                lseek(devfd, offset_dev + sbp->sb_blocksize, SEEK_SET);
                perror("read(dev_fd)");
                continue;
            }
            offset += size;
        }
        //printf("before write offset: %llu\n", offset);
        //printf("before write size: %llu\n", size);
        while (offset != 0) {
            ret = write(inofd, buf + (sbp->sb_blocksize - offset), offset);
            if (ret < 0) {
                lseek(inofd, offset_ino + sbp->sb_blocksize, SEEK_SET);
                perror("write(inofd)");
                continue;
            }
            offset -= ret;
        //printf("ret: %llu\n", ret);
        }
        //printf("after write offset: %llu\n", offset);
        //printf("after write size: %llu\n", size);
	}

    offset_dev = lseek(devfd, 0, SEEK_SET);
    if (offset_dev < 0) {
        perror("lseek(devfd)");
        return 0;
    }

    offset_ino = lseek(inofd, 0, SEEK_SET);
    if (offset_ino < 0) {
        perror("lseek(inofd)");
        return 0;
    }
    return 1;
}

static char *xfs_get_block(xfs_filblks_t blknum, uint32_t bsize)
{
	char *buf;
	ssize_t size;
	int fd;
	off_t offset;

	fd = libxfs_device_to_fd(mp->m_ddev_targp->dev);

	buf = malloc(bsize);
	if (buf == NULL) {
		fprintf(stderr, "xfs_get_block: malloc() error!\n");
		return NULL;
	}

	offset = lseek(fd, blknum * bsize ,SEEK_SET);
	if (offset  < 0) {
		perror("xfs_get_block: lseek()");
		return NULL;
	}

	size =  read(fd, buf, bsize);
	if (size < 0) {
		perror("xfs_get_block: read()");
		return NULL;
	}

	return buf;
}


static int is_inode_used(xfs_dinode_t *dinode)
{
	if (dinode->di_atime.t_sec == 0 || 
			dinode->di_atime.t_nsec == 0 ) { 
		//	dinode->di_nlink > 0) {
		return 1;
	}
	return 0;
}

static int btree_block_travel(struct xfs_btree_block *block)
{
	int count, state, num, retval, i,j;
	char *buf;
	xfs_bmbt_rec_t *rec;
	xfs_fileoff_t startoff;
	xfs_fsblock_t startblock;
	xfs_filblks_t blknum;
	xfs_filblks_t blockcount;
    xfs_bmbt_ptr_t *pp;

	if (be32_to_cpu(block->bb_magic) != XFS_BMAP_CRC_MAGIC) {
		printf("block->bb_magic: %x, block not a bmap!\n", be32_to_cpu(block->bb_magic));
		return 0;
    }

	if (be16_to_cpu(block->bb_level) == 0) {
		/* leaf */
		num = be16_to_cpu(block->bb_numrecs);
		printf("block->bb_numrecs: %d\n", num);
		/*
		buf = block;
		for (i=1; i <= 4096;i++) {
			printf("%.2x ", buf[i-1]);
			if (i % 16 == 0) {
				printf("\n");
			}
		}
		*/
		rec = (xfs_bmbt_rec_t *)((struct xfs_btree_block *)block + 1);
		for (count = 0;count < num;count++) {
			convert_extent(rec+count, &startoff, &startblock, &blockcount, &state);

			/*
			printf("rec l0: %16llx\t", (rec+count)->l0);
			printf("rec l1: %16llx\n", (rec+count)->l1);
			printf("addr rec: %p\n", rec+count);
			*/

			printf("%lu %lu %lu\n", startoff, startblock, blockcount);
			retval = recover_block_to_file(device_fd, recover_fd, startoff, blockcount, startblock);
			if (!retval) {
				fprintf(stderr, "recover_block_to_file(btree_block_travel)\n");
				return 0;
			}
		}
	} else if (be16_to_cpu(block->bb_level) > 0 &&
			be16_to_cpu(block->bb_level) <= 5) {
		/* middle */
		pp = XFS_BMBT_PTR_ADDR(mp, block, 1, mp->m_bmap_dmxr[0]);
		for (count = 0;count < be16_to_cpu(block->bb_numrecs);count++) {
			blknum = cpu_to_be64(*pp+count);
            printf("blknum: %lu\n", blknum);
			buf = xfs_get_block(blknum, sbp->sb_blocksize);
			if (buf == NULL) {
				return 0;
			}
			btree_block_travel((struct xfs_btree_block *)buf);
			free(buf);
		}
	} else {
		/* do nothing! */
	}

	return 1;
}

static int inode_extent_tree_travel(xfs_bmdr_block_t *rblock, int iflag)
{
	int state, fsize, i, retval;
	char *buf;
	xfs_fileoff_t startoff;
	xfs_fsblock_t startblock;
	xfs_filblks_t blockcount, blknum;
	xfs_fileoff_t lastoff;
	xfs_bmbt_rec_t *rec;
	xfs_bmbt_ptr_t          *pp;
	xfs_buf_t  *bp;


	if (rblock == NULL) {
		return 0;
	}

	if (cpu_to_be16(rblock->bb_level) == 0) {
		/* extent fmt or leaf */
		if (iflag == 1) {
			/* extent */
			rec = (xfs_bmbt_rec_t *)rblock;
		} else {
			/* leaf */
			rec = (xfs_bmbt_rec_t *)(rblock + 1);
		}
		convert_extent(rec, &startoff, &startblock, &blockcount, &state);
		lastoff = startoff;
		while (1) {
			//printf("lastoff: %lu\n", lastoff);
			convert_extent(rec, &startoff, &startblock, &blockcount, &state);
			// if (startoff != lastoff || blockcount == 0) {
			// xfs文件系统bug，在第三extent到第四extent之间会出现一个block的空洞
			// 所以此处不能判断 startoff != lastoff
			if (blockcount == 0) {
				break;
			}
			/*
			   printf("rec l0: %16llx\t", rec->l0);
			//printf("rec l1: %16llx\n", rec->l1);
			*/
			lastoff = startoff + blockcount;
			startblock = XFS_FSB_TO_DADDR(mp, startblock)*512/sbp->sb_blocksize;
			printf("startoff:%lu startblock:%lu blockcount:%lu ag:%lu\n", startoff, startblock, blockcount, offset/sbp->sb_agblocks);
			retval = recover_block_to_file(device_fd, recover_fd, startoff, blockcount, startblock);
			if (!retval) {
				fprintf(stderr, "recover_block_to_file(inode_extent_tree_travel)\n");
				return 0;
			}
			rec++;
		}
	} else {
		/* btree fmt: root */
		if (cpu_to_be16(rblock->bb_level) > 0 && cpu_to_be16(rblock->bb_numrecs) < 10) {
			/* root */
			bp = malloc(sizeof(xfs_buf_t));
			fsize = XFS_DFORK_SIZE(dinode, mp, XFS_DATA_FORK);
			if (fsize > sbp->sb_inodesize) {
				return 0;
			}
			printf("root inode fsize: %u\n", fsize);
			printf("bb_numrecs: %u\n", cpu_to_be16(rblock->bb_numrecs));
			pp = XFS_BMDR_PTR_ADDR(rblock, 1, libxfs_bmdr_maxrecs(fsize, 0));
			for (i=0;i<cpu_to_be16(rblock->bb_numrecs);i++) {
				blknum = cpu_to_be64(*pp+i);
				printf("blknum: %lu\n", blknum);
				buf = xfs_get_block(blknum, sbp->sb_blocksize);
				if (buf == NULL) {
					fprintf(stderr, "inode_extent_tree_travel: btree_block_travel() error!\n");
					return 0;
				}
				btree_block_travel((struct xfs_btree_block *)buf);
				/*
				libxfs_readbufr(mp->m_ddev_targp, blknum, bp, sbp->sb_blocksize, 0);
				inode_extent_tree_travel(bp->b_addr, 0);
				*/
				free(buf);
			}
			free(bp);
		} else {
			/* do nothing! */
		}
	}

	return 1;
}

static int disk_traverse(char *device, uint32_t bsize, uint16_t isize, uint16_t ipblock)
{
	int i, fd;
	char buf[bsize];
	ssize_t size;
	xfs_bmdr_block_t *rblock;
	char filename[BUFSIZ];

	fd = open(device, O_RDONLY|O_LARGEFILE);
	if (fd < 0) {
		perror("open(device)");
		return 0;
	}

	offset = -1;
	while ((size = read(fd, buf, bsize)) == bsize) {
		offset++;
		dinode = (xfs_dinode_t *)buf;
		if (cpu_to_be16(dinode->di_magic) != XFS_DINODE_MAGIC) {
			continue;
		}
		for (i=0;i<ipblock;i++) {
			dinode = (xfs_dinode_t *)&buf[isize * i];
			if (cpu_to_be16(dinode->di_magic) != XFS_DINODE_MAGIC) {
				continue;
			}
			if (is_inode_used(dinode)) {
				continue;
			}
			//printf("magic: %d\n", dinode->di_magic);
			printf("inode offset: %lu:%d\n", offset, i);

			snprintf(filename, BUFSIZ, "%s/%lu_%d_file", RECOVER_DIR, offset, i);

			recover_fd = open(filename, O_CREAT|O_WRONLY|O_TRUNC|O_LARGEFILE, 0644);
			if (recover_fd < 0) {
				perror("open(inode)");
				continue;
			}
			rblock = (xfs_bmdr_block_t *)XFS_DFORK_PTR(dinode, XFS_DATA_FORK);
			//printf("rblock addr - inode addr: %lu\n", (uint64_t)rblock - (uint64_t)dinode);
			inode_extent_tree_travel(rblock, 1);
			close(recover_fd);
		}
	}

	if (size != bsize && size != 0) {
		fprintf(stderr, "read(): read device error!\n");
		close(fd);
		return 0;
	}

	close(fd);
	return 1;
}

int main(int argc, char **argv)
{
        struct xfs_buf  *bp;
        unsigned int    agcount;
		int retval;
		int extra_flags = 0;
		int argi;
		const char *output_dir_arg = NULL;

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

        if (xfs_sb_version_hassparseinodes(&mp->m_sb))
                type_set_tab_spcrc();
        else if (xfs_sb_version_hascrc(&mp->m_sb))
                type_set_tab_crc();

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
		rctx.flags = RECOV_FLAG_VERBOSE | extra_flags;
		if (extra_flags & 0x10000)
			rctx.flags &= ~RECOV_FLAG_VERBOSE;
		rctx.device_fd = open(fsdevice, O_RDONLY);
		if (rctx.device_fd < 0) {
			perror("open(device)");
			exit(1);
		}

		if (xfs_sb_version_hasrmapbt(&mp->m_sb))
			rctx.flags |= RECOV_FLAG_HAS_RMAPBT;

		retval = run_recovery(&rctx);

		close(rctx.device_fd);
		free(rctx.ag_info);
	}

	exit(retval ? 1 : 0);
}
