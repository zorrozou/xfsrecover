/* Deliberately use a non-power-of-two AG and distinct poison at the
 * incorrectly linearized fsblock. No mount or privileged device needed. */
#include "recover.h"
#include "recover_util.h"
#include <assert.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

static int tempfile(void)
{
	char path[] = "/tmp/xfsrecover-unit-XXXXXX";
	int fd = mkstemp(path);
	assert(fd >= 0);
	unlink(path);
	return fd;
}

int main(void)
{
	struct xfs_mount mp = {0};
	recovery_context_t ctx = { .mp = &mp, .rtdev_fd = -1 };
	recovered_extent_t ex[3] = {
		{ .startoff = 1, .startblock = 16 + 2, .blockcount = 1 },
		{ .startoff = 2, .startblock = 16 + 3, .blockcount = 1,
		  .flag = XFS_EXT_UNWRITTEN },
		{ .startoff = 3, .startblock = 16 + 4, .blockcount = 1 },
	};
	recovered_inode_t ri = { .fmt = XFS_DINODE_FMT_EXTENTS,
		.di_size = 3 * 512 + 7, .n_extents = 3, .extents = ex };
	uint64_t linear;
	char block[512], actual[2048];
	struct stat st;
	int out = tempfile();
	ctx.device_fd = tempfile();
	mp.m_sb.sb_blocksize = 512;
	mp.m_sb.sb_agblocks = 10;
	mp.m_sb.sb_agblklog = 4;
	mp.m_sb.sb_agcount = 3;
	mp.m_sb.sb_dblocks = 25; /* final AG contains only five blocks */
	mp.m_sb.sb_rblocks = 25;
	mp.m_sb.sb_rextsize = 4;
	memset(block, 'P', sizeof(block));
	for (int i = 0; i < 25; i++) assert(write(ctx.device_fd, block, 512) == 512);
	memset(block, 'A', sizeof(block));
	assert(pwrite(ctx.device_fd, block, 512, 12 * 512) == 512);
	memset(block, 'B', sizeof(block));
	assert(pwrite(ctx.device_fd, block, 512, 14 * 512) == 512);
	assert(recover_extent_device_block(&mp, 34, 3, 0, &linear) && linear == 22);
	assert(!recover_extent_device_block(&mp, 34, 4, 0, &linear));
	assert(!recover_extent_device_block(&mp, 26, 1, 0, &linear)); /* AG padding */
	assert(!recover_extent_device_block(&mp, 25, 2, 0, &linear)); /* crosses AG */
	assert(!recover_extent_device_block(&mp, UINT64_MAX, 1, 0, &linear));
	assert(!recover_extent_device_block(&mp, 2, 0, 0, &linear));
	assert(btree_clamp_numrecs(100, 0) == 0);
	assert(btree_fsbno_valid(&mp, 34));
	assert(!btree_fsbno_valid(&mp, 37));
	assert(recover_write_inode_data(&ctx, &ri, out) == 0);
	assert(fstat(out, &st) == 0 && st.st_size == (off_t)ri.di_size);
	assert(pread(out, actual, ri.di_size, 0) == (ssize_t)ri.di_size);
	for (int i = 0; i < ri.di_size; i++)
		assert(actual[i] == (i < 512 ? 0 : i < 1024 ? 'A' : i < 1536 ? 0 : 'B'));
	assert(ctx.stats.bytes_recovered == 519); /* no holes/padding counted */
	assert(ctx.stats.blocks_recovered == 2);

	/* Realtime extent units are filesystem blocks, not rextsize units. */
	assert(ftruncate(out, 0) == 0);
	ri.is_rt = 1; ri.n_extents = 1; ri.di_size = 512;
	ex[0].startoff = 0; ex[0].startblock = 12;
	assert(recover_write_inode_data(&ctx, &ri, out) == -1);
	ctx.rtdev_fd = ctx.device_fd;
	assert(recover_write_inode_data(&ctx, &ri, out) == 0);
	assert(pread(out, actual, 512, 0) == 512 && actual[0] == 'A');

	/* A corrupt / unreadable mapping must be reported as partial. */
	assert(ftruncate(out, 0) == 0);
	ri.is_rt = 0; ex[0].startblock = 37;
	assert(recover_write_inode_data(&ctx, &ri, out) == -1);
	ex[0].startblock = 18;
	assert(ftruncate(ctx.device_fd, 0) == 0);
	uint64_t before = ctx.stats.bytes_recovered;
	assert(recover_write_inode_data(&ctx, &ri, out) == -1);
	assert(ctx.stats.bytes_recovered == before);

	/* Empty and all-hole files still retain their logical length. */
	ri.n_extents = 0; ri.di_size = 8192;
	assert(ftruncate(out, 0) == 0);
	assert(recover_write_inode_data(&ctx, &ri, out) == 0);
	assert(fstat(out, &st) == 0 && st.st_size == 8192);
	ri.di_size = 0;
	assert(recover_write_inode_data(&ctx, &ri, out) == 0);
	assert(fstat(out, &st) == 0 && st.st_size == 0);

	/* LOCAL emits di_size, never unused bytes in the inode fork. */
	ri.fmt = XFS_DINODE_FMT_LOCAL; ri.di_size = 3;
	ri.local_data = "abcPOISON"; ri.local_len = 9;
	assert(lseek(out, 0, SEEK_SET) == 0);
	assert(recover_write_inode_data(&ctx, &ri, out) == 0);
	assert(fstat(out, &st) == 0 && st.st_size == 3);
	assert(pread(out, actual, 3, 0) == 3 && !memcmp(actual, "abc", 3));
	ctx.max_output_bytes = ctx.stats.bytes_recovered + 2;
	assert(recover_write_inode_data(&ctx, &ri, out) == -1);

	close(out); close(ctx.device_fd);
	puts("extent addressing, sparse/unwritten, RT, errors, LOCAL: PASS");
	return 0;
}
