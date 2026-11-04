/* XFS journal salvage. Only committed, completely assembled inode items
 * are candidates. Log operations are keyed by transaction id and continued
 * regions can span records or the end of the circular journal. */
#include "recover.h"
#include "recover_util.h"
#include <errno.h>
#include <unistd.h>
#include <sys/stat.h>

struct journal_inode_snapshot {
    xfs_ino_t ino;
    uint16_t di_mode, di_flags;
    uint32_t di_gen, di_nlink;
    uint64_t di_size, di_nblocks, di_nextents, di_lsn;
    int di_format, has_dext, has_ddata;
    void *dext_data, *ddata;
    uint32_t dext_size, ddata_size;
};
static void journal_inject_inode(recovery_context_t *, struct journal_inode_snapshot *);

#define LOG_MAX_TRANSACTIONS 128
/* Only inode items are kept (other items are counted and dropped as they
 * stream past), so these bound inode payload, not transaction size. */
#define LOG_MAX_TX_BYTES (256U * 1024 * 1024)
#define LOG_MAX_REGION   (4U * 1024 * 1024)
#define LOG_MAX_REGIONS  (1U << 20)
struct log_region { char *data; uint32_t len; };
struct log_transaction {
    uint32_t tid;
    int used, continued, nr, cap;
    size_t bytes;
    struct log_region *regions;      /* [0] trans header, then inode items */
    struct log_region pend;          /* region being assembled */
    int has_pend, bad, keep, buf_pending;
    uint32_t nregions, items, remaining;
};
struct log_record { uint64_t pos; uint64_t lsn; };

static void free_transaction(struct log_transaction *tx)
{
    for (int i = 0; i < tx->nr; i++) free(tx->regions[i].data);
    free(tx->regions);
    free(tx->pend.data);
    memset(tx, 0, sizeof(*tx));
}

static int keep_region(struct log_transaction *tx, struct log_region *r)
{
    if (tx->nr == tx->cap) {
        int cap = tx->cap ? tx->cap * 2 : 32;
        void *p = realloc(tx->regions, cap * sizeof(*tx->regions));
        if (!p) return -1;
        tx->regions = p; tx->cap = cap;
    }
    tx->regions[tx->nr++] = *r;
    *r = (struct log_region){0};
    return 0;
}

static int log_buf_interesting(const char *data)
{
    switch (get_unaligned_be32((void *)data)) {
    case XFS_DIR3_DATA_MAGIC: case XFS_DIR3_BLOCK_MAGIC:
    case XFS_DIR2_DATA_MAGIC: case XFS_DIR2_BLOCK_MAGIC:
    case XFS_RMAP_CRC_MAGIC:  case XFS_BMAP_CRC_MAGIC:
        return 1;
    }
    return 0;
}

/* A region is complete: classify it.  Region 0 is the transaction header;
 * afterwards each item starts with a format region giving its type and
 * region count.  Only inode items are retained. */
static int finish_region(struct log_transaction *tx)
{
    struct log_region *r = &tx->pend;
    int keep = 0;
    tx->has_pend = 0;
    if (tx->nregions++ == 0) {
        keep = 1;
    } else if (tx->remaining == 0) {
        uint16_t type, count;
        if (r->len < 4) { tx->bad = 1; goto drop; }
        memcpy(&type, r->data, 2); memcpy(&count, r->data + 2, 2);
        if (!count) { tx->bad = 1; goto drop; }
        tx->items++;
        tx->remaining = count - 1;
        /* buffer items are kept provisionally; their first data region
         * decides (see below) */
        tx->keep = keep = (type == XFS_LI_INODE || type == XFS_LI_BUF) && count >= 2;
        tx->buf_pending = type == XFS_LI_BUF && keep;
    } else {
        tx->remaining--;
        keep = tx->keep;
        if (tx->buf_pending) {
            /* A logged buffer is worth keeping only if it is a directory,
             * rmapbt or BMBT block (names and mappings of deleted files).
             * Without its first chunk the type is unknown: keep it. */
            struct log_region *fmt = &tx->regions[tx->nr - 1];
            xfs_buf_log_format_t blf = {0};
            memcpy(&blf, fmt->data, min((size_t)fmt->len, sizeof(blf)));
            tx->buf_pending = 0;
            if ((blf.blf_data_map[0] & 1) && r->len >= 4 &&
                !log_buf_interesting(r->data)) {
                tx->keep = keep = 0;
                tx->bytes -= fmt->len;
                free(fmt->data);
                tx->nr--;
            }
        }
    }
    if (keep)
        return keep_region(tx, r);
drop:
    tx->bytes -= r->len;
    free(r->data);
    *r = (struct log_region){0};
    return 0;
}

static int append_region(struct log_transaction *tx, const char *data,
                         uint32_t len, uint8_t flags)
{
    int continuation = !!(flags & XLOG_WAS_CONT_TRANS);
    if (continuation != tx->continued || len > LOG_MAX_TX_BYTES - tx->bytes)
        return -1;
    if (!continuation) {
        if (tx->has_pend && finish_region(tx)) return -1;
        if (tx->nregions >= LOG_MAX_REGIONS) return -1;
        tx->has_pend = 1;
    }
    if (!tx->has_pend) return -1;
    struct log_region *r = &tx->pend;
    if (len > LOG_MAX_REGION - r->len) return -1;
    char *p = realloc(r->data, r->len + len + 1);
    if (!p) return -1;
    r->data = p;
    memcpy(p + r->len, data, len);
    r->len += len; tx->bytes += len;
    tx->continued = !!(flags & XLOG_CONTINUE_TRANS);
    if (flags & XLOG_END_TRANS) tx->continued = 0;
    return 0;
}

/* Rebuild a logged metadata buffer from its dirty chunks and mine it:
 * directory blocks give (historical) names, rmapbt and BMBT leaves give
 * mappings of deleted files.  Chunks that were not logged stay zero, so
 * directories are scanned entry by entry rather than walked. */
static void journal_buffer_item(recovery_context_t *ctx, struct log_region *r,
                                int count)
{
    xfs_buf_log_format_t blf = {0};
    int bsize = ctx->mp->m_sb.sb_blocksize;
    int dirbsize = bsize << ctx->mp->m_sb.sb_dirblklog;
    if (r[0].len < offsetof(xfs_buf_log_format_t, blf_data_map))
        return;
    memcpy(&blf, r[0].data, min((size_t)r[0].len, sizeof(blf)));
    /* one filesystem block, or one (multi-block) directory block */
    if (blf.blf_len * BBSIZE == (unsigned)dirbsize)
        bsize = dirbsize;
    if ((blf.blf_flags & XFS_BLF_CANCEL) || blf.blf_len * BBSIZE != (unsigned)bsize ||
        blf.blf_map_size > XFS_BLF_DATAMAP_SIZE)
        return;
    char *buf = calloc(1, bsize);
    if (!buf)
        return;
    int region = 1, chunks = bsize / XFS_BLF_CHUNK;
    for (int c = 0; c < chunks && region < count; ) {
        if (!(blf.blf_data_map[c / 32] & (1U << (c % 32)))) { c++; continue; }
        int run = 0;
        while (c + run < chunks && (blf.blf_data_map[(c + run) / 32] & (1U << ((c + run) % 32))))
            run++;
        size_t want = (size_t)run * XFS_BLF_CHUNK;
        memcpy(buf + c * XFS_BLF_CHUNK, r[region].data, min(want, (size_t)r[region].len));
        region++;
        c += run;
    }
    if (blf.blf_data_map[0] & 1) {
        uint32_t magic = get_unaligned_be32(buf);
        if (magic == XFS_RMAP_CRC_MAGIC && bsize == (int)ctx->mp->m_sb.sb_blocksize)
            recover_rmap_stale_block(ctx, buf);
        else if (magic == XFS_BMAP_CRC_MAGIC && bsize == (int)ctx->mp->m_sb.sb_blocksize)
            recover_bmbt_process(ctx, (struct xfs_btree_block *)buf, 0, 0);
    }
    recover_dir_harvest_logged(ctx, buf, bsize, (blf.blf_data_map[0] & 1));
    free(buf);
}

static void commit_transaction(recovery_context_t *ctx, FILE *report,
                               struct log_transaction *tx, uint64_t lsn)
{
    if (tx->continued || (tx->has_pend && finish_region(tx)) || tx->bad ||
        tx->remaining || tx->nr < 1 ||
        tx->regions[0].len < sizeof(xfs_trans_header_t)) return;
    xfs_trans_header_t th;
    memcpy(&th, tx->regions[0].data, sizeof(th));
    if (th.th_magic != XFS_TRANS_HEADER_MAGIC) return;
    /* CIL checkpoints record the number of iovecs here, whereas older
     * transaction headers count items. Neither includes the trans header. */
    if (th.th_num_items != tx->items && th.th_num_items != tx->nregions - 1) return;
    for (int n = 1; n < tx->nr; ) {
        struct log_region *r = &tx->regions[n];
        uint16_t type, count;
        if (r->len < 4) break;
        memcpy(&type, r->data, 2); memcpy(&count, r->data + 2, 2);
        /* *_size is the number of regions, NOT a byte size. */
        if (!count || count > tx->nr - n) break;
        if (type == XFS_LI_BUF && count >= 2) {
            journal_buffer_item(ctx, &tx->regions[n], count);
            n += count;
            continue;
        }
        if (type == XFS_LI_INODE && count >= 2) {
            struct xfs_inode_log_format ilf = {0};
            if (r->len == sizeof(ilf)) memcpy(&ilf, r->data, sizeof(ilf));
            else if (r->len == sizeof(struct xfs_inode_log_format_32)) {
                struct xfs_inode_log_format_32 old;
                memcpy(&old, r->data, sizeof(old));
                ilf.ilf_ino = old.ilf_ino; ilf.ilf_fields = old.ilf_fields;
                ilf.ilf_dsize = old.ilf_dsize;
            } else { n += count; continue; }
            struct log_region *core = &tx->regions[n + 1];
            struct xfs_log_dinode ldi = {0};
            if (core->len < xfs_log_dinode_size(2) ||
                core->len > sizeof(ldi)) { n += count; continue; }
            memcpy(&ldi, core->data, core->len);
            if (ldi.di_magic != XFS_DINODE_MAGIC ||
                ldi.di_version < 1 || ldi.di_version > 3 ||
                core->len < xfs_log_dinode_size(ldi.di_version) ||
                !(ilf.ilf_fields & XFS_ILOG_CORE) || ldi.di_size < 0) {
                n += count; continue;
            }
            struct journal_inode_snapshot snap = {
                .ino = ilf.ilf_ino, .di_mode = ldi.di_mode,
                .di_size = ldi.di_size, .di_nblocks = ldi.di_nblocks,
                .di_nextents = ldi.di_nextents, .di_format = ldi.di_format,
                .di_flags = ldi.di_flags, .di_gen = ldi.di_gen,
                /* V1 cores keep a 16-bit count elsewhere; treat as linked */
                .di_nlink = ldi.di_version >= 2 ? ldi.di_nlink : 1,
                /* Commit LSN orders snapshots; di_lsn is a flush LSN. */
                .di_lsn = lsn,
            };
            if (ldi.di_version == 3 && (ldi.di_flags2 & (1ULL << 4)))
                memcpy(&snap.di_nextents, core->data + 24, 8);
            /* the fork region is ilf_dsize bytes, padded to 4 for LOCAL */
            if (count >= 3 && tx->regions[n + 2].len >= ilf.ilf_dsize &&
                tx->regions[n + 2].len <= roundup(ilf.ilf_dsize, 4)) {
                struct log_region forkr = { tx->regions[n + 2].data, ilf.ilf_dsize };
                struct log_region *fork = &forkr;
                if ((ilf.ilf_fields & XFS_ILOG_DEXT) &&
                    !(fork->len % sizeof(xfs_bmbt_rec_t)) &&
                    snap.di_nextents == fork->len / sizeof(xfs_bmbt_rec_t)) {
                    snap.has_dext = 1; snap.dext_data = fork->data;
                    snap.dext_size = fork->len;
                } else if ((ilf.ilf_fields & XFS_ILOG_DBROOT) &&
                           ldi.di_format == XFS_DINODE_FMT_BTREE &&
                           fork->len >= sizeof(struct xfs_bmdr_block)) {
                    snap.has_dext = 2; /* full in-memory BMBT root, still in disk byte order */
                    snap.dext_data = fork->data; snap.dext_size = fork->len;
                } else if ((ilf.ilf_fields & XFS_ILOG_DDATA) &&
                           snap.di_size <= fork->len) {
                    snap.has_ddata = 1; snap.ddata = fork->data;
                    snap.ddata_size = fork->len;
                }
            }
            if (S_ISREG(snap.di_mode) && snap.di_size > 0)
                recover_evidence_size(ctx, snap.ino, snap.di_gen, snap.di_size, lsn);
            /* A logged short-form directory keeps the names of entries
             * whose directory inode has since been freed and zeroed. */
            if (S_ISDIR(snap.di_mode) && snap.has_ddata &&
                snap.di_format == XFS_DINODE_FMT_LOCAL)
                recover_sf_dir_parse(ctx, snap.ino, snap.ddata,
                                     (int)min(snap.di_size, (uint64_t)snap.ddata_size), 1);
            fprintf(report, "committed inode=%llu gen=%u lsn=%llx data=%u mode=%o format=%d kind=%d size=%llu\n",
                    (unsigned long long)snap.ino, snap.di_gen,
                    (unsigned long long)lsn, snap.dext_size + snap.ddata_size,
                    snap.di_mode, snap.di_format, snap.has_dext, (unsigned long long)snap.di_size);
            journal_inject_inode(ctx, &snap);
        }
        n += count;
    }
}

static void process_log_ops(recovery_context_t *ctx, FILE *report,
                            struct log_transaction *transactions,
                            const char *data, size_t len, uint32_t num_ops,
                            uint64_t lsn)
{
    size_t pos = 0;
    for (uint32_t i = 0; i < num_ops; i++) {
        xlog_op_header_t op;
        if (len - pos < sizeof(op)) return;
        memcpy(&op, data + pos, sizeof(op)); pos += sizeof(op);
        uint32_t bytes = be32_to_cpu(op.oh_len), tid = be32_to_cpu(op.oh_tid);
        if (bytes > len - pos) return;
        struct log_transaction *tx = NULL, *empty = NULL;
        for (int j = 0; j < LOG_MAX_TRANSACTIONS; j++) {
            if (transactions[j].used && transactions[j].tid == tid) tx = &transactions[j];
            if (!transactions[j].used && !empty) empty = &transactions[j];
        }
        if (op.oh_clientid != XFS_TRANSACTION) { pos += bytes; continue; }
        if (op.oh_flags & XLOG_START_TRANS) {
            if (tx) free_transaction(tx);
            else tx = empty;
            if (tx) { tx->used = 1; tx->tid = tid; }
        } else if (tx && (op.oh_flags & XLOG_COMMIT_TRANS)) {
            if (!bytes) commit_transaction(ctx, report, tx, lsn);
            free_transaction(tx);
        } else if (tx && bytes) {
            size_t memory = 0;
            for (int j = 0; j < LOG_MAX_TRANSACTIONS; j++) memory += transactions[j].bytes;
            if (memory + bytes > 512U * 1024 * 1024) { free_transaction(tx); pos += bytes; continue; }
            if (op.oh_flags & ~(XLOG_CONTINUE_TRANS | XLOG_WAS_CONT_TRANS | XLOG_END_TRANS) ||
                append_region(tx, data + pos, bytes, op.oh_flags))
                free_transaction(tx);
        }
        pos += bytes;
    }
}

static int record_compare(const void *a, const void *b)
{
    const struct log_record *ra = a, *rb = b;
    return ra->lsn < rb->lsn ? -1 : ra->lsn > rb->lsn;
}

/* Read len bytes at ring offset pos of the log [off, off + size),
 * continuing at the start of the log when the end is reached. */
static int ring_read(int fd, char *dst, uint64_t off, uint64_t size,
                     uint64_t pos, size_t len)
{
    pos %= size;
    size_t first = min((uint64_t)len, size - pos);
    if (pread(fd, dst, first, (off_t)(off + pos)) != (ssize_t)first ||
        (first < len && pread(fd, dst + first, len - first, (off_t)off) !=
         (ssize_t)(len - first))) {
        recover_read_errors++;
        return -1;
    }
    return 0;
}

static __le32 journal_checksum(char *header, const char *data, uint32_t bytes, int version)
{
    uint32_t crc = xfs_start_cksum_safe(header, sizeof(xlog_rec_header_t),
                                       offsetof(xlog_rec_header_t, h_crc));
    if (version == 2)
        for (uint32_t i = 1; i < (bytes + XLOG_HEADER_CYCLE_SIZE - 1) / XLOG_HEADER_CYCLE_SIZE; i++)
            crc = crc32c(crc, header + i * BBSIZE, sizeof(xlog_rec_ext_header_t));
    return xfs_end_cksum(crc32c(crc, data, bytes));
}

#define LOG_SCAN_WINDOW (16U * 1024 * 1024)

/* Two passes over the log [off, off + len): first find every record header
 * (one 512-byte sector each), then process the records in LSN order,
 * reading each one from the device.  Memory is bounded by the number of
 * records, not the log size, so multi-GiB logs are scanned completely. */
static int scan_journal_window(recovery_context_t *ctx, FILE *report,
                               off_t off, size_t len, const char *label)
{
    (void)label;
    int fd = ctx->log_fd;
    if (len < BBSIZE || len % BBSIZE)
        return -1;
    char *win = malloc(LOG_SCAN_WINDOW);
    struct log_transaction *transactions = calloc(LOG_MAX_TRANSACTIONS, sizeof(*transactions));
    struct log_record *records = NULL;
    size_t nr = 0, cap = 0;
    int ret = -1;
    if (!win || !transactions)
        goto done;
    for (uint64_t base = 0; base < len; base += LOG_SCAN_WINDOW) {
        size_t want = min((uint64_t)LOG_SCAN_WINDOW, len - base);
        if (pread(fd, win, want, off + base) != (ssize_t)want) {
            /* a bad sector must not cost the rest of the log: only the
             * records it holds are lost */
            for (size_t b = 0; b < want; b += 4096) {
                size_t n = min((size_t)4096, want - b);
                if (pread(fd, win + b, n, off + base + b) != (ssize_t)n) {
                    memset(win + b, 0, n);
                    recover_read_errors++;
                }
            }
        }
        for (size_t pos = 0; pos + BBSIZE <= want; pos += BBSIZE) {
            xlog_rec_header_t h;
            memcpy(&h, win + pos, sizeof(h));
            if (be32_to_cpu(h.h_magicno) != XLOG_HEADER_MAGIC_NUM ||
                be32_to_cpu(h.h_fmt) != XLOG_FMT ||
                memcmp(&h.h_fs_uuid, &ctx->mp->m_sb.sb_uuid, sizeof(uuid_t))) continue;
            uint32_t bytes = be32_to_cpu(h.h_len), version = be32_to_cpu(h.h_version);
            uint32_t size = be32_to_cpu(h.h_size);
            if (!bytes || bytes > 256 * 1024 || (version != 1 && version != 2) ||
                (version == 2 && (!size || size > 256 * 1024))) continue;
            if (nr == cap) {
                size_t c = cap ? cap * 2 : 4096;
                void *p = realloc(records, c * sizeof(*records));
                if (!p) goto done;
                records = p; cap = c;
            }
            records[nr++] = (struct log_record){ base + pos, be64_to_cpu(h.h_lsn) };
        }
    }
    free(win);
    win = NULL;
    qsort(records, nr, sizeof(*records), record_compare);
    for (size_t i = 0; i < nr; i++) {
        xlog_rec_header_t h;
        if (ring_read(fd, (char *)&h, off, len, records[i].pos, sizeof(h)))
            continue;
        uint32_t bytes = be32_to_cpu(h.h_len), size = be32_to_cpu(h.h_size);
        size_t headers = be32_to_cpu(h.h_version) == 2 ?
            max(1U, (size + XLOG_HEADER_CYCLE_SIZE - 1) / XLOG_HEADER_CYCLE_SIZE) : 1;
        size_t header_bytes = headers * BBSIZE;
        if (header_bytes + bytes > len || bytes > headers * XLOG_HEADER_CYCLE_SIZE) continue;
        char *header = malloc(header_bytes), *data = malloc(bytes);
        if (!header || !data ||
            ring_read(fd, header, off, len, records[i].pos, header_bytes) ||
            ring_read(fd, data, off, len, records[i].pos + header_bytes, bytes)) {
            free(header); free(data); continue;
        }
        if ((h.h_crc || xfs_sb_version_hascrc(&ctx->mp->m_sb)) &&
            h.h_crc != journal_checksum(header, data, bytes, be32_to_cpu(h.h_version))) {
            ctx->stats.crc_mismatches++;
            if (ctx->flags & RECOV_FLAG_STRICT_VERIFY) {
                for (int t = 0; t < LOG_MAX_TRANSACTIONS; t++) free_transaction(&transactions[t]);
                free(header); free(data); continue;
            }
        }
        /* h_len is DATA bytes; headers must not be subtracted.  Restore
         * every sector, including a short last sector and extended headers. */
        for (uint32_t sector = 0; (size_t)sector * BBSIZE + 4 <= bytes; sector++) {
            unsigned int group = sector / 64, index = sector % 64;
            const __be32 *saved = group ?
                ((xlog_rec_ext_header_t *)(header + group * BBSIZE))->xh_cycle_data :
                ((xlog_rec_header_t *)header)->h_cycle_data;
            memcpy(data + sector * BBSIZE, &saved[index], 4);
        }
        process_log_ops(ctx, report, transactions, data, bytes,
                        be32_to_cpu(h.h_num_logops), records[i].lsn);
        free(header); free(data);
        if (i % 1024 == 0)
            recover_progress(ctx, "  journal record %zu / %zu", i + 1, nr);
    }
    ret = (int)min(nr, (size_t)INT_MAX);
done:
    if (transactions)
        for (int i = 0; i < LOG_MAX_TRANSACTIONS; i++) free_transaction(&transactions[i]);
    free(transactions); free(records); free(win);
    return ret;
}

/* Keep committed candidates separated by inode generation. A bounded set of
 * recent snapshots allows choosing a payload before a later core-only delete.
 * These are salvage versions; no source metadata is ever replayed or modified. */
#define MAX_JINJ_PER_INO   8
struct jinj_snap_buf {
	uint32_t di_gen, di_nlink;
	uint16_t di_flags;
	uint64_t  di_lsn;
	uint16_t  di_mode;
	uint64_t  di_size;
	uint64_t  di_nextents;
	int       di_format;
	int       has_dext;
	void     *dext_data;     /* malloc'd copy */
	uint32_t  dext_size;
	int       has_ddata;
	void     *ddata;         /* malloc'd copy */
	uint32_t  ddata_size;
};
struct jinj_bucket {
	xfs_ino_t ino;
	uint32_t generation;
	int       nsnaps;
	struct jinj_snap_buf snaps[MAX_JINJ_PER_INO];
};
/* One bucket per (inode, generation) seen in committed log items; open
 * addressing index of bucket number + 1, grown at 50% load. */
static struct jinj_bucket *jinj_buckets;
static size_t jinj_bucket_cap;
static uint32_t *jinj_index;
static size_t jinj_index_cap;
static int jinj_bucket_n = 0;
static size_t jinj_payload_bytes;
#define MAX_JINJ_PAYLOAD (1024ULL * 1024 * 1024)

static size_t
jinj_slot(xfs_ino_t ino, uint32_t generation, size_t cap)
{
	uint64_t h = ino ^ ((uint64_t)generation << 32);
	h ^= h >> 33; h *= 0xff51afd7ed558ccdULL; h ^= h >> 33;
	return h & (cap - 1);
}

static int
jinj_reindex(size_t cap)
{
	uint32_t *idx = calloc(cap, sizeof(*idx));
	if (!idx)
		return -1;
	for (int b = 0; b < jinj_bucket_n; b++) {
		size_t slot = jinj_slot(jinj_buckets[b].ino, jinj_buckets[b].generation, cap);
		while (idx[slot])
			slot = (slot + 1) & (cap - 1);
		idx[slot] = b + 1;
	}
	free(jinj_index);
	jinj_index = idx;
	jinj_index_cap = cap;
	return 0;
}

static struct jinj_bucket *
jinj_bucket_find_or_alloc(xfs_ino_t ino, uint32_t generation)
{
	if ((size_t)jinj_bucket_n * 2 >= jinj_index_cap &&
	    jinj_reindex(jinj_index_cap ? jinj_index_cap * 2 : 4096))
		return NULL;
	size_t slot = jinj_slot(ino, generation, jinj_index_cap);
	while (jinj_index[slot]) {
		struct jinj_bucket *b = &jinj_buckets[jinj_index[slot] - 1];
		if (b->ino == ino && b->generation == generation) return b;
		slot = (slot + 1) & (jinj_index_cap - 1);
	}
	if ((size_t)jinj_bucket_n == jinj_bucket_cap) {
		size_t cap = jinj_bucket_cap ? jinj_bucket_cap * 2 : 1024;
		void *p = realloc(jinj_buckets, cap * sizeof(*jinj_buckets));
		if (!p) return NULL;
		jinj_buckets = p;
		jinj_bucket_cap = cap;
	}
	struct jinj_bucket *b = &jinj_buckets[jinj_bucket_n];
	memset(b, 0, sizeof(*b));
	b->ino = ino; b->generation = generation;
	jinj_index[slot] = ++jinj_bucket_n;
	return b;
}

static struct jinj_bucket *
jinj_bucket_find(xfs_ino_t ino, uint32_t generation)
{
	if (!jinj_index_cap)
		return NULL;
	size_t slot = jinj_slot(ino, generation, jinj_index_cap);
	while (jinj_index[slot]) {
		struct jinj_bucket *b = &jinj_buckets[jinj_index[slot] - 1];
		if (b->ino == ino && b->generation == generation) return b;
		slot = (slot + 1) & (jinj_index_cap - 1);
	}
	return NULL;
}

static void
journal_inject_inode(recovery_context_t *ctx,
		     struct journal_inode_snapshot *snap)
{
	if (snap->ino == 0) return;
	if ((uint64_t)snap->dext_size + snap->ddata_size > MAX_JINJ_PAYLOAD - jinj_payload_bytes) {
		fprintf(stderr, "journal candidate payload limit (1 GiB) reached; candidate skipped\n");
		return;
	}
	(void)ctx;

	struct jinj_bucket *b = jinj_bucket_find_or_alloc(snap->ino, snap->di_gen);
	if (!b)
		return;
	if (b->nsnaps >= MAX_JINJ_PER_INO) {
		/* Drop oldest (= snaps[0]) to keep the most recent N — payloads
		 * are malloc'd, so free first. */
		jinj_payload_bytes -= b->snaps[0].dext_size + b->snaps[0].ddata_size;
		if (b->snaps[0].dext_data) free(b->snaps[0].dext_data);
		if (b->snaps[0].ddata)     free(b->snaps[0].ddata);
		memmove(&b->snaps[0], &b->snaps[1],
			sizeof(b->snaps[0]) * (MAX_JINJ_PER_INO - 1));
		b->nsnaps = MAX_JINJ_PER_INO - 1;
	}

	struct jinj_snap_buf *s = &b->snaps[b->nsnaps];
	memset(s, 0, sizeof(*s));
	s->di_gen = snap->di_gen;
	s->di_nlink = snap->di_nlink;
	s->di_flags = snap->di_flags;
	s->di_lsn      = snap->di_lsn;
	s->di_mode     = snap->di_mode;
	s->di_size     = snap->di_size;
	s->di_nextents = snap->di_nextents;
	s->di_format   = snap->di_format;
	if (snap->has_dext && snap->dext_data && snap->dext_size > 0) {
		s->dext_data = malloc(snap->dext_size);
		if (s->dext_data) {
			memcpy(s->dext_data, snap->dext_data, snap->dext_size);
			s->dext_size = snap->dext_size;
			s->has_dext  = snap->has_dext;
		}
	}
	if (snap->has_ddata && snap->ddata && snap->ddata_size > 0) {
		s->ddata = malloc(snap->ddata_size);
		if (s->ddata) {
			memcpy(s->ddata, snap->ddata, snap->ddata_size);
			s->ddata_size = snap->ddata_size;
			s->has_ddata  = 1;
		}
	}
	jinj_payload_bytes += s->dext_size + s->ddata_size;
	b->nsnaps++;
}

/* Have any blocks of this journal mapping been reallocated since?  Freeing
 * reached the disk (the inode is not merely revoked, and the rmapbt does not
 * still give it blocks: then only the inode itself was destroyed), so an
 * allocated block inside the file belongs to someone else now, or to a
 * surviving reflink. */
static int
snap_blocks_reused(recovery_context_t *ctx, recovered_inode_t *ri)
{
	struct xfs_mount *mp = ctx->mp;
	uint64_t bsize = mp->m_sb.sb_blocksize;

	if (ri->is_rt || recover_live_revoked(ctx, ri->ino) ||
	    ino_lsn_map_lookup(&ctx->rmap_owners, ri->ino, NULL))
		return 0;
	for (int i = 0; i < ri->n_extents; i++) {
		recovered_extent_t *ex = &ri->extents[i];
		uint64_t linear, len = ex->blockcount;
		if (ex->flag != XFS_EXT_NORM || ex->startoff * bsize >= ri->di_size)
			continue;
		len = min(len, (ri->di_size - ex->startoff * bsize + bsize - 1) / bsize);
		if (!recover_extent_device_block(mp, ex->startblock, len, 0, &linear))
			continue;
		while (len) {
			uint64_t run = recover_free_run(ctx, linear, len);
			if (!run)
				return 1;
			linear += run;
			len -= run;
		}
	}
	return 0;
}

/* Older content of a live inode (prior_size != 0): keep what lies inside the
 * old size and is free now.  Blocks past it are preallocation trimmed at
 * close, which every written file has.  Returns the number of pieces left. */
static int
snap_keep_prior(recovery_context_t *ctx, recovered_inode_t *ri, uint64_t prior_size)
{
	uint64_t bsize = ctx->mp->m_sb.sb_blocksize, eof = (prior_size + bsize - 1) / bsize;
	int n = 0, data = 0;

	for (int i = 0; i < ri->n_extents; i++) {
		recovered_extent_t ex = ri->extents[i];
		if (ex.flag != XFS_EXT_NORM || ex.startoff >= eof)
			continue;
		ex.blockcount = min(ex.blockcount, eof - ex.startoff);
		ri->extents[n++] = ex;
	}
	ri->n_extents = n;
	ri->nextents = n;
	ri->di_size = prior_size;
	recover_keep_free_pieces(ctx, ri);
	for (int i = 0; i < ri->n_extents; i++)
		data += ri->extents[i].flag == XFS_EXT_NORM;
	ri->nextents = ri->n_extents;
	return data;
}

/* Emit a separate generation/LSN-qualified candidate.  Returns 1 if a prior
 * version (prior_size != 0) was written. */
static int
emit_snap(recovery_context_t *ctx, xfs_ino_t ino,
	  struct jinj_snap_buf *s, int is_replay, uint64_t prior_size)
{
	int wrote_prior = 0;
	/* Skip non-regular for now */
	if (!S_ISREG(s->di_mode) && !S_ISLNK(s->di_mode)) return 0;

	recovered_inode_t *ri = calloc(1, sizeof(*ri));
	if (!ri) return 0;
	ri->ino       = ino;
	ri->di_mode   = s->di_mode;
	ri->di_size   = s->di_size;
	ri->del_tier  = is_replay ? DEL_NONE : DEL_HIGH;
	ri->fmt       = s->di_format;
	ri->nextents  = min((uint64_t)s->di_nextents, (uint64_t)INT_MAX);
	ri->di_lsn    = s->di_lsn;
	ri->from_journal = 1;
	ri->generation = s->di_gen;
	ri->is_rt = !!(s->di_flags & XFS_DIFLAG_REALTIME);

	if (s->has_dext == 2) {
        /* DBROOT logs if_broot, including the long BMBT header. It is
         * not the compact bmdr root stored inside a disk inode. Convert
         * only after bounds checks; libxfs conversion asserts on damage. */
        struct xfs_btree_block *root = s->dext_data;
        int hdr = XFS_BMBT_BLOCK_LEN(ctx->mp);
        ri->mapping_incomplete = 1;
        if (s->dext_size >= (unsigned)hdr) {
            uint32_t magic = be32_to_cpu(root->bb_magic);
            unsigned n = be16_to_cpu(root->bb_numrecs);
            unsigned level = be16_to_cpu(root->bb_level);
            unsigned capacity = (s->dext_size - hdr) / 16;
            int crc = xfs_sb_version_hascrc(&ctx->mp->m_sb);
            if (n && n <= capacity && level && level <= RECOV_BTREE_MAXLEVEL &&
                magic == (crc ? XFS_BMAP_CRC_MAGIC : XFS_BMAP_MAGIC) &&
                (!crc || (!memcmp(&root->bb_u.l.bb_uuid, &ctx->mp->m_sb.sb_meta_uuid, sizeof(uuid_t)) &&
                          be64_to_cpu(root->bb_u.l.bb_owner) == ino))) {
                unsigned bytes = sizeof(struct xfs_bmdr_block) + n * 16;
                struct xfs_bmdr_block *compact = calloc(1, bytes);
                if (compact) {
                    compact->bb_level = root->bb_level; compact->bb_numrecs = root->bb_numrecs;
                    memcpy((char *)compact + sizeof(*compact), (char *)root + hdr, n * 8);
                    memcpy((char *)compact + sizeof(*compact) + n * 8,
                           (char *)root + hdr + capacity * 8, n * 8);
                    ri->mapping_incomplete = 0;
                    recover_bmdr_walk(ctx, ri, compact, bytes);
                    free(compact);
                }
            }
        }
	} else if (s->has_dext && s->dext_size > 0) {
		int nrecs = s->dext_size / sizeof(xfs_bmbt_rec_t);
		if (nrecs > 0) {
			ri->extents = calloc(nrecs, sizeof(*ri->extents));
			if (!ri->extents) ri->mapping_incomplete = 1;
			if (ri->extents) {
				xfs_bmbt_rec_t *recs = (xfs_bmbt_rec_t *)s->dext_data;
				int i;
				for (i = 0; i < nrecs; i++) {
					xfs_bmbt_irec_t irec;
					libxfs_bmbt_disk_get_all(&recs[i], &irec);
					ri->extents[i].startoff   = irec.br_startoff;
					ri->extents[i].startblock = irec.br_startblock;
					ri->extents[i].blockcount = irec.br_blockcount;
					ri->extents[i].flag       = irec.br_state;
					ri->n_extents++;
				}
			}
		}
	}

	if (s->has_ddata && s->ddata_size > 0) {
		ri->local_data = malloc(s->ddata_size);
		if (ri->local_data) {
			memcpy(ri->local_data, s->ddata, s->ddata_size);
			ri->local_len = s->ddata_size;
		}
	}

	if (ctx->flags & RECOV_FLAG_VERBOSE)
		printf("  C4→C1 %s: ino=%llu mode=0%o size=%llu nextents=%d lsn=0x%llx\n",
			is_replay ? "replay" : "inject",
			(unsigned long long)ino,
			(unsigned)s->di_mode,
			(unsigned long long)s->di_size,
			ri->n_extents,
			(unsigned long long)s->di_lsn);

	if (prior_size) {
		ri->prior_version = 1;
		if (snap_keep_prior(ctx, ri, prior_size)) {
			recover_output_inode(ctx, ri);
			wrote_prior = 1;
		}
	} else if (is_replay) {
		recover_output_inode(ctx, ri);

	} else {
		if (snap_blocks_reused(ctx, ri))
			ri->mapping_incomplete = 1;
		/* B1: count journal-injected file once (C4 channel). */
		ctx->stats.inodes_high_conf++;


		recover_output_inode(ctx, ri);
	}

	free(ri->extents);
	free(ri->local_data);
	free(ri->name);
	free(ri);
	return wrote_prior;
}

/* The inode is live with the same generation.  A logged extent list with free
 * blocks inside the file then is content the file used to have: truncated
 * (": > f", O_TRUNC) or replaced.  Its size is the largest logged until the
 * next extent list, as size updates are logged after the allocation. */
static void
emit_prior_version(recovery_context_t *ctx, struct jinj_bucket *bucket)
{
	uint64_t size = 0;

	if (ctx->flags & RECOV_FLAG_SALVAGE_ALL)
		return;   /* no trustworthy free-space information */
	for (int i = bucket->nsnaps - 1; i >= 0; i--) {
		struct jinj_snap_buf *s = &bucket->snaps[i];
		size = max(size, s->di_size);
		if (!s->has_dext)
			continue;
		if (S_ISREG(s->di_mode) && size &&
		    emit_snap(ctx, bucket->ino, s, 0, size))
			return;
		size = 0;
	}
}

/* Pick the latest complete payload within each inode generation. Emit newer
 * journal versions alongside disk output; never overwrite another generation. */
/* The on-disk copy of a "live" inode can predate a committed unlink: rm
 * followed by a crash before the inode was written back.  Mounting would
 * replay the log and free the file, so treat it as deleted when the newest
 * committed core for that inode is newer than the disk flush LSN (V5) and
 * unlinks/frees/reincarnates it.  V4 inodes carry no LSN; only a core of
 * the same generation with nlink == 0, or the freed core (mode 0, generation
 * + 1), is conclusive there.
 * Returns the number of inodes revoked from the live set. */
static int
journal_revoke_unlinked(recovery_context_t *ctx)
{
	struct ino_lsn_map newest = { 0 };
	int revoked = 0;

	/* ino -> index of the bucket holding its newest committed core */
	for (int b = 0; b < jinj_bucket_n; b++) {
		struct jinj_bucket *bk = &jinj_buckets[b];
		uint64_t idx;
		if (!bk->nsnaps)
			continue;
		uint64_t lsn = bk->snaps[bk->nsnaps - 1].di_lsn;
		if (!ino_lsn_map_lookup(&newest, bk->ino, &idx) ||
		    jinj_buckets[idx - 1].snaps[jinj_buckets[idx - 1].nsnaps - 1].di_lsn < lsn)
			ino_lsn_map_insert(&newest, bk->ino, b + 1);
	}
	for (size_t i = 0; i < newest.cap; i++) {
		xfs_ino_t ino = newest.buckets[i].ino;
		uint32_t live_gen;
		uint64_t disk_lsn;
		if (!ino || !recover_is_live(ctx, ino, &live_gen))
			continue;
		struct jinj_bucket *bk = &jinj_buckets[newest.buckets[i].lsn - 1];
		struct jinj_snap_buf *last = &bk->snaps[bk->nsnaps - 1];
		int dead = last->di_mode == 0 || last->di_nlink == 0;
		if (recover_disk_lsn_lookup(ctx, ino, &disk_lsn)) {
			if (last->di_lsn <= disk_lsn ||
			    (!dead && bk->generation == live_gen))
				continue;
		} else if (!dead || (bk->generation != live_gen &&
				     bk->generation != live_gen + 1)) {
			/* freeing an inode bumps its generation: the freed core
			 * of this incarnation carries live_gen + 1 */
			continue;
		}
		recover_live_revoke(ctx, ino);
		revoked++;
		/* Emit the pre-unlink incarnation: the journal payload if it is
		 * newer than the disk inode, otherwise the disk inode itself. */
		struct jinj_bucket *pre = jinj_bucket_find(ino, live_gen);
		int newer = 0;
		for (int k = pre ? pre->nsnaps - 1 : -1; k >= 0; k--)
			if (pre->snaps[k].di_mode && (pre->snaps[k].has_dext || pre->snaps[k].has_ddata) &&
			    (!recover_disk_lsn_lookup(ctx, ino, &disk_lsn) ||
			     pre->snaps[k].di_lsn > disk_lsn))
				newer = 1;
		if (!newer)
			recover_inode_reread(ctx, ino);
		if (ctx->flags & RECOV_FLAG_VERBOSE)
			printf("  C4: ino=%llu unlinked in journal after last flush\n",
				(unsigned long long)ino);
	}
	ino_lsn_map_free(&newest);
	return revoked;
}

static void
journal_resolve_snapshots(recovery_context_t *ctx)
{
	int b;
	int replay = !(ctx->flags & RECOV_FLAG_NO_REPLAY);

	journal_revoke_unlinked(ctx);

	for (b = 0; b < jinj_bucket_n; b++) {
		struct jinj_bucket *bucket = &jinj_buckets[b];
		if (bucket->nsnaps == 0)
			continue;

		uint64_t disk_lsn = 0;
		int has_disk = recover_disk_lsn_lookup(ctx, bucket->ino, &disk_lsn);

		struct jinj_snap_buf *picked = NULL;
		int is_replay = 0;
		uint64_t disk_gen = 0;
		int same_gen = ino_lsn_map_lookup(&ctx->disk_generation, bucket->ino, &disk_gen) &&
			disk_gen == bucket->generation;
		for (int i = bucket->nsnaps - 1; i >= 0; i--) {
			struct jinj_snap_buf *candidate = &bucket->snaps[i];
			/* a regular file with no extents is all holes: the core
			 * alone (its size) describes it completely */
			int sparse_only = S_ISREG(candidate->di_mode) &&
				candidate->di_format == XFS_DINODE_FMT_EXTENTS &&
				candidate->di_nextents == 0 && candidate->di_size > 0;
			if (candidate->di_mode && (candidate->has_dext || candidate->has_ddata ||
						   sparse_only)) {
				picked = candidate;
				break;
			}
		}
		uint32_t live_gen;
		/* The same incarnation is still live: its data is reachable. */
		if (picked && recover_is_live(ctx, bucket->ino, &live_gen) &&
		    live_gen == bucket->generation) {
			emit_prior_version(ctx, bucket);
			picked = NULL;
		}
		if (picked && same_gen && has_disk && recover_ino_already_output(ctx, bucket->ino)) {
			if (!replay || picked->di_lsn <= disk_lsn) picked = NULL;
			else is_replay = 1;
		}
		if (picked)
			emit_snap(ctx, bucket->ino, picked, is_replay, 0);
	}

	/* Free all bucketed payload memory and reset for next run. */
	for (b = 0; b < jinj_bucket_n; b++) {
		struct jinj_bucket *bucket = &jinj_buckets[b];
		int i;
		for (i = 0; i < bucket->nsnaps; i++) {
			free(bucket->snaps[i].dext_data);
			free(bucket->snaps[i].ddata);
		}
	}
	jinj_bucket_n = 0;
	jinj_payload_bytes = 0;
	free(jinj_buckets); free(jinj_index);
	jinj_buckets = NULL; jinj_index = NULL;
	jinj_bucket_cap = jinj_index_cap = 0;
}



int
recover_journal_scan(recovery_context_t *ctx)
{
    struct xfs_mount *mp = ctx->mp;
    uint64_t linear;
    if (!mp->m_sb.sb_logblocks) return 0;
    if ((uint64_t)mp->m_sb.sb_logblocks * mp->m_sb.sb_blocksize > SIZE_MAX) return -1;
    if (!mp->m_sb.sb_logstart) {
        /* external log: the whole log device, starting at offset 0 */
        if (ctx->logdev_fd < 0) {
            fprintf(stderr, "external journal: pass its device with -L to salvage it\n");
            return 0;
        }
        ctx->log_fd = ctx->logdev_fd;
        linear = 0;
    } else {
        ctx->log_fd = ctx->device_fd;
        if (!recover_extent_device_block(mp, mp->m_sb.sb_logstart,
                                        mp->m_sb.sb_logblocks, 0, &linear)) return -1;
    }
    char path[4096];
    snprintf(path, sizeof(path), "%s/journal_scan.txt", ctx->output_dir);
    FILE *f = recover_fopen_output(path);
    if (!f) return -1;
    fprintf(f, "# Committed XFS journal inode candidates; data remains unverified\n");
    int records = scan_journal_window(ctx, f, linear * mp->m_sb.sb_blocksize,
                    (size_t)mp->m_sb.sb_logblocks * mp->m_sb.sb_blocksize, "internal");
    recover_fclose_output(f);
    journal_resolve_snapshots(ctx);
    manifest_add_file(ctx, RECOV_TYPE_C7, 0, "journal_scan", "journal_scan.txt", 0);
    if (ctx->flags & RECOV_FLAG_VERBOSE) printf("Pass 5: found %d log records\n", records);
    return records < 0 ? -1 : 0;
}
