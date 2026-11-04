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
#include <sys/ioctl.h>
#include <linux/fs.h>
#include <blkid/blkid.h>
#include <sys/wait.h>

#define RECOVER_DIR "./RECOVER"

/*
 * R1 — raw/force mode helpers.
 *
 * When the on-disk SB magic is invalid (reformatted as another FS, SB
 * corrupted/overwritten), there is no trustworthy XFS geometry.  We
 * fabricate a minimal V4 superblock from the device size (or user -a/-b/-i
 * overrides) so the physical scans (G2 dinode-magic scan + G4 continuous-
 * segment aggregation) can run over the whole device.  Structured passes
 * 1-6 are skipped (they need valid AG/inobt/rmap/journal layout).
 */

/* Return device size in bytes, or 0 on failure. */
static uint64_t
device_size_bytes(int fd)
{
	uint64_t sz = 0;
	if (ioctl(fd, BLKGETSIZE64, &sz) == 0 && sz > 0)
		return sz;
	/* fallback for regular files / loop images */
	off_t end = lseek(fd, 0, SEEK_END);
	if (end < 0) return 0;
	lseek(fd, 0, SEEK_SET);
	return (uint64_t)end;
}

/* Reject signs, suffixes and overflow before narrowing or scaling CLI values. */
static uint64_t
parse_positive(const char *arg, uint64_t limit, const char *option)
{
	char *end;
	errno = 0;
	unsigned long long value = strtoull(arg, &end, 10);
	if (arg[0] < '0' || arg[0] > '9' || *end || errno || !value || value > limit) {
		fprintf(stderr, "%s: invalid positive integer: %s\n", option, arg);
		exit(2);
	}
	return value;
}

/* ceil(log2(x)) for x>0. */
static uint32_t
ceil_log2(uint64_t x)
{
	uint32_t r = 0;
	uint64_t v = 1;
	while (v < x) { v <<= 1; r++; }
	return r;
}

/* Fabricate a minimal V4 SB into sbp from device size + overrides.
 * Returns 0 on success, -1 on bad geometry. */
static int
build_raw_sb(struct xfs_sb *sbp, uint64_t dev_bytes,
	     uint32_t agcount, uint32_t blocksize, uint32_t inodesize)
{
	uint32_t blocklog, inodelog, sectlog = 9;
	uint64_t dblocks;

	if (blocksize == 0) blocksize = 4096;
	if (inodesize == 0) inodesize = 256;
	if (agcount == 0) agcount = 1;
	if (blocksize < 512 || blocksize > 65536 || (blocksize & (blocksize - 1))) return -1;
	if (inodesize < 256 || inodesize > 2048 || (inodesize & (inodesize - 1))) return -1;
	if (inodesize > blocksize) return -1;

	blocklog = ceil_log2(blocksize);
	inodelog = ceil_log2(inodesize);
	dblocks = dev_bytes / blocksize;
	if (!dblocks || agcount > dblocks || dev_bytes > INT64_MAX ||
	    (dblocks + agcount - 1) / agcount > UINT32_MAX) return -1;

	memset(sbp, 0, sizeof(*sbp));
	sbp->sb_magicnum   = XFS_SB_MAGIC;
	sbp->sb_blocksize  = blocksize;
	sbp->sb_dblocks    = dblocks;
	sbp->sb_agcount    = agcount;
	sbp->sb_agblocks   = (uint32_t)(dblocks / agcount);
	/* pad last AG so agblocks*agcount >= dblocks */
	if ((uint64_t)sbp->sb_agblocks * agcount < dblocks)
		sbp->sb_agblocks++;
	sbp->sb_agblklog   = ceil_log2(sbp->sb_agblocks);
	if (sbp->sb_agblklog > 32) sbp->sb_agblklog = 32;
	sbp->sb_blocklog   = blocklog;
	sbp->sb_inodelog   = inodelog;
	sbp->sb_inopblog   = blocklog - inodelog;
	sbp->sb_sectlog    = sectlog;
	sbp->sb_sectsize   = 1 << sectlog;
	sbp->sb_inodesize  = inodesize;
	sbp->sb_inopblock  = blocksize / inodesize;
	/* Minimal V4 filesystem: no CRC, no rmap, no reflink. */
	sbp->sb_versionnum = XFS_SB_VERSION_4 |
			     XFS_SB_VERSION_NLINKBIT |
			     XFS_SB_VERSION_ATTRBIT |
			     XFS_SB_VERSION_EXTFLGBIT;
	sbp->sb_features2  = 0;
	sbp->sb_rootino    = 0;   /* no structured passes in raw mode */
	return 0;
}


/* libxfs debugger mounting tolerates damaged SBs; validate geometry before
 * any size-derived shifts, divisions, allocations or device reads. */
static int
geometry_valid(const struct xfs_sb *sb)
{
	if (sb->sb_blocklog < 9 || sb->sb_blocklog > 16 ||
	    sb->sb_blocksize != (1U << sb->sb_blocklog) ||
	    sb->sb_inodelog < 8 || sb->sb_inodelog > 11 ||
	    sb->sb_inodesize != (1U << sb->sb_inodelog) ||
	    sb->sb_inodelog > sb->sb_blocklog ||
	    sb->sb_inopblog != sb->sb_blocklog - sb->sb_inodelog ||
	    sb->sb_inopblock != sb->sb_blocksize / sb->sb_inodesize ||
	    sb->sb_sectlog < 9 || sb->sb_sectlog > sb->sb_blocklog ||
	    sb->sb_sectsize != (1U << sb->sb_sectlog) ||
	    sb->sb_dirblklog > 16 - sb->sb_blocklog ||
	    !sb->sb_agcount || !sb->sb_agblocks || sb->sb_agblklog > 32 ||
	    sb->sb_agblklog != ceil_log2(sb->sb_agblocks) ||
	    !sb->sb_dblocks || sb->sb_dblocks > INT64_MAX / sb->sb_blocksize)
		return 0;
	return sb->sb_dblocks > (uint64_t)(sb->sb_agcount - 1) * sb->sb_agblocks &&
	       sb->sb_dblocks <= (uint64_t)sb->sb_agcount * sb->sb_agblocks;
}

/* Type of a filesystem/container signature on the device ("ext4",
 * "btrfs", ...), or NULL.  Used to tell "XFS superblock damaged" apart from
 * "device reformatted as something else". */
static char *
foreign_signature(const char *dev)
{
	blkid_probe pr = blkid_new_probe_from_filename(dev);
	const char *type = NULL;
	char *ret = NULL;

	if (!pr)
		return NULL;
	blkid_probe_enable_superblocks(pr, 1);
	blkid_probe_set_superblocks_flags(pr, BLKID_SUBLKS_TYPE);
	if (blkid_do_safeprobe(pr) == 0 &&
	    blkid_probe_lookup_value(pr, "TYPE", &type, NULL) == 0 &&
	    strcmp(type, "xfs"))
		ret = strdup(type);
	blkid_free_probe(pr);
	return ret;
}

/* Read and validate the superblock copy at byte offset off.  A backup SB
 * must also sit exactly at the start of one of the AGs it describes. */
static int device_short;   /* the device ends before the filesystem does */

/* Which AG does the superblock copy at off belong to?  Only the AGF in the
 * next sector says: a superblock does not record it.  -1 if that is unusable. */
static int64_t
sb_copy_agno(int fd, uint64_t off, const struct xfs_sb *sb)
{
	struct xfs_agf agf;
	if (pread(fd, &agf, sizeof(agf), (off_t)(off + sb->sb_sectsize)) != sizeof(agf) ||
	    be32_to_cpu(agf.agf_magicnum) != XFS_AGF_MAGIC ||
	    be32_to_cpu(agf.agf_seqno) >= sb->sb_agcount)
		return -1;
	return be32_to_cpu(agf.agf_seqno);
}

static int
read_sb_at(int fd, uint64_t off, uint64_t dev_bytes, struct xfs_sb *sb)
{
	char raw[512];
	if (pread(fd, raw, sizeof(raw), (off_t)off) != sizeof(raw) ||
	    get_unaligned_be32(raw) != XFS_SB_MAGIC)
		return 0;
	libxfs_sb_from_disk(sb, (struct xfs_dsb *)raw);
	if (!geometry_valid(sb))
		return 0;
	uint64_t ag_bytes = (uint64_t)sb->sb_agblocks * sb->sb_blocksize;
	if (!off || off % ag_bytes || off / ag_bytes >= sb->sb_agcount)
		return 0;
	/* A start of the device that moved by whole AGs looks aligned too. */
	int64_t agno = sb_copy_agno(fd, off, sb);
	if (agno >= 0 && (uint64_t)agno != off / ag_bytes)
		return 0;
	/* Longer than the device: another filesystem's old copy, unless the
	 * AGF confirms it is this one on a device that has been cut short. */
	return agno >= 0 || sb->sb_dblocks <= dev_bytes / sb->sb_blocksize + 1;
}

/* Find a backup superblock (one sits at the start of every AG).  mkfs
 * derives the AG size from the device size, so probe the AG starts of the
 * common agcount/blocksize combinations first, then fall back to a bounded
 * sequential scan.  Returns 1 and fills *sb / *where on success. */
static int
find_backup_sb(int fd, uint64_t dev_bytes, struct xfs_sb *sb, uint64_t *where)
{
	static const uint32_t bsizes[] = { 4096, 1024, 2048, 512, 8192, 16384, 32768, 65536 };
	for (size_t b = 0; b < sizeof(bsizes) / sizeof(bsizes[0]); b++) {
		uint64_t dblocks = dev_bytes / bsizes[b];
		for (uint64_t n = 2; n <= 256 && n <= dblocks; n++) {
			uint64_t base = (dblocks + n - 1) / n;
			for (int64_t d = -2; d <= 2; d++) {
				uint64_t off = (base + d) * bsizes[b];
				if (base + d > 0 && off < dev_bytes &&
				    read_sb_at(fd, off, dev_bytes, sb)) {
					*where = off;
					return 1;
				}
			}
		}
	}
	/* Bounded scan: the second AG of filesystems up to ~256 GiB. */
	uint64_t limit = min(dev_bytes, 64ULL << 30);
	char *buf = malloc(4 << 20);
	if (!buf)
		return 0;
	for (uint64_t off = 4 << 20; off < limit; off += 4 << 20) {
		ssize_t n = pread(fd, buf, 4 << 20, (off_t)off);
		for (ssize_t pos = 0; pos + 512 <= n; pos += 512)
			if (get_unaligned_be32(buf + pos) == XFS_SB_MAGIC &&
			    read_sb_at(fd, off + pos, dev_bytes, sb)) {
				*where = off + pos;
				free(buf);
				return 1;
			}
	}
	free(buf);
	return 0;
}

/* An XFS filesystem that does not start at offset 0 of the device (the
 * partition table was lost or overwritten, a whole-disk image of a
 * partitioned disk, or a partition re-created at the wrong start).  Look for
 * superblock copies at 512-byte alignment in the first 64 GiB.  Two copies
 * whose AGFs name their AG numbers fix the start, which may lie before the
 * device (*cut bytes are missing).  Without AGFs a start B is accepted when an
 * SB at B and one at B + agblocks*blocksize carry the same UUID, or when two
 * backup copies k AGs apart put the start at a 1 MiB boundary.  Returns 1 and
 * the start offset / size. */
static int
find_offset_fs(int fd, uint64_t dev_bytes, uint64_t *base, uint64_t *size, uint64_t *cut)
{
	struct cand { uint64_t off; uuid_t uuid; uint64_t agbytes, dblocks, bsize; uint32_t agcount; int64_t agno; } c[64];
	int n = 0;
	uint64_t limit = min(dev_bytes, 64ULL << 30);
	char *buf = malloc(4 << 20);
	if (!buf)
		return 0;
	for (uint64_t off = 0; off < limit && n < 64; off += 4 << 20) {
		ssize_t got = pread(fd, buf, 4 << 20, (off_t)off);
		for (ssize_t pos = 0; pos + 512 <= got && n < 64; pos += 512) {
			if (get_unaligned_be32(buf + pos) != XFS_SB_MAGIC)
				continue;
			struct xfs_sb sb;
			libxfs_sb_from_disk(&sb, (struct xfs_dsb *)(buf + pos));
			if (!geometry_valid(&sb))
				continue;
			c[n].off = off + pos;
			memcpy(&c[n].uuid, &sb.sb_uuid, sizeof(uuid_t));
			c[n].agbytes = (uint64_t)sb.sb_agblocks * sb.sb_blocksize;
			c[n].dblocks = sb.sb_dblocks;
			c[n].bsize = sb.sb_blocksize;
			c[n].agcount = sb.sb_agcount;
			c[n].agno = sb_copy_agno(fd, off + pos, &sb);
			n++;
		}
	}
	free(buf);
	*cut = 0;
	for (int i = 0; i < n; i++)
		for (int j = i + 1; j < n; j++) {
			if (c[i].agno < 0 || c[j].agno <= c[i].agno ||
			    memcmp(&c[i].uuid, &c[j].uuid, sizeof(uuid_t)) ||
			    c[i].agbytes != c[j].agbytes ||
			    c[j].off - c[i].off != (uint64_t)(c[j].agno - c[i].agno) * c[i].agbytes)
				continue;
			uint64_t before = c[i].agno * c[i].agbytes, sz = c[i].dblocks * c[i].bsize;
			if (before == c[i].off)
				return 0;   /* at offset 0: the normal paths handle it */
			if (before > c[i].off) {
				*base = 0;
				*cut = before - c[i].off;
				*size = dev_bytes;
				return 1;
			}
			*base = c[i].off - before;
			*size = min(sz, dev_bytes - *base);
			return 1;
		}
	for (int i = 0; i < n; i++)
		for (int j = i + 1; j < n; j++) {
			if (memcmp(&c[i].uuid, &c[j].uuid, sizeof(uuid_t)) ||
			    c[i].agbytes != c[j].agbytes ||
			    (c[j].off - c[i].off) % c[i].agbytes)
				continue;
			/* c[i] is AG k of a filesystem starting at c[i].off - k*agbytes */
			for (uint64_t k = 0; k < c[i].agcount; k++) {
				if (k * c[i].agbytes > c[i].off)
					break;
				uint64_t b = c[i].off - k * c[i].agbytes;
				uint64_t sz = c[i].dblocks * c[i].bsize;
				if (b + sz > dev_bytes || (k && b % (1 << 20)))
					continue;
				if (!b)
					return 0;   /* at offset 0: the normal paths handle it */
				*base = b;
				*size = sz;
				return 1;
			}
		}
	return 0;
}

/* Re-run this program on mapped instead of the device, then run cleanup.
 * Does not return. */
static void
run_through(char **argv, int devarg, const char *dev, char *mapped,
	    const char *cleanup, int incomplete)
{
	setenv("XFSR_OUTER_DEVICE", dev, 1);
	fflush(NULL);
	pid_t pid = fork();
	if (pid == 0) {
		argv[devarg] = mapped;
		execv("/proc/self/exe", argv);
		_exit(127);
	}
	int st = 1;
	/* Ctrl-C stops the child, which finishes its output; the mapping must
	 * still be removed afterwards */
	signal(SIGINT, SIG_IGN);
	signal(SIGTERM, SIG_IGN);
	while (pid > 0 && waitpid(pid, &st, 0) < 0 && errno == EINTR)
		;
	if (system(cleanup))
		fprintf(stderr, "%s: cleanup failed: %s\n", progname, cleanup);
	int rc = WIFEXITED(st) ? WEXITSTATUS(st) : 1;
	exit(!rc && incomplete ? 2 : rc);
}

/* The start of the filesystem lies cut bytes before this device: present the
 * missing part as zeros through a read-only device-mapper device, so that
 * every address is where the filesystem expects it.  Does not return. */
static void
run_on_headcut(char **argv, int devarg, const char *dev, uint64_t cut, uint64_t dev_bytes)
{
	char name[64], mapped[96], cmd[512], cleanup[512], loopdev[64] = "";
	const char *under = dev;
	struct stat st;
	int ok = !strpbrk(dev, "' \t\n") && !stat(dev, &st);

	/* device-mapper maps block devices only */
	if (ok && S_ISREG(st.st_mode)) {
		snprintf(cmd, sizeof(cmd), "losetup -r -f --show '%s'", dev);
		FILE *p = popen(cmd, "r");
		ok = p && fgets(loopdev, sizeof(loopdev), p) && loopdev[0] == '/';
		loopdev[strcspn(loopdev, "\n")] = 0;
		if (p && pclose(p) && ok) {
			snprintf(cmd, sizeof(cmd), "losetup -d %s", loopdev);
			if (system(cmd)) {}
			ok = 0;
		}
		if (!ok)
			loopdev[0] = 0;
		under = loopdev;
	}
	snprintf(name, sizeof(name), "xfsrecover_%d", (int)getpid());
	snprintf(mapped, sizeof(mapped), "/dev/mapper/%s", name);
	FILE *dm = NULL;
	if (ok) {
		snprintf(cmd, sizeof(cmd), "dmsetup create --readonly %s", name);
		dm = popen(cmd, "w");
	}
	if (dm)
		fprintf(dm, "0 %llu zero\n%llu %llu linear %s 0\n",
			(unsigned long long)(cut >> 9), (unsigned long long)(cut >> 9),
			(unsigned long long)(dev_bytes >> 9), under);
	if (!dm || pclose(dm)) {
		if (loopdev[0]) {
			snprintf(cmd, sizeof(cmd), "losetup -d %s", loopdev);
			if (system(cmd))
				fprintf(stderr, "%s: could not detach %s\n", progname, loopdev);
		}
		fprintf(stderr, "%s: the filesystem starts %llu bytes before this device, but "
			"no device-mapper device could be set up (run as root, install dmsetup)\n",
			progname, (unsigned long long)cut);
		exit(1);
	}
	fprintf(stderr, "%s: the filesystem starts %llu bytes before this device (partition "
		"re-created at a later start?); its first part is missing.\n"
		"  Recovering through read-only %s\n", progname, (unsigned long long)cut, mapped);
	snprintf(cleanup, sizeof(cleanup), "dmsetup remove %s%s%s", name,
		 loopdev[0] ? "; losetup -d " : "", loopdev);
	run_through(argv, devarg, dev, mapped, cleanup, 1);
}

/* Re-run this program on a read-only loop device covering [base, base+size)
 * of dev, then detach it.  Does not return. */
static void
run_on_offset(int argc, char **argv, int devarg, const char *dev,
	      uint64_t base, uint64_t size)
{
	char cmd[512], loopdev[64] = "";
	snprintf(cmd, sizeof(cmd), "losetup -r -f --show -o %llu --sizelimit %llu '%s'",
		 (unsigned long long)base, (unsigned long long)size, dev);
	FILE *p = strchr(dev, '\'') ? NULL : popen(cmd, "r");
	if (!p || !fgets(loopdev, sizeof(loopdev), p) || pclose(p) || loopdev[0] != '/') {
		fprintf(stderr, "%s: cannot set up a loop device (run as root, or: "
			"losetup -r -o %llu --sizelimit %llu <loop> %s)\n", progname,
			(unsigned long long)base, (unsigned long long)size, dev);
		exit(1);
	}
	loopdev[strcspn(loopdev, "\n")] = 0;
	fprintf(stderr, "%s: XFS filesystem found at byte offset %llu (%llu bytes); "
		"recovering through read-only %s\n", progname,
		(unsigned long long)base, (unsigned long long)size, loopdev);
	snprintf(cmd, sizeof(cmd), "losetup -d %s", loopdev);
	(void)argc;
	run_through(argv, devarg, dev, loopdev, cmd, 0);
}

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
		const char *rtdev_arg = NULL, *logdev_arg = NULL;
		uint64_t max_mib = 0;
	uint32_t raw_agcount = 0, raw_blocksize = 0, raw_inodesize = 0;
	int raw_mode = 0, raw_mode_backup = 0;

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
			"  -r           (default, kept for compatibility) examine freed inode slots\n"
			"  -s           strict metadata verification (CRC+identity)\n"
			"  -q           quieter (suppress per-block VERBOSE)\n"
			"  -J           skip journal scan (Pass 5)\n"
			"  -R           skip journal-replay (use stale on-disk inode fields)\n"
			"  -P           skip full-device dinode magic scan (Pass 7 / G2)\n"
			"  -X           skip continuous-segment aggregation scan (Pass 8 / G4)\n"
			"  -o <dir>     output directory (default: ./RECOVER)\n"
			"  -M <MiB>     cap recovered output to <MiB> mebibytes (default: unlimited)\n"
			"  -T <rtdev>   realtime device path (to recover realtime inodes' extents)\n"
			"  -L <logdev>  external log device (to salvage an external journal)\n"
			"  -F           force: attempt recovery even when the SB magic is invalid\n"
			"               (reformatted / foreign FS / SB corrupted). Runs only the\n"
			"               physical scans (G2+G4) over the whole device.\n"
			"  -a <agcount> raw-mode geometry override (with -F)\n"
			"  -b <blksz>   raw-mode block size override (with -F, default 4096)\n"
			"  -i <inosz>   raw-mode inode size override (with -F, default 256)\n"
			"  -N           do not read/write .checkpoint (restart scan)\n"
			"  -A           salvage mode: also export live files with their paths\n"
			"               (damaged / unmountable filesystem; automatic when the\n"
			"               primary superblock is invalid)\n"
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
		if (!strcmp(a, "-r")) ; /* freed slots are always examined now */
		else if (!strcmp(a, "-F")) force = 1;
		else if (!strcmp(a, "-s")) extra_flags |= RECOV_FLAG_STRICT_VERIFY;
		else if (!strcmp(a, "-J")) extra_flags |= RECOV_FLAG_NO_JOURNAL;
		else if (!strcmp(a, "-R")) extra_flags |= RECOV_FLAG_NO_REPLAY;
		else if (!strcmp(a, "-P")) extra_flags |= RECOV_FLAG_NO_PHYSSCAN;
		else if (!strcmp(a, "-X")) extra_flags |= RECOV_FLAG_NO_SEGSCAN;
		else if (!strcmp(a, "-N")) extra_flags |= RECOV_FLAG_NO_CHECKPOINT;
		else if (!strcmp(a, "-A")) extra_flags |= RECOV_FLAG_SALVAGE_ALL;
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
			max_mib = parse_positive(argv[++argi], UINT64_MAX / (1024 * 1024), "-M");
			if (max_mib == 0) {
				fprintf(stderr, "-M: invalid size (must be > 0 MiB)\n");
				exit(2);
			}
		}
		else if (!strcmp(a, "-L")) {
			if (argi + 1 >= argc) {
				fprintf(stderr, "-L requires an argument (log device)\n");
				exit(2);
			}
			logdev_arg = argv[++argi];
		}
		else if (!strcmp(a, "-T")) {
			if (argi + 1 >= argc) {
				fprintf(stderr, "-T requires an argument (rt device)\n");
				exit(2);
			}
			rtdev_arg = argv[++argi];
		}
		else if (!strcmp(a, "-a")) {
			if (argi + 1 >= argc) { fprintf(stderr, "-a requires an argument (agcount)\n"); exit(2); }
			raw_agcount = (uint32_t)parse_positive(argv[++argi], UINT32_MAX, a);
			if (raw_agcount == 0) { fprintf(stderr, "-a: invalid agcount\n"); exit(2); }
		}
		else if (!strcmp(a, "-b")) {
			if (argi + 1 >= argc) { fprintf(stderr, "-b requires an argument (blocksize)\n"); exit(2); }
			raw_blocksize = (uint32_t)parse_positive(argv[++argi], UINT32_MAX, a);
			if (raw_blocksize < 512 || raw_blocksize > 65536 || (raw_blocksize & (raw_blocksize - 1))) {
				fprintf(stderr, "-b: invalid blocksize (power-of-2 >= 512)\n"); exit(2);
			}
		}
		else if (!strcmp(a, "-i")) {
			if (argi + 1 >= argc) { fprintf(stderr, "-i requires an argument (inodesize)\n"); exit(2); }
			raw_inodesize = (uint32_t)parse_positive(argv[++argi], UINT32_MAX, a);
			if (raw_inodesize < 256 || raw_inodesize > 2048 || (raw_inodesize & (raw_inodesize - 1))) {
				fprintf(stderr, "-i: invalid inodesize (power-of-2 >= 256)\n"); exit(2);
			}
		}
		else { fprintf(stderr, "unknown option %s — try -h\n", a); exit(2); }
	}

	if (argi != argc - 1) {
		fprintf(stderr, "exactly one device argument required — try -h\n");
		exit(2);
	}

        fsdevice = argv[argi];
        if (!x.disfile)
                x.volname = fsdevice;
        else
                x.dname = fsdevice;

        x.isreadonly = LIBXFS_ISREADONLY; /* source is never opened writable */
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
        if (sbp->sb_magicnum == XFS_SB_MAGIC && geometry_valid(sbp)) {
                /* A device that starts whole AGs into the filesystem begins
                 * with a backup superblock, which looks just like a primary. */
                int first_fd = open(fsdevice, O_RDONLY);
                int64_t first_ag = first_fd >= 0 ? sb_copy_agno(first_fd, 0, sbp) : -1;
                uint64_t first_bytes = first_fd >= 0 ? device_size_bytes(first_fd) : 0;
                if (first_fd >= 0)
                        close(first_fd);
                if (first_ag > 0 && first_bytes)
                        run_on_headcut(argv, argi, fsdevice, (uint64_t)first_ag *
                                       sbp->sb_agblocks * sbp->sb_blocksize, first_bytes);
        }
        if (sbp->sb_magicnum != XFS_SB_MAGIC || !geometry_valid(sbp)) {
                fprintf(stderr, _("%s: %s is invalid XFS superblock geometry or magic (magic 0x%08x)\n"),
                        progname, fsdevice, sbp->sb_magicnum);
                int probe_fd = open(fsdevice, O_RDONLY);
                uint64_t dev_bytes = probe_fd >= 0 ? device_size_bytes(probe_fd) : 0;
                struct xfs_sb backup;
                uint64_t where = 0;
                int have_backup = dev_bytes &&
                        find_backup_sb(probe_fd, dev_bytes, &backup, &where);
                char *foreign = foreign_signature(fsdevice);
                if (probe_fd >= 0) close(probe_fd);
                if (have_backup) {
                        fprintf(stderr, _("%s: backup superblock found at byte %llu (AG %llu): "
                                "%u AGs x %u blocks, %u-byte blocks, %u-byte inodes\n"),
                                progname, (unsigned long long)where,
                                (unsigned long long)(where / ((uint64_t)backup.sb_agblocks *
                                                              backup.sb_blocksize)),
                                backup.sb_agcount, backup.sb_agblocks,
                                backup.sb_blocksize, backup.sb_inodesize);
                        *sbp = backup;
                        if (!foreign) {
                                /* Only the primary copy is damaged: the AG
                                 * headers and btrees are still XFS. */
                                fprintf(stderr, _("%s: using the backup superblock for a full structured scan;\n"
                                        "  the filesystem is unmountable, so live files are exported too (-A)\n"),
                                        progname);
                                extra_flags |= RECOV_FLAG_SALVAGE_ALL;
                                goto have_sb;
                        }
                        /* Reformatted: the original geometry drives the
                         * physical scans; structured passes cannot run. */
                        fprintf(stderr, _("%s: device now carries a %s signature; "
                                "raw scan with the original XFS geometry\n"),
                                progname, foreign);
                        free(foreign);
                        raw_mode = 1;
                        raw_mode_backup = 1;
                        goto have_sb;
                }
                uint64_t fs_base, fs_size, fs_cut;
                if (!foreign && dev_bytes && !getenv("XFSR_OUTER_DEVICE")) {
                        int fd2 = open(fsdevice, O_RDONLY);
                        if (fd2 >= 0 && find_offset_fs(fd2, dev_bytes, &fs_base, &fs_size, &fs_cut)) {
                                close(fd2);
                                if (fs_cut)
                                        run_on_headcut(argv, argi, fsdevice, fs_cut, dev_bytes);
                                run_on_offset(argc, argv, argi, fsdevice, fs_base, fs_size);
                        }
                        if (fd2 >= 0) close(fd2);
                }
                if (foreign)
                        fprintf(stderr, _("%s: device carries a %s signature and no XFS backup superblock\n"),
                                progname, foreign);
                free(foreign);
                if (!force) {
                        fprintf(stderr, _("Use -F to force a read attempt.\n"));
                        exit(EXIT_FAILURE);
                }
                /* R1: raw/force mode — fabricate minimal geometry so the
                 * physical scans (G2+G4) can sweep the whole device even
                 * when the SB is gone (reformatted / foreign FS). */
                if (dev_bytes == 0) {
                        fprintf(stderr, _("%s: cannot determine device size for raw mode\n"),
                                progname);
                        exit(1);
                }
                if (build_raw_sb(sbp, dev_bytes, raw_agcount, raw_blocksize, raw_inodesize) < 0) {
                        fprintf(stderr, _("%s: raw-mode geometry invalid (check -a/-b/-i)\n"),
                                progname);
                        exit(1);
                }
                raw_mode = 1;
                fprintf(stderr, _("%s: RAW mode — fabricated geometry: %u AGs, %u-byte blocks, %u-byte inodes, %llu blocks\n"),
                        progname, sbp->sb_agcount, sbp->sb_blocksize,
                        sbp->sb_inodesize, (unsigned long long)sbp->sb_dblocks);
        }

have_sb:
        agcount = sbp->sb_agcount;
        {
                int fd3 = open(fsdevice, O_RDONLY);
                uint64_t have = fd3 >= 0 ? device_size_bytes(fd3) : 0;
                uint64_t want = sbp->sb_dblocks * sbp->sb_blocksize;
                if (fd3 >= 0)
                        close(fd3);
                if (have && have < want) {
                        fprintf(stderr, _("%s: the device (%llu bytes) is shorter than the filesystem "
                                "(%llu bytes): everything past its end is gone\n"), progname,
                                (unsigned long long)have, (unsigned long long)want);
                        device_short = 1;
                }
        }
        if (raw_mode) {
                /* R1: skip libxfs_mount entirely — it rejects the fabricated
                 * SB (no valid dir/journal geometry) and G2/G4 don't need it:
                 * they pread() the raw device and only reference m_sb fields
                 * plus m_bsize/m_blkbb_log. Populate those by hand. */
                mp = &xmount;
                mp->m_bsize = sbp->sb_blocksize >> BBSHIFT;
                mp->m_blkbb_log = sbp->sb_blocklog - BBSHIFT;
                mp->m_log = &xlog;
                blkbb = 1 << mp->m_blkbb_log;
        } else {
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

                if (sbp->sb_rootino != NULLFSINO &&
                    xfs_sb_version_haslazysbcount(&mp->m_sb)) {
                        int error = -libxfs_initialize_perag_data(mp, sbp->sb_agcount);
                        if (error) {
                                fprintf(stderr,
                _("%s: cannot init perag data (%d). Continuing anyway.\n"),
                                        progname, error);
                        }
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

	/* R4 — report SB feature flags and warn on unknown ones.  The vendored
	 * libxfs predates several on-disk features, so the bits are named here
	 * (Linux 7.0 xfs_format.h).  impact: 0 = no effect on recovery parsing,
	 * 1 = handled by this tool, 2 = parsed best-effort (warn). */
	if (!raw_mode) {
		static const struct { int word; uint32_t bit; const char *name; int impact; } feats[] = {
			{ 0, 0x2,   "LAZYSBCOUNT", 0 }, { 0, 0x8,   "ATTR2", 1 },
			{ 0, 0x10,  "PARENT(v1)", 0 },  { 0, 0x80,  "PROJID32", 0 },
			{ 0, 0x100, "CRC", 1 },         { 0, 0x200, "FTYPE", 1 },
			{ 1, 0x1,   "FINOBT", 0 },      { 1, 0x2,   "RMAPBT", 1 },
			{ 1, 0x4,   "REFLINK", 1 },     { 1, 0x8,   "INOBTCNT", 0 },
			{ 2, 0x1,   "FTYPE", 1 },       { 2, 0x2,   "SPARSE_INODES", 1 },
			{ 2, 0x4,   "META_UUID", 1 },   { 2, 0x8,   "BIGTIME", 0 },
			{ 2, 0x10,  "NEEDSREPAIR", 0 }, { 2, 0x20,  "NREXT64", 1 },
			{ 2, 0x40,  "EXCHRANGE", 0 },   { 2, 0x80,  "PARENT", 2 },
			{ 2, 0x100, "METADIR", 2 },     { 2, 0x200, "ZONED", 2 },
			{ 2, 0x400, "ZONE_GAPS", 2 },
		};
		uint32_t words[3] = { sbp->sb_features2, sbp->sb_features_ro_compat,
				      sbp->sb_features_incompat };
		static const char *wname[3] = { "features2", "ro_compat", "incompat" };
		uint32_t known[3] = { 0 };
		fprintf(stderr,
			"SB features: version=0x%x features2=0x%x ro_compat=0x%x incompat=0x%x log_incompat=0x%x\n",
			sbp->sb_versionnum, words[0], words[1], words[2],
			sbp->sb_features_log_incompat);
		for (size_t i = 0; i < sizeof(feats) / sizeof(feats[0]); i++) {
			known[feats[i].word] |= feats[i].bit;
			if (!(words[feats[i].word] & feats[i].bit))
				continue;
			fprintf(stderr, "  feature: %s%s\n", feats[i].name,
				feats[i].impact == 2 ? " (best-effort: newer on-disk format)" :
				feats[i].impact == 1 ? " (handled)" : "");
		}
		if (sbp->sb_features2 & 0x10)
			fprintf(stderr, "  feature: PARENT(v1) bit is obsolete; ignored\n");
		if (!xfs_sb_version_hascrc(sbp))
			known[1] = known[2] = 0xffffffff;   /* V4: words unused */
		for (int w = 0; w < 3; w++)
			if (words[w] & ~known[w])
				fprintf(stderr, "  WARNING: unknown %s bits 0x%x (newer-kernel fs; parsing may be incomplete)\n",
					wname[w], words[w] & ~known[w]);
		if (sbp->sb_features_incompat & 0x10)
			fprintf(stderr, "  NOTE: NEEDSREPAIR set — the filesystem is known to be damaged\n");
	}

	/* ─── Phase 1: New recovery engine ─── */
	{
		recovery_context_t rctx;

		memset(&rctx, 0, sizeof(rctx));
		rctx.mp = mp;
		rctx.device_path = fsdevice;
		rctx.rtdevice_path = rtdev_arg;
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
		rctx.logdevice_path = logdev_arg;
		rctx.logdev_fd = -1;
		if (logdev_arg) {
			rctx.logdev_fd = open(logdev_arg, O_RDONLY);
			if (rctx.logdev_fd < 0) {
				perror("open(logdev)");
				exit(1);
			}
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

		if (xfs_sb_version_hasreflink(&mp->m_sb))
			rctx.flags |= RECOV_FLAG_HAS_REFLINK;
		if (xfs_sb_version_hasrmapbt(&mp->m_sb))
			rctx.flags |= RECOV_FLAG_HAS_RMAPBT;

		/* R1: raw/force mode — physical scan only, skip structured passes. */
		if (raw_mode) {
			rctx.flags |= RECOV_FLAG_RAW_SCAN;
			if (raw_mode_backup)
				rctx.flags |= RECOV_FLAG_RAW_TRUSTED_SB;
			else	/* no trustworthy log location */
				rctx.flags |= RECOV_FLAG_NO_JOURNAL;
			rctx.flags |= RECOV_FLAG_NO_REPLAY;
		}

		/* F6: let SIGINT/SIGTERM flush the checkpoint so a Ctrl-C resumes. */
		recover_install_signal_handlers();
		retval = run_recovery(&rctx);

		close(rctx.device_fd);
		if (rctx.rtdev_fd >= 0)
			close(rctx.rtdev_fd);
		if (rctx.logdev_fd >= 0)
			close(rctx.logdev_fd);
		recover_context_free(&rctx);
	}

	if (!retval && recover_read_errors) {
		fprintf(stderr, "%s: %lu read errors on the device; results are incomplete.\n"
			"  If the disk is failing, image it first (ddrescue) and recover from the image.\n",
			progname, recover_read_errors);
		exit(2);
	}
	if (!retval && device_short)
		exit(2);
	if (!retval && rt_skipped) {
		fprintf(stderr, "%s: %lu realtime file(s) skipped: rerun with -T <realtime device>\n",
			progname, rt_skipped);
		exit(2);
	}
	if (!retval && recover_output_errors) {
		fprintf(stderr, "%s: %lu output errors%s; results are incomplete\n",
			progname, recover_output_errors,
			recover_output_full ? " (output filesystem full)" : "");
		exit(2);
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
