#include "recover.h"
#include "recover_util.h"
#include <assert.h>
#include <unistd.h>
#include <sys/stat.h>
int manifest_add_file(recovery_context_t *ctx, int type, xfs_ino_t ino,
                     const char *name, const char *path, uint64_t size)
{ (void)ctx; (void)type; (void)ino; (void)name; (void)path; (void)size; return 0; }
int main(void)
{
    struct xfs_mount mp = {0};
    recovery_context_t ctx = { .mp = &mp };
    mp.m_sb.sb_blocksize = 512; mp.m_sb.sb_inodesize = 256;
    mp.m_sb.sb_versionnum = XFS_SB_VERSION_5;
    char output[] = "/tmp/xfsrecover-metadata-XXXXXX";
    assert(mkdtemp(output)); ctx.output_dir = output;
    char path[512]; snprintf(path, sizeof(path), "%s/xattr", output);
    assert(mkdir(path, 0700) == 0);
    char *block = calloc(1, 512); assert(block);
    struct xfs_dinode *dip = (void *)block;
    dip->di_version = 3; dip->di_forkoff = 255;
    assert(!recover_dinode_fork_valid(&mp, dip));
    dip->di_forkoff = 0; assert(recover_dinode_fork_valid(&mp, dip));
    dip->di_version = 4; assert(!recover_dinode_fork_valid(&mp, dip));
    memset(block, 0, 512);
    struct xfs_attr3_leafblock *leaf = (void *)block;
    leaf->hdr.info.hdr.magic = cpu_to_be16(XFS_ATTR3_LEAF_MAGIC);
    leaf->hdr.count = cpu_to_be16(64); /* header + entries exceeds block */
    assert(recover_attr_leaf_process(&ctx, block, 0, 1) == 0);
    leaf->hdr.count = cpu_to_be16(1);
    struct xfs_attr_leaf_entry *entry = (void *)(block + sizeof(leaf->hdr));
    entry->nameidx = cpu_to_be16(511);
    /* Both remote and local variable records end outside the block. */
    recover_attr_leaf_process(&ctx, block, 0, 1);
    entry->flags = XFS_ATTR_LOCAL;
    recover_attr_leaf_process(&ctx, block, 0, 1);
    memset(block, 0, 512);
    struct xfs_dsymlink_hdr *link = (void *)block;
    link->sl_magic = cpu_to_be32(XFS_SYMLINK_MAGIC);
    link->sl_bytes = cpu_to_be32(0x80000000U);
    assert(recover_symlink_process(&ctx, block, 0, 1) == 0);
    /* Remote xattr uses rm_bytes, not trailing block padding. */
    memset(block, 0, 512);
    struct xfs_attr3_rmt_hdr *remote = (void *)block;
    remote->rm_magic = cpu_to_be32(XFS_ATTR3_RMT_MAGIC);
    remote->rm_bytes = cpu_to_be32(3);
    remote->rm_owner = cpu_to_be64(123);
    memcpy(block + sizeof(*remote), "abcPOISON", 9);
    assert(recover_attr_remote_process(&ctx, block, 0, 2) == 1);
    snprintf(path, sizeof(path), "%s/xattr/rmt_0_2.bin", output);
    FILE *f = fopen(path, "rb"); assert(f);
    char bytes[4]; assert(fread(bytes, 1, 4, f) == 3 && !memcmp(bytes, "abc", 3));
    fclose(f); unlink(path);
    remote->rm_bytes = cpu_to_be32(512);
    assert(recover_attr_remote_process(&ctx, block, 0, 2) == 0);
    /* '..hidden' is a valid filename; only exactly '.'/'..' are skipped. */
    memset(block, 0, 512);
    struct xfs_dir3_data_hdr *dir = (void *)block;
    dir->hdr.magic = cpu_to_be32(XFS_DIR3_DATA_MAGIC);
    dir->hdr.owner = cpu_to_be64(77);
    struct xfs_dir2_data_entry *de = (void *)(block + sizeof(*dir));
    de->inumber = cpu_to_be64(88); de->namelen = 8;
    memcpy(de->name, "..hidden", 8);
    assert(recover_dir_process(&ctx, block, 0, 1) == 0);
    assert(ctx.dir_entry_count == 1 && !strcmp(ctx.dir_entries[0].name, "..hidden"));
    ctx.flags = RECOV_FLAG_STRICT_VERIFY;
    recover_dir_process(&ctx, block, 0, 1);
    assert(ctx.dir_entry_count == 1); /* bad CRC rejected even via direct dispatch */
    free(ctx.dir_entries[0].name); free(ctx.dir_entries);
    free(block);
    snprintf(path, sizeof(path), "%s/xattr/attr_0_1.txt", output); unlink(path);
    snprintf(path, sizeof(path), "%s/xattr", output); rmdir(path); rmdir(output);
    puts("metadata fork, attr array/record bounds, symlink lengths, dot names: PASS");
    return 0;
}
