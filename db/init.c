// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2000-2002,2005 Silicon Graphics, Inc.
 * All Rights Reserved.
 */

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

static char		**cmdline;
static int		ncmdline;
char			*fsdevice;
int			blkbb;
int			exitcode;
int			expert_mode;
static int		force;
static struct xfs_mount	xmount;
struct xfs_mount	*mp;
static struct xlog	xlog;
libxfs_init_t		x;
xfs_agnumber_t		cur_agno = NULLAGNUMBER;
xfs_dinode_t *dinode;
	struct xfs_sb   *sbp;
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


static int is_inode_used(xfs_dinode_t *dinode)
{
	if (dinode->di_atime.t_sec == 0 && dinode->di_atime.t_nsec == 0) {
		return 0;
	}
	return 1;
}

static int inode_extent_tree_travel(xfs_bmdr_block_t *rblock, int iflag)
{
	int i, nex;
	int state;
	bbmap_t bbmap;
	xfs_fileoff_t startoff;
	xfs_fsblock_t startblock;
	xfs_filblks_t blockcount, blknum;
	xfs_fileoff_t lastoff;
	char *ptr;
	xfs_bmbt_rec_t *rec;
       struct xfs_btree_block  *block;
        xfs_fsblock_t           bno;
        xfs_fileoff_t           curoffset;
        xfs_dinode_t            *dip;
        xfs_fileoff_t           eoffset;
        xfs_bmbt_rec_t          *ep;
        xfs_dinode_fmt_t        fmt;
        int                     fsize;
        xfs_bmbt_key_t          *kp;
        int                     n;
        xfs_fsblock_t           nextbno;
        int                     nextents;
        xfs_bmbt_ptr_t          *pp;
        typnm_t                 typ;
        xfs_bmbt_rec_t          *xp;
	bmap_ext_t		bep;
xfs_fileoff_t   co;
	xfs_buf_t  *bp;
	

	if (rblock == NULL) {
		return 0;
	}

	if (cpu_to_be16(rblock->bb_level) == 0) {
		/* extent fmt or leaf */
		if (flag = 1) {
			/* extent */
			rec = rblock;
		} else {
			/* leaf */
			rec = rblock + 1;
		}
		convert_extent(rec, &startoff, &startblock, &blockcount, &state);
		lastoff = startoff;
		while (1) {
			//printf("lastoff: %llu\n", lastoff);
			convert_extent(rec, &startoff, &startblock, &blockcount, &state);
			if (startoff != lastoff || blockcount == 0) {
				break;
			}
			/*
			   printf("rec l0: %16llx\t", rec->l0);
			//printf("rec l1: %16llx\n", rec->l1);
			*/
			lastoff = startoff + blockcount;
			printf("br_startoff: %llu\n", startoff);
			printf("br_startblock: %llu\n", startblock);
			printf("br_blockcount: %llu\n", blockcount);
			rec++;
		}
	} else {
		/* btree fmt: root  middle or leaf */
		if (cpu_to_be16(rblock->bb_level) > 0 && cpu_to_be16(rblock->bb_numrecs) < 10) {
			/* root or middle */
			bp = malloc(sizeof(xfs_buf_t));
			fsize = XFS_DFORK_SIZE(dinode, mp, XFS_DATA_FORK);
			if (fsize > sbp->sb_inodesize) {
				return 0;
			}
			printf("fsize: %llu\n", fsize);
			printf("bb_numrecs: %u\n", cpu_to_be16(rblock->bb_numrecs));
			pp = XFS_BMDR_PTR_ADDR(rblock, 1, libxfs_bmdr_maxrecs(fsize, 0));
			for (i=0;i<cpu_to_be16(rblock->bb_numrecs);i++) {
				blknum = cpu_to_be64(*pp+i);
				printf("blknum: %llu\n", blknum);
				libxfs_readbufr(mp->m_ddev_targp, blknum, bp, sbp->sb_blocksize, 0);
				inode_extent_tree_travel(bp->b_addr, 0);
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
	int i, fd, retval;
	char buf[bsize];
	ssize_t size, offset;
	xfs_bmdr_block_t *rblock;

	fd = open(device, O_RDONLY);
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
			if (!is_inode_used(dinode)) {
				continue;
			}
			//printf("magic: %d\n", dinode->di_magic);
			printf("inode offset: %llu:%d\n", offset, i);
			rblock = (xfs_bmdr_block_t *)XFS_DFORK_PTR(dinode, XFS_DATA_FORK);
			//printf("rblock addr - inode addr: %llu\n", (uint64_t)rblock - (uint64_t)dinode);
			inode_extent_tree_travel(rblock, 1);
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
        int             c;

	if (argc != 2) {
		fprintf(stderr, "argument error!\n");
		exit(1);
	}

        fsdevice = argv[1];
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
	printf("isize: %u\n", sbp->sb_inodesize);
	printf("bsize: %u\n", sbp->sb_blocksize);
	printf("rootinode: %u\n", sbp->sb_rootino);
	printf("inopblock: %u\n", sbp->sb_inopblock);
	printf("sb_icount: %u\n", sbp->sb_icount);
	disk_traverse(fsdevice, sbp->sb_blocksize, sbp->sb_inodesize, sbp->sb_inopblock);

	exit(0);
}
