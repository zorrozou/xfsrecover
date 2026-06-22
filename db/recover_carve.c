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
 *     others   → keep collecting up to a per-format default cap
 *
 *   This is a best-effort heuristic: blocks past the signature may have
 *   been overwritten or belong to other files.  We don't validate
 *   contents — recovered files may be partially corrupt.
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
} file_sig_t;

/* Known file signatures */
static const file_sig_t signatures[] = {
	{ "elf",   (const uint8_t *)"\x7f\x45\x4c\x46", 4, 0,  64 },
	{ "png",   (const uint8_t *)"\x89\x50\x4e\x47\x0d\x0a\x1a\x0a", 8, 0, 32 },
	{ "jpg",   (const uint8_t *)"\xff\xd8\xff", 3, 0,  64 },
	{ "gif",   (const uint8_t *)"GIF8", 4, 0,  16 },
	{ "pdf",   (const uint8_t *)"%PDF", 4, 0, 256 },
	{ "zip",   (const uint8_t *)"PK\x03\x04", 4, 0, 1024 },
	{ "gz",    (const uint8_t *)"\x1f\x8b\x08", 3, 0, 256 },
	{ "bz2",   (const uint8_t *)"BZh", 3, 0, 256 },
	{ "sqlite",(const uint8_t *)"SQLite format 3\x00", 16, 0, 4096 },
	{ "tiff",  (const uint8_t *)"\x49\x49\x2a\x00", 4, 0, 64 },
	{ "tiff",  (const uint8_t *)"\x4d\x4d\x00\x2a", 4, 0, 64 },
	{ "riff",  (const uint8_t *)"RIFF", 4, 0, 256 },
	{ "7z",    (const uint8_t *)"\x37\x7a\xbc\xaf\x27\x1c", 6, 0, 1024 },
	{ NULL, NULL, 0, 0, 0 },
};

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

/* PDF: terminate when "%%EOF" is found near the end of any block.
 * Returns 1 if terminator found, 0 otherwise. */
static int
pdf_block_is_terminator(const uint8_t *block, int bsize)
{
	/* Search the last 1024 bytes (PDFs often have %%EOF\n or %%EOF\r\n) */
	int from = bsize - 1024 < 0 ? 0 : bsize - 1024;
	return find_substr(block + from, bsize - from, "%%EOF", 5) >= 0;
}

/* ZIP: terminate when EOCD signature "PK\x05\x06" is found. */
static int
zip_block_is_terminator(const uint8_t *block, int bsize)
{
	return find_substr(block, bsize, "PK\x05\x06", 4) >= 0;
}

/* SQLite3: read page size at offset 16 (BE u16), page count at 28 (BE u32).
 * Returns total expected blocks (page_size * page_count / fs_block_size),
 * or 0 if header looks invalid. */
static int
sqlite_total_blocks(const uint8_t *header, int fs_bsize)
{
	uint32_t page_size_raw =
		((uint32_t)header[16] << 8) | header[17];
	uint32_t page_count =
		((uint32_t)header[28] << 24) | ((uint32_t)header[29] << 16) |
		((uint32_t)header[30] << 8)  | header[31];
	uint32_t page_size;
	uint64_t total_bytes;

	/* page_size: if 1, it's actually 65536; else it's the value */
	if (page_size_raw == 1)
		page_size = 65536;
	else
		page_size = page_size_raw;

	if (page_size < 512 || page_size > 65536) return 0;
	if (page_count == 0 || page_count > 1000000) return 0;

	total_bytes = (uint64_t)page_size * page_count;
	return (int)((total_bytes + fs_bsize - 1) / fs_bsize);
}

/* ─── Public entry ─── */

int
recover_carve_check(recovery_context_t *ctx, void *buf,
		     xfs_agnumber_t agno, xfs_agblock_t agbno)
{
	struct xfs_mount *mp = ctx->mp;
	const file_sig_t *sig;
	const uint8_t *data = (const uint8_t *)buf;
	char outpath[4096];
	int bsize = mp->m_sb.sb_blocksize;
	int outfd;

	if (ctx->flags & RECOV_FLAG_NO_CARVE)
		return 0;

	for (sig = signatures; sig->name; sig++) {
		if (memcmp(data + sig->offset, sig->magic, sig->mlen) != 0)
			continue;

		/* B5: respect the output quota — stop carving. */
		if (recover_quota_exceeded(ctx))
			return 0;

		/* M6 dedup: if THIS block is already claimed by C1/C2 we
		 * skip carving — the file's owner inode wins.  Note that
		 * carving is best-effort across many blocks so we only
		 * check the starting block here. */
		{
			xfs_fsblock_t fsb =
				(xfs_fsblock_t)agno * mp->m_sb.sb_agblocks + agbno;
			if (!recover_claim_extent(ctx, fsb, 1, 0)) {
				if (ctx->flags & RECOV_FLAG_VERBOSE)
					printf("  C6: skip carve (claimed) "
						"%s @ag=%u agbno=%u\n",
						sig->name, agno, agbno);
				return 0;
			}
		}

		/* Match found — open output file (filename uses ag/agbno
		 * since carving doesn't know the original ino). */
		snprintf(outpath, sizeof(outpath),
			"%s/files/carve_%u_%u_%s.%s",
			ctx->output_dir, agno, agbno,
			sig->name, sig->name);

		outfd = open(outpath, O_CREAT | O_WRONLY | O_TRUNC | O_LARGEFILE, 0644);
		if (outfd < 0) {
			perror("open carve output");
			continue;
		}

		/* Write the matching block first */
		if (write_all(outfd, data, bsize) < 0)
			perror("write carve block");
		int blocks_written = 1;
		uint64_t total_bytes = bsize;

		/* Decide stop condition: known total or terminator search */
		int target_blocks = 0;
		int per_block_terminator = 0;  /* 0=none, 1=pdf, 2=zip */

		if (strcmp(sig->name, "sqlite") == 0) {
			target_blocks = sqlite_total_blocks(data, bsize);
			if (target_blocks <= 0)
				target_blocks = sig->max_blocks;
		} else if (strcmp(sig->name, "pdf") == 0) {
			per_block_terminator = 1;
		} else if (strcmp(sig->name, "zip") == 0) {
			per_block_terminator = 2;
		}

		/* Continuation reads: read consecutive disk blocks at
		 * device fd offsets contiguous with the original.  We
		 * do NOT validate that those blocks are still in free
		 * space — best-effort.
		 *
		 * Stop conditions:
		 *   1. blocks_written >= target_blocks (if known)
		 *   2. terminator found in current block
		 *   3. blocks_written >= sig->max_blocks (safety cap)
		 *
		 * Already-emitted block 0 was carve_<ag>_<agbno>.
		 * Continuation block N is at FSB = (agno * agblocks + agbno + N).
		 */
		void *cbuf = malloc(bsize);
		if (cbuf) {
			xfs_fsblock_t base_fsb =
				(xfs_fsblock_t)agno * mp->m_sb.sb_agblocks + agbno;
			int max = sig->max_blocks > 0 ? sig->max_blocks : 1;
			if (target_blocks > 0 && target_blocks < max)
				max = target_blocks;

			for (int n = 1; n < max; n++) {
				off_t off = (off_t)(base_fsb + n) * bsize;
				ssize_t got = pread(ctx->device_fd, cbuf,
						bsize, off);
				if (got != bsize)
					break;
				/* Terminator detection on THIS block's contents */
				int stop = 0;
				if (per_block_terminator == 1)
					stop = pdf_block_is_terminator(cbuf, bsize);
				else if (per_block_terminator == 2)
					stop = zip_block_is_terminator(cbuf, bsize);

				ssize_t w = write(outfd, cbuf, bsize);
				(void)w;
				blocks_written++;
				total_bytes += bsize;

				if (stop) break;
				if (target_blocks > 0 && blocks_written >= target_blocks)
					break;
			}
			free(cbuf);
		}

		close(outfd);

		ctx->stats.chan[CHAN_C6]++;
		ctx->stats.blocks_recovered += blocks_written;

		/* Register in unified manifest */
		{
			char relpath[512];
			char mname[256];
			snprintf(relpath, sizeof(relpath), "files/carve_%u_%u_%s.%s",
				agno, agbno, sig->name, sig->name);
			snprintf(mname, sizeof(mname), "carve_%u_%u_%s",
				agno, agbno, sig->name);
			manifest_add_file(ctx, RECOV_TYPE_C6, 0, mname, relpath, total_bytes);
		}
		ctx->stats.bytes_recovered += total_bytes;

		if (ctx->flags & RECOV_FLAG_VERBOSE)
			printf("  C6: carved %s at ag=%u agbno=%u blocks=%d (%llu bytes)\n",
				sig->name, agno, agbno, blocks_written,
				(unsigned long long)total_bytes);

		return 1;  /* one match per block */
	}

	return 0;
}
