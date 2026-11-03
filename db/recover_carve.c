/*
 * C6: File signature carving (Pass 3 default handler)
 *
 * When a block in free space doesn't match any known metadata magic,
 * we check it against a table of known file signatures.  If matched,
 * we extract the data as a recovered file.
 *
 * M6/D3 — multi-block carving:
 *   On signature match, we keep reading consecutive blocks from the
 *   device until either a format-specific terminator is found or a
 *   safe upper bound is reached.  The terminator detection depends
 *   on the file type:
 *     PDF      → trailing "%%EOF" within the last 1024 bytes of a block
 *     ZIP      → End of Central Directory record "PK\x05\x06"
 *     SQLite3  → page-size and page-count read from header (bytes 16/28)
 *     InnoDB   → FSP_SIZE (total pages) read from the .ibd FSP header
 *     others   → keep collecting up to a per-format default cap
 *
 *   This is a best-effort heuristic: blocks past the signature may have
 *   been overwritten or belong to other files.  We don't validate
 *   contents — recovered files may be partially corrupt.
 *
 * R2 — database-drop signatures:
 *   - lucene : Lucene/ES segment files (CODEC_MAGIC 0x3fd76c17). Covers
 *              Elasticsearch/Lucene .cfs/.cfe/.si/.liv/.fdt/... dropped by
 *              `DELETE`/shard relocation.  Self-contained segment → cap only.
 *   - innodb : MySQL/InnoDB tablespace .ibd page 0.  Detected by the FIL
 *              page type FSP_HDR and the duplicated space id; total extent
 *              computed from FSP_SIZE * page size (from the FSP flags).
 *   - pgwal  : PostgreSQL WAL segment (xlp_magic 0xD110 @0).  16 MB segment.
 *   - pgheap : PostgreSQL heap/main-fork page (pd_pagesize_version 0x2004 LE
 *              @18 + sane pd_lower/pd_upper).  Heuristic; identifies 8K pages.
 *
 * Supported signatures: PNG, JPEG, GIF, PDF, ELF, ZIP, GZIP, SQLite3, etc.
 */
#include "libxfs.h"
#include "recover.h"
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>

typedef struct {
	const char  *name;      /* file extension */
	const uint8_t *magic;   /* signature bytes */
	int          mlen;      /* magic length */
	int          offset;    /* offset to check (usually 0) */
	int          max_blocks; /* upper bound for multi-block carving */
	/* Optional deeper check beyond the magic prefilter; returns 1 if the
	 * block really begins this format. NULL = magic match is enough. */
	int        (*validate)(const uint8_t *block, int bsize);
	/* Optional total-extent estimator (in fs blocks); 0/NULL = unknown. */
	int        (*total_blocks)(const uint8_t *header, int fs_bsize);
	/* Optional exact byte size (for total_blocks formats whose file size
	 * isn't block-aligned, e.g. BMP).  Carve ftruncate()s the output to
	 * this. 0/NULL = use block-aligned size. */
	uint64_t   (*exact_bytes)(const uint8_t *header);
	/* Optional per-block terminator: returns the byte offset within the
	 * block where the file ENDS (terminator inclusive) -> carve writes only
	 * [0,end) of that block and stops (exact-length -> sha256-FULL). 0 = no
	 * terminator in this block (write whole block, continue). NULL = no
	 * terminator detection (cap via max_blocks/total_blocks). */
	int        (*term_fn)(const uint8_t *block, int bsize);
	/* Optional exact total file length via multi-block header parsing (e.g. MP4
	 * ISO-BMFF box walk). Returns total bytes (0 = undeterminable). Unlike
	 * exact_bytes (single header), this may pread further box headers off the
	 * device to follow boxes — mdat/moov/... — that span many blocks, so it can
	 * size multi-GiB files exactly from just a handful of header reads. */
	uint64_t   (*length_fn)(recovery_context_t *ctx,
				xfs_fsblock_t base_fsb, int bsize);
} file_sig_t;

/* ─── format-specific helpers ─── */

/* Find index of a substring in buf[0..buflen-1].  Returns -1 if not found. */
static int
find_substr(const uint8_t *buf, int buflen, const char *needle, int nlen)
{
	int i;
	if (buflen < nlen) return -1;
	for (i = 0; i <= buflen - nlen; i++)
		if (memcmp(buf + i, needle, nlen) == 0)
			return i;
	return -1;
}

/* Terminators return the byte offset within the block where the file ENDS
 * (terminator inclusive), or 0 if not present.  Carve writes [0,end) of the
 * block -> exact-length file -> sha256 FULL match. */
static int
pdf_term(const uint8_t *b, int bs)
{
	int from = bs - 1024 < 0 ? 0 : bs - 1024;
	int p = find_substr(b + from, bs - from, "%%EOF", 5);
	return p >= 0 ? (from + p + 5) : 0;
}

static int
zip_term(const uint8_t *b, int bs)
{
	/* EOCD: "PK\x05\x06" + 18 bytes + comment_len(2) + comment.  Exact end
	 * = p + 22 + comment_len. */
	int p = find_substr(b, bs, "PK\x05\x06", 4);
	if (p < 0 || p + 22 > bs) return 0;
	int cmt = (int)b[p + 20] | ((int)b[p + 21] << 8);
	int end = p + 22 + cmt;
	return (end <= bs) ? end : 0;
}

static int
png_term(const uint8_t *b, int bs)
{
	/* IEND chunk: [len=0:4][type="IEND":4][crc:4] -> file ends 8 bytes
	 * after the "IEND" marker. */
	int p = find_substr(b, bs, "IEND", 4);
	return (p >= 0 && p + 8 <= bs) ? (p + 8) : 0;
}

static int
jpg_term(const uint8_t *b, int bs)
{
	/* EOI marker 0xFFD9.  Scan for it (heuristic; may match entropy data,
	 * but JPEG restart markers 0xFFD0-D7 + EOI 0xFFD9 are distinctive). */
	for (int i = 0; i < bs - 1; i++)
		if (b[i] == 0xff && b[i+1] == 0xd9) return i + 2;
	return 0;
}

static int
gif_term(const uint8_t *b, int bs)
{
	/* GIF trailer 0x3B is the last byte; scan from the end. */
	for (int i = bs - 1; i >= 0; i--)
		if (b[i] == 0x3b) return i + 1;
	return 0;
}

static int
bmp_total(const uint8_t *h, int fs_bsize)
{
	/* BMP file size at offset 2 (4 bytes LE). */
	uint32_t sz = (uint32_t)h[2] | ((uint32_t)h[3] << 8) |
		      ((uint32_t)h[4] << 16) | ((uint32_t)h[5] << 24);
	if (sz < 54 || sz > 256U * 1024 * 1024) return 0;
	return (int)((sz + fs_bsize - 1) / fs_bsize);
}

static uint64_t
bmp_exact(const uint8_t *h)
{
	uint32_t sz = (uint32_t)h[2] | ((uint32_t)h[3] << 8) |
		      ((uint32_t)h[4] << 16) | ((uint32_t)h[5] << 24);
	return (sz >= 54 && sz <= 256U * 1024 * 1024) ? (uint64_t)sz : 0;
}

static uint64_t
riff_exact(const uint8_t *h)
{
	/* RIFF container (WebP/AVI/WAV): bytes 0-3 = "RIFF", bytes 4-7 =
	 * file size - 8 (LE u32).  Exact file size = size@4 + 8. */
	uint32_t sz = (uint32_t)h[4] | ((uint32_t)h[5] << 8) |
		      ((uint32_t)h[6] << 16) | ((uint32_t)h[7] << 24);
	uint64_t total = (uint64_t)sz + 8;
	return (total >= 12 && total <= 256U * 1024 * 1024) ? total : 0;
}

static int
sqlite_total_blocks(const uint8_t *h, int fs_bsize)
{
	uint32_t page_size_raw = ((uint32_t)h[16] << 8) | h[17];
	uint32_t page_count =
		((uint32_t)h[28] << 24) | ((uint32_t)h[29] << 16) |
		((uint32_t)h[30] << 8)  | h[31];
	uint32_t page_size;
	uint64_t total_bytes;

	if (page_size_raw == 1) page_size = 65536;
	else                    page_size = page_size_raw;
	if (page_size < 512 || page_size > 65536) return 0;
	if (page_count == 0 || page_count > 1000000) return 0;

	total_bytes = (uint64_t)page_size * page_count;
	return (int)((total_bytes + fs_bsize - 1) / fs_bsize);
}

/* InnoDB .ibd page 0 (FIL header + FSP header):
 *   @0  FIL_PAGE_SPACE_OR_CHKSUM — checksum on every modern tablespace
 *   @4  FIL_PAGE_OFFSET   (4 BE) — page number, 0 for the FSP_HDR page
 *   @24 FIL_PAGE_TYPE     (2 BE) — FIL_PAGE_TYPE_FSP_HDR = 8
 *   @34 FIL_PAGE_SPACE_ID (4 BE) — repeated at FSP_SPACE_ID @38
 *   @42 FSP_NOT_USED (0)  @46 FSP_SIZE (pages)  @54 FSP_SPACE_FLAGS
 * The page size comes from the flags: MariaDB full_crc32 tablespaces set
 * the marker bit 4 and keep log2(size/512) in bits 0-3; the classic format
 * keeps it in bits 6-9 (0 = 16 KiB). */
#define INNODB_FSP_SIZE        46

static uint32_t
be32_at(const uint8_t *b, int off)
{
	return ((uint32_t)b[off] << 24) | ((uint32_t)b[off+1] << 16) |
	       ((uint32_t)b[off+2] << 8) | b[off+3];
}

static uint32_t
innodb_page_size(const uint8_t *b)
{
	uint32_t flags = be32_at(b, 54);
	uint32_t ssize = (flags & 0x10) ? (flags & 0xf) : ((flags >> 6) & 0xf);
	return ssize ? 512U << ssize : 16384;
}

static int
innodb_validate(const uint8_t *b, int bsize)
{
	if (bsize < 64) return 0;
	if (be32_at(b, 4) != 0) return 0;                    /* page 0 */
	if (((b[24] << 8) | b[25]) != 8) return 0;            /* FSP_HDR */
	if (be32_at(b, 34) != be32_at(b, 38)) return 0;       /* space id */
	uint32_t page = innodb_page_size(b);
	uint32_t fsp_size = be32_at(b, INNODB_FSP_SIZE);
	if (page < 4096 || page > 65536) return 0;
	/* 1 page .. 64 GiB — carve scope sanity */
	if (fsp_size == 0 || (uint64_t)fsp_size * page > (64ULL << 30)) return 0;
	return 1;
}

static int
innodb_total_blocks(const uint8_t *h, int fs_bsize)
{
	uint64_t bytes = (uint64_t)be32_at(h, INNODB_FSP_SIZE) * innodb_page_size(h);
	return (int)((bytes + fs_bsize - 1) / fs_bsize);
}

/* PostgreSQL WAL segment.  XLogPageHeaderData.xlp_magic is a uint16 whose
 * value is bumped each PostgreSQL major version (XLOG_PAGE_MAGIC: 0xD10E,
 * 0xD10F, 0xD110, ... 0xD113 for PG16).  Stored little-endian, so the HIGH
 * byte (0xD1) is stable at offset 1 while the low byte varies.  We prefilter
 * on byte[1]==0xD1, then validate tightly to avoid false positives on random
 * data (a bare magic + non-zero TLI produced spurious carve hits on V4 fs):
 *   - xlp_tli@4 (timeline) in 1..0xFFFF (real timelines are small)
 *   - xlp_pageaddr@8 is 8 KiB-page-aligned (every WAL page is) */
static int
pgwal_validate(const uint8_t *b, int bsize)
{
	if (bsize < 16) return 0;
	/* PostgreSQL WAL is PLATFORM-endian (little-endian on x86), not BE. */
	uint32_t tli = (uint32_t)b[4] | ((uint32_t)b[5] << 8) |
		       ((uint32_t)b[6] << 16) | ((uint32_t)b[7] << 24);
	if (tli == 0 || tli > 0xFFFF) return 0;
	uint64_t pageaddr = 0;
	for (int i = 0; i < 8; i++)
		pageaddr |= (uint64_t)b[8 + i] << (8 * i);
	if (pageaddr % 8192 != 0) return 0;
	return 1;
}

/* PostgreSQL heap/main-fork page.  PageHeaderData:
 *   @0  pd_lsn (8)
 *   @14 pd_lower (2 LE)
 *   @16 pd_upper (2 LE)
 *   @18 pd_pagesize_version (2 LE) = BLCKSZ(8192) | version(4) = 0x2004
 * The magic prefilter matched 0x2004 LE @18.  Confirm pd_lower/pd_upper. */
static int
pgheap_validate(const uint8_t *b, int bsize)
{
	if (bsize < 20) return 0;
	uint16_t pd_lower = (uint16_t)((uint16_t)b[14] | ((uint16_t)b[15] << 8));
	uint16_t pd_upper = (uint16_t)((uint16_t)b[16] | ((uint16_t)b[17] << 8));
	/* pd_lower >= 24 (header size); pd_upper > pd_lower; pd_upper <= 8192 */
	if (pd_lower < 24) return 0;
	if (pd_upper <= pd_lower) return 0;
	if (pd_upper > 8192) return 0;
	return 1;
}

/* RPM lead-header validation.  Lead layout: @0 magic ED AB EE DB, @4 major
 * (3 or 4), @5 minor (0), @6 type (0=binary / 1=source), @7 archnum.  The
 * 4-byte magic collides ~23× by chance across a 100 GiB image; requiring a
 * plausible major/minor/type cuts virtually all false positives. */
static int
rpm_validate(const uint8_t *b, int bsize)
{
	if (bsize < 8) return 0;
	if (b[4] != 3 && b[4] != 4) return 0;   /* rpm major version */
	if (b[5] != 0) return 0;                 /* minor */
	if (b[6] != 0 || b[7] > 1) return 0;                  /* type: binary/source */
	return 1;
}

/* Exact total length of an MP4/MOV file by walking ISO-BMFF top-level boxes,
 * starting at the ftyp box (which the magic prefilter matched at offset 4, so
 * the box — and the file — begins at offset 0 of base_fsb).
 *
 * Each box: [size:4 BE][type:4][payload].  size==1 => 64-bit largesize at +8;
 * size==0 => box extends to EOF (length undeterminable, we bail).  We pread
 * only box HEADERS (8 or 16 bytes) at the running offset and sum sizes until a
 * type is not a plausible 4CC, a size is implausible, or we hit the cap — so
 * even a multi-GiB file needs only a handful of small preads (mdat's payload
 * is skipped by jumping forward by its declared size).
 *
 * Returns the exact file length in bytes, or 0 if it could not be determined
 * (in which case the caller falls back to the block cap — no worse than before).
 */
#define MP4_MAX_BYTES   (4ULL * 1024 * 1024 * 1024)   /* 4 GiB sanity cap */
static uint64_t
mp4_length(recovery_context_t *ctx, xfs_fsblock_t base_fsb, int bsize)
{
	uint64_t file_off = (uint64_t)base_fsb * (uint64_t)bsize;
	uint64_t cur = file_off;
	uint64_t total = 0;
	uint8_t hdr[16];
	int boxes = 0;

	for (;;) {
		ssize_t got = pread(ctx->device_fd, hdr, 16, (off_t)cur);
		if (got < 8)
			break;

		uint64_t size = ((uint64_t)hdr[0] << 24) | ((uint64_t)hdr[1] << 16) |
				((uint64_t)hdr[2] << 8)  | hdr[3];
		/* type must read like a 4CC: letters / digits / space.  Random data
		 * (e.g. mdat payload once we've overshot) fails this and stops us. */
		int plausible = 1;
		for (int i = 4; i < 8; i++) {
			uint8_t c = hdr[i];
			if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
			      (c >= '0' && c <= '9') || c == ' ')) {
				plausible = 0;
				break;
			}
		}
		if (!plausible)
			break;

		uint64_t hdr_size = 8;
		if (size == 1) {
			if (got < 16)
				break;
			size = ((uint64_t)hdr[8]  << 56) | ((uint64_t)hdr[9]  << 48) |
			       ((uint64_t)hdr[10] << 40) | ((uint64_t)hdr[11] << 32) |
			       ((uint64_t)hdr[12] << 24) | ((uint64_t)hdr[13] << 16) |
			       ((uint64_t)hdr[14] << 8)  | hdr[15];
			hdr_size = 16;
		} else if (size == 0) {
			break;    /* extends to EOF — can't size exactly */
		}
		if (size < hdr_size || size > MP4_MAX_BYTES - total ||
		    cur > ctx->mp->m_sb.sb_dblocks * (uint64_t)bsize ||
		    size > ctx->mp->m_sb.sb_dblocks * (uint64_t)bsize - cur)
			break;    /* implausible box size */

		total += size;
		cur += size;
		boxes++;
		if (total > MP4_MAX_BYTES || boxes > 64)
			break;
	}

	/* Trust only if we walked at least ftyp + one more real box. */
	return (boxes >= 2 && total >= 16) ? total : 0;
}

/* Known file signatures */
static const file_sig_t signatures[] = {
	{ "elf",   (const uint8_t *)"\x7f\x45\x4c\x46", 4, 0,  64,   NULL, NULL, NULL },
	{ "png",   (const uint8_t *)"\x89\x50\x4e\x47\x0d\x0a\x1a\x0a", 8, 0, 32, NULL, NULL, NULL, png_term },
	{ "jpg",   (const uint8_t *)"\xff\xd8\xff", 3, 0,  64,  NULL, NULL, NULL, jpg_term },
	{ "gif",   (const uint8_t *)"GIF8", 4, 0,  16,   NULL, NULL, NULL, gif_term },
	{ "bmp",   (const uint8_t *)"BM", 2, 0, 256, NULL, bmp_total, bmp_exact, NULL },
	{ "pdf",   (const uint8_t *)"%PDF", 4, 0, 32768, NULL, NULL, NULL, pdf_term },
	{ "zip",   (const uint8_t *)"PK\x03\x04", 4, 0, 65536, NULL, NULL, NULL, zip_term },
	{ "gz",    (const uint8_t *)"\x1f\x8b\x08", 3, 0, 256, NULL, NULL, NULL },
	{ "bz2",   (const uint8_t *)"BZh", 3, 0, 256,   NULL, NULL, NULL },
	{ "sqlite",(const uint8_t *)"SQLite format 3\x00", 16, 0, 4096, NULL, sqlite_total_blocks, NULL },
	{ "tiff",  (const uint8_t *)"\x49\x49\x2a\x00", 4, 0, 64, NULL, NULL, NULL },
	{ "tiff",  (const uint8_t *)"\x4d\x4d\x00\x2a", 4, 0, 64, NULL, NULL, NULL },
	{ "riff",  (const uint8_t *)"RIFF", 4, 0, 256,   NULL, NULL, riff_exact, NULL },
	{ "7z",    (const uint8_t *)"\x37\x7a\xbc\xaf\x27\x1c", 6, 0, 1024, NULL, NULL, NULL },
	{ "mp4",   (const uint8_t *)"ftyp", 4, 4, 262144, NULL, NULL, NULL, NULL, mp4_length }, /* MP4/MOV: exact length via ISO-BMFF box walk */
	{ "mkv",   (const uint8_t *)"\x1a\x45\xdf\xa3", 4, 0, 1024, NULL, NULL, NULL, NULL }, /* Matroska/WebM EBML */
	{ "rpm",   (const uint8_t *)"\xed\xab\xee\xdb", 4, 0, 65536, rpm_validate, NULL, NULL, NULL, NULL }, /* RPM package lead */
	/* R2 — database signatures */
	{ "lucene",(const uint8_t *)"\x3f\xd7\x6c\x17", 4, 0, 8192, NULL, NULL, NULL }, /* Lucene/ES segment */
	{ "innodb",(const uint8_t *)"\x00\x08", 2, 24, 4194304,
		innodb_validate, innodb_total_blocks, NULL },                        /* MySQL .ibd page0 */
	{ "pgwal", (const uint8_t *)"\xd1", 1, 1, 4096, pgwal_validate, NULL, NULL }, /* PostgreSQL WAL (0xD1xx family) */
	{ "pgheap",(const uint8_t *)"\x04\x20", 2, 18, 4096, pgheap_validate, NULL, NULL }, /* PG heap page */
	{ NULL, NULL, 0, 0, 0, NULL, NULL, NULL },
};

/* ─── Public entry ─── */

/* Index of the first signature that matches the block, or -1. */
int
recover_carve_match(const void *buf, int bsize)
{
	const uint8_t *data = buf;
	for (int i = 0; signatures[i].name; i++) {
		const file_sig_t *sig = &signatures[i];
		if (sig->offset + sig->mlen > bsize ||
		    memcmp(data + sig->offset, sig->magic, sig->mlen) != 0)
			continue;
		/* Optional deeper validation beyond the magic prefilter. */
		if (sig->validate && !sig->validate(data, bsize))
			continue;
		return i;
	}
	return -1;
}

/* Write one carve candidate.  The length is bounded by the format (exact
 * size / terminator / cap), by the free region that contained the header,
 * and by the first block another channel already recovered. */
static int
carve_emit(recovery_context_t *ctx, const struct carve_hit *hit,
	   uint64_t next_hit)
{
	struct xfs_mount *mp = ctx->mp;
	const file_sig_t *sig = &signatures[hit->sig];
	int bsize = mp->m_sb.sb_blocksize;
	uint64_t base_fsb = hit->start;
	xfs_agnumber_t agno = base_fsb / mp->m_sb.sb_agblocks;
	xfs_agblock_t agbno = base_fsb % mp->m_sb.sb_agblocks;
	char relpath[512], outpath[4096], mname[256];

	/* B5: respect the output quota — stop carving. */
	if (recover_quota_exceeded(ctx) || base_fsb >= mp->m_sb.sb_dblocks)
		return 0;
	if (recover_block_claimed(ctx, base_fsb)) {
		if (ctx->flags & RECOV_FLAG_VERBOSE)
			printf("  C6: skip carve (claimed) %s @ag=%u agbno=%u\n",
				sig->name, agno, agbno);
		return 0;
	}

	char *cbuf = malloc(bsize);
	if (!cbuf)
		return -1;
	if (pread(ctx->device_fd, cbuf, bsize, (off_t)base_fsb * bsize) != bsize) {
		free(cbuf);
		return -1;
	}

	snprintf(relpath, sizeof(relpath), "files/carve_%u_%u_%s.%s",
		agno, agbno, sig->name, sig->name);
	snprintf(outpath, sizeof(outpath), "%s/%s", ctx->output_dir, relpath);
	int outfd = recover_open_output(outpath, 0644);
	if (outfd < 0) {
		free(cbuf);
		return -1;
	}

	uint64_t total_bytes = 0;
	int blocks_written = 0, partial = 0;
	uint64_t exact = sig->exact_bytes ? sig->exact_bytes((uint8_t *)cbuf) : 0;
	if (sig->length_fn) exact = sig->length_fn(ctx, base_fsb, bsize);
	int target = sig->total_blocks ? sig->total_blocks((uint8_t *)cbuf, bsize) : 0;
	uint64_t limit = (uint64_t)max(sig->max_blocks, 1) * bsize;
	if (target > 0) limit = min(limit, (uint64_t)target * bsize);
	if (exact) limit = min(limit, exact);
	/* Without a declared length, the next block-aligned header found by
	 * the sweep marks where this (unterminated) file stopped. */
	if (!exact && target <= 0 && next_hit > base_fsb &&
	    limit > (next_hit - base_fsb) * bsize)
		limit = (next_hit - base_fsb) * bsize;
	/* Probe claims only as far as this file can reach: free regions can be
	 * huge and there can be very many hits. */
	uint64_t avail = 0, reach = min(hit->avail, (limit + bsize - 1) / bsize);
	while (avail < reach && !recover_block_claimed(ctx, base_fsb + avail))
		avail++;
	if (limit > avail * bsize) {
		limit = avail * bsize;
		/* the format says the file continues past free/unclaimed space */
		if (exact || target > 0) partial = 1;
	}
	if (ctx->max_output_bytes) {
		uint64_t left = ctx->max_output_bytes - ctx->stats.bytes_recovered;
		if (limit > left) { limit = left; partial = 1; }
	}
	while (total_bytes < limit) {
		size_t want = min((uint64_t)bsize, limit - total_bytes);
		if (blocks_written) {
			ssize_t got = pread(ctx->device_fd, cbuf, want,
				base_fsb * bsize + total_bytes);
			if (got != (ssize_t)want) { partial = 1; break; }
		}
		int end = sig->term_fn ? sig->term_fn((uint8_t *)cbuf, want) : 0;
		if (end > 0 && (size_t)end <= want) want = end;
		if (write_all(outfd, cbuf, want) < 0) { partial = 1; break; }
		total_bytes += want; blocks_written++;
		if (end > 0) break;
	}
	free(cbuf);
	if (close(outfd)) partial = 1;
	if (exact && total_bytes < exact) partial = 1;

	ctx->stats.chan[CHAN_C6]++;
	ctx->stats.blocks_recovered += blocks_written;
	snprintf(mname, sizeof(mname), "carve_%u_%u_%s", agno, agbno, sig->name);
	if (!manifest_add_file(ctx, RECOV_TYPE_C6, 0, mname, relpath, total_bytes))
		ctx->file_tail->partial = partial;
	ctx->stats.bytes_recovered += total_bytes;
	recover_claim_force(ctx, base_fsb, max(blocks_written, 1));

	if (ctx->flags & RECOV_FLAG_VERBOSE)
		printf("  C6: carved %s at ag=%u agbno=%u blocks=%d (%llu bytes)\n",
			sig->name, agno, agbno, blocks_written,
			(unsigned long long)total_bytes);
	return 1;
}

int
recover_carve_emit_all(recovery_context_t *ctx)
{
	int n = 0;
	for (size_t i = 0; i < ctx->carve_hit_count; i++) {
		uint64_t next = i + 1 < ctx->carve_hit_count ?
			ctx->carve_hits[i + 1].start : 0;
		if (carve_emit(ctx, &ctx->carve_hits[i], next) > 0)
			n++;
		recover_progress(ctx, "  carving %zu / %zu", i + 1,
			ctx->carve_hit_count);
	}
	return n;
}
