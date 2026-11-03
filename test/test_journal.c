/* Exercise the real parser against native XFS regions and circular records. */
#include "../db/recover_journal.c"
#include <assert.h>

static int converted_root;
int recover_bmdr_walk(recovery_context_t *ctx, recovered_inode_t *ri,
                     struct xfs_bmdr_block *root, int size)
{
    (void)ctx;
    if (ri->ino == 321) {
        assert(size == 20 && be16_to_cpu(root->bb_level) == 1 && be16_to_cpu(root->bb_numrecs) == 1);
        __be64 ptr; memcpy(&ptr, (char *)root + 12, 8);
        assert(be64_to_cpu(ptr) == 18); converted_root++;
    }
    return 0;
}
int recover_output_inode(recovery_context_t *ctx, recovered_inode_t *ri)
{ (void)ctx; (void)ri; return 0; }
int recover_disk_lsn_lookup(recovery_context_t *ctx, xfs_ino_t ino, uint64_t *lsn)
{ (void)ctx; (void)ino; (void)lsn; return 0; }
int recover_ino_already_output(recovery_context_t *ctx, xfs_ino_t ino)
{ (void)ctx; (void)ino; return 0; }
int recover_is_live(recovery_context_t *ctx, xfs_ino_t ino, uint32_t *gen)
{ (void)ctx; (void)ino; (void)gen; return 0; }
void recover_live_revoke(recovery_context_t *ctx, xfs_ino_t ino) { (void)ctx; (void)ino; }
int recover_live_revoked(recovery_context_t *ctx, xfs_ino_t ino) { (void)ctx; (void)ino; return 0; }
void recover_keep_free_pieces(recovery_context_t *ctx, recovered_inode_t *ri) { (void)ctx; (void)ri; }
uint64_t recover_free_run(recovery_context_t *ctx, uint64_t blk, uint64_t len)
{ (void)ctx; (void)blk; return len; }
int recover_inode_reread(recovery_context_t *ctx, xfs_ino_t ino) { (void)ctx; (void)ino; return 0; }
void recover_evidence_size(recovery_context_t *ctx, xfs_ino_t ino, uint32_t gen,
			   uint64_t size, uint64_t lsn)
{ (void)ctx; (void)ino; (void)gen; (void)size; (void)lsn; }
void recover_sf_dir_parse(recovery_context_t *ctx, xfs_ino_t dir_ino,
			  const void *fork, int fork_size, int historical)
{ (void)ctx; (void)dir_ino; (void)fork; (void)fork_size; (void)historical; }
void recover_dir_harvest_logged(recovery_context_t *ctx, const void *buf, int bsize,
				int have_hdr)
{ (void)ctx; (void)buf; (void)bsize; (void)have_hdr; }
void recover_rmap_stale_block(recovery_context_t *ctx, void *buf) { (void)ctx; (void)buf; }
int recover_bmbt_process(recovery_context_t *ctx, struct xfs_btree_block *block,
			 xfs_agnumber_t agno, xfs_agblock_t agbno)
{ (void)ctx; (void)block; (void)agno; (void)agbno; return 0; }
void recover_progress(recovery_context_t *ctx, const char *fmt, ...)
{ (void)ctx; (void)fmt; }
int manifest_add_file(recovery_context_t *ctx, int type, xfs_ino_t ino,
                     const char *name, const char *path, uint64_t size)
{ (void)ctx; (void)type; (void)ino; (void)name; (void)path; (void)size; return 0; }

static char ops[70000];
static size_t used;
static uint32_t nops;
static void operation(uint32_t tid, unsigned flags, const void *data, size_t len)
{
    xlog_op_header_t h = { .oh_tid = cpu_to_be32(tid), .oh_len = cpu_to_be32(len),
        .oh_flags = flags, .oh_clientid = XFS_TRANSACTION };
    assert(used + sizeof(h) + len <= sizeof(ops));
    memcpy(ops + used, &h, sizeof(h)); used += sizeof(h);
    if (len) memcpy(ops + used, data, len);
    used += len; nops++;
}
static void start_items(uint32_t tid, unsigned items)
{
    xfs_trans_header_t th = { .th_magic = XFS_TRANS_HEADER_MAGIC, .th_num_items = items };
    operation(tid, XLOG_START_TRANS, NULL, 0);
    operation(tid, 0, &th, sizeof(th));
}
static void start(uint32_t tid) { start_items(tid, 1); }
static void inode_regions(uint32_t tid, uint32_t gen, int split)
{
    struct xfs_inode_log_format ilf = { .ilf_type = XFS_LI_INODE, .ilf_size = 3,
        .ilf_fields = XFS_ILOG_CORE | XFS_ILOG_DEXT, .ilf_dsize = 16, .ilf_ino = 123 };
    struct xfs_log_dinode ldi = { .di_magic = XFS_DINODE_MAGIC, .di_mode = S_IFREG | 0600,
        .di_version = 3, .di_format = XFS_DINODE_FMT_EXTENTS, .di_size = 100,
        .di_nextents = 1, .di_gen = gen };
    char extent[16] = {1, 2, 3, 4, 5};
    operation(tid, 0, &ilf, sizeof(ilf));
    operation(tid, 0, &ldi, sizeof(ldi));
    if (split) {
        operation(tid, XLOG_CONTINUE_TRANS, extent, 7);
        operation(tid, XLOG_WAS_CONT_TRANS | XLOG_END_TRANS, extent + 7, 9);
    } else operation(tid, 0, extent, sizeof(extent));
}
static void clear_snapshots(void)
{
    for (int b = 0; b < jinj_bucket_n; b++)
        for (int n = 0; n < jinj_buckets[b].nsnaps; n++) {
            free(jinj_buckets[b].snaps[n].dext_data);
            free(jinj_buckets[b].snaps[n].ddata);
        }
    jinj_bucket_n = 0; jinj_payload_bytes = 0;
    memset(jinj_index, 0, jinj_index_cap * sizeof(*jinj_index));
}
int main(void)
{
    struct xfs_mount mp = {0};
    recovery_context_t ctx = { .mp = &mp };
    /* Logged DBROOT is a full long-header BMBT root, not an inode bmdr. */
    mp.m_sb.sb_versionnum = XFS_SB_VERSION_5;
    char broot[XFS_BTREE_LBLOCK_CRC_LEN + 16] = {0};
    struct xfs_btree_block *br = (void *)broot;
    br->bb_magic = cpu_to_be32(XFS_BMAP_CRC_MAGIC);
    br->bb_level = cpu_to_be16(1); br->bb_numrecs = cpu_to_be16(1);
    br->bb_u.l.bb_owner = cpu_to_be64(321);
    __be64 pointer = cpu_to_be64(18);
    memcpy(broot + XFS_BTREE_LBLOCK_CRC_LEN + 8, &pointer, 8);
    struct jinj_snap_buf snapshot = { .di_mode = S_IFREG | 0600, .has_dext = 2,
        .di_format = XFS_DINODE_FMT_BTREE, .dext_data = broot, .dext_size = sizeof(broot) };
    emit_snap(&ctx, 321, &snapshot, 0, 0);
    assert(converted_root == 1);
    snapshot.dext_size = 4;
    emit_snap(&ctx, 321, &snapshot, 0, 0);
    assert(converted_root == 1); /* truncated root rejected */
    struct log_transaction transactions[LOG_MAX_TRANSACTIONS] = {0};
    FILE *report = tmpfile(); assert(report);
    start(17); inode_regions(17, 7, 1);
    process_log_ops(&ctx, report, transactions, ops, used, nops, 30);
    assert(jinj_bucket_n == 0); /* no commit: cannot inject */
    used = nops = 0;
    start(18); inode_regions(18, 8, 0);
    operation(18, XLOG_COMMIT_TRANS, NULL, 0);
    operation(17, XLOG_COMMIT_TRANS, NULL, 0);
    process_log_ops(&ctx, report, transactions, ops, used, nops, 40);
    assert(jinj_bucket_n == 2); /* same inode, distinct generations */
    struct jinj_bucket *b = jinj_bucket_find_or_alloc(123, 7);
    assert(b->nsnaps == 1 && b->snaps[0].dext_size == 16);
    assert(b->snaps[0].di_lsn == 40 && ((char *)b->snaps[0].dext_data)[4] == 5);
    clear_snapshots();

    /* Missing first fragment, even with commit, is rejected. */
    used = nops = 0; start(19);
    operation(19, XLOG_WAS_CONT_TRANS | XLOG_END_TRANS, "bad", 3);
    operation(19, XLOG_COMMIT_TRANS, NULL, 0);
    process_log_ops(&ctx, report, transactions, ops, used, nops, 50);
    assert(jinj_bucket_n == 0);

    /* A valid inode followed by a truncated item is not a valid transaction. */
    used = nops = 0; start_items(21, 2); inode_regions(21, 10, 0);
    operation(21, 0, "bad", 3);
    operation(21, XLOG_COMMIT_TRANS, NULL, 0);
    process_log_ops(&ctx, report, transactions, ops, used, nops, 50);
    assert(jinj_bucket_n == 0);

    /* A 64K iclog whose headers/data wrap at the end of the ring. Inode
     * data lies beyond 32K, requiring extended cycle-data restoration. */
    used = nops = 0; start_items(20, 4); /* CIL counts regions, not items */
    char filler[33000] = {0};
    uint16_t type = XFS_LI_BUF, regions = 1;
    memcpy(filler, &type, 2); memcpy(filler + 2, &regions, 2);
    operation(20, 0, filler, sizeof(filler));
    inode_regions(20, 9, 1); operation(20, XLOG_COMMIT_TRANS, NULL, 0);
    char header[1024] = {0};
    xlog_rec_header_t *h = (void *)header;
    h->h_magicno = cpu_to_be32(XLOG_HEADER_MAGIC_NUM);
    h->h_cycle = cpu_to_be32(3); h->h_version = cpu_to_be32(2);
    h->h_fmt = cpu_to_be32(XLOG_FMT); h->h_size = cpu_to_be32(65536);
    h->h_len = cpu_to_be32(used); h->h_num_logops = cpu_to_be32(nops);
    h->h_lsn = cpu_to_be64((3ULL << 32) | 255);
    for (size_t sector = 0; sector * 512 + 4 <= used; sector++) {
        __be32 *saved = sector < 64 ? h->h_cycle_data :
            ((xlog_rec_ext_header_t *)(header + 512))->xh_cycle_data;
        memcpy(&saved[sector % 64], ops + sector * 512, 4);
        memcpy(ops + sector * 512, &h->h_cycle, 4);
    }
    h->h_crc = journal_checksum(header, ops, used, 2);
    mp.m_sb.sb_versionnum = XFS_SB_VERSION_5;
    ctx.flags = RECOV_FLAG_STRICT_VERIFY;
    FILE *image = tmpfile(); assert(image);
    ctx.device_fd = ctx.log_fd = fileno(image);
    assert(ftruncate(ctx.device_fd, 128 * 1024) == 0);
    assert(pwrite(ctx.device_fd, header, 512, 128 * 1024 - 512) == 512);
    assert(pwrite(ctx.device_fd, header + 512, 512, 0) == 512);
    assert(pwrite(ctx.device_fd, ops, used, 512) == (ssize_t)used);
    assert(scan_journal_window(&ctx, report, 0, 128 * 1024, "test") == 1);
    assert(jinj_bucket_n == 1);
    b = jinj_bucket_find_or_alloc(123, 9);
    assert(b->nsnaps == 1 && b->snaps[0].has_dext);
    assert(b->snaps[0].dext_size == 16);
    clear_snapshots();
    char poison = 0x55;
    assert(pwrite(ctx.device_fd, &poison, 1, 512 + 100) == 1);
    assert(scan_journal_window(&ctx, report, 0, 128 * 1024, "bad-crc") == 1);
    assert(jinj_bucket_n == 0 && ctx.stats.crc_mismatches == 1);
    /* No log size limit: the same record at the end of a 640 MiB log
     * (beyond the old 512 MiB cut-off), wrapping to its start. */
    clear_snapshots();
    assert(pwrite(ctx.device_fd, ops + 100, 1, 512 + 100) == 1);   /* undo the poison */
    {
        uint64_t big = 640ULL << 20;
        char *copy = malloc(used); assert(copy);
        assert(pread(ctx.device_fd, copy, used, 512) == (ssize_t)used);
        assert(ftruncate(ctx.device_fd, 0) == 0 && ftruncate(ctx.device_fd, big) == 0);
        assert(pwrite(ctx.device_fd, header, 512, big - 512) == 512);
        assert(pwrite(ctx.device_fd, header + 512, 512, 0) == 512);
        assert(pwrite(ctx.device_fd, copy, used, 512) == (ssize_t)used);
        free(copy);
        assert(scan_journal_window(&ctx, report, 0, big, "big") == 1);
        assert(jinj_bucket_n == 1);
        assert(jinj_bucket_find(123, 9) && !jinj_bucket_find(123, 10));
        clear_snapshots();
        /* a log that is not sector sized is rejected */
        assert(scan_journal_window(&ctx, report, 0, big - 7, "odd") == -1);
    }
    /* many candidate buckets: the index grows instead of dropping */
    for (uint32_t i = 1; i <= 20000; i++)
        assert(jinj_bucket_find_or_alloc(1000 + i, 1));
    assert(jinj_bucket_n == 20000 && jinj_bucket_find(1000 + 777, 1)->ino == 1777);
    journal_resolve_snapshots(&ctx);   /* frees everything */
    assert(jinj_bucket_n == 0);
    for (int i = 0; i < LOG_MAX_TRANSACTIONS; i++) free_transaction(&transactions[i]);
    fclose(image); fclose(report);
    puts("journal commit, transaction isolation, generations, fragments, wrap, extended headers: PASS");
    return 0;
}
