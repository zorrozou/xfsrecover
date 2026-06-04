/*
 * C6: File signature carving (Pass 3 default handler)
 *
 * When a block in free space doesn't match any known metadata magic,
 * we check it against a table of known file signatures.  If matched,
 * we extract the data as a recovered file.
 *
 * Supported signatures: PNG, JPEG, GIF, PDF, ELF, ZIP, GZIP, SQLite3.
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
} file_sig_t;

/* Known file signatures */
static const file_sig_t signatures[] = {
	{ "elf",   (const uint8_t *)"\x7f\x45\x4c\x46", 4, 0 },
	{ "png",   (const uint8_t *)"\x89\x50\x4e\x47\x0d\x0a\x1a\x0a", 8, 0 },
	{ "jpg",   (const uint8_t *)"\xff\xd8\xff", 3, 0 },
	{ "gif",   (const uint8_t *)"GIF8", 4, 0 },
	{ "pdf",   (const uint8_t *)"%PDF", 4, 0 },
	{ "zip",   (const uint8_t *)"PK\x03\x04", 4, 0 },
	{ "gz",    (const uint8_t *)"\x1f\x8b\x08", 3, 0 },
	{ "bz2",   (const uint8_t *)"BZh", 3, 0 },
	{ "sqlite",(const uint8_t *)"SQLite format 3\x00", 16, 0 },
	{ "tiff",  (const uint8_t *)"\x49\x49\x2a\x00", 4, 0 },
	{ "tiff",  (const uint8_t *)"\x4d\x4d\x00\x2a", 4, 0 },
	{ "riff",  (const uint8_t *)"RIFF", 4, 0 },
	{ "7z",    (const uint8_t *)"\x37\x7a\xbc\xaf\x27\x1c", 6, 0 },
	{ NULL, NULL, 0, 0 },
};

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

		/* Match found — extract this block */
		snprintf(outpath, sizeof(outpath),
			"%s/files/carve_%u_%u_%s.%s",
			ctx->output_dir, agno, agbno,
			sig->name, sig->name);

		outfd = open(outpath, O_CREAT | O_WRONLY | O_TRUNC | O_LARGEFILE, 0644);
		if (outfd < 0) {
			perror("open carve output");
			continue;
		}

		/* Write the current block */
		write(outfd, data, bsize);
		close(outfd);

		ctx->stats.chan[CHAN_C6]++;
		ctx->stats.blocks_recovered++;

		/* Register in unified manifest */
		{
			char relpath[512];
			char mname[256];
			snprintf(relpath, sizeof(relpath), "files/carve_%u_%u_%s.%s",
				agno, agbno, sig->name, sig->name);
			snprintf(mname, sizeof(mname), "carve_%u_%u_%s",
				agno, agbno, sig->name);
			manifest_add_file(ctx, RECOV_TYPE_C6, 0, mname, relpath, bsize);
		}
		ctx->stats.bytes_recovered += bsize;

		if (ctx->flags & RECOV_FLAG_VERBOSE)
			printf("  C6: carved %s at ag=%u agbno=%u\n",
				sig->name, agno, agbno);

		return 1;  /* one match per block */
	}

	return 0;
}
