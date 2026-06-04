/*
 * C4: Journal recovery (Pass 5)
 *
 * Scans the XFS journal (circular log buffer) for recovery-relevant records:
 *   - Inode core snapshots (XFS_LI_INODE)
 *   - BMBT buffer data (XFS_LI_BUF)
 *   - EFI extent-free-intent records (XFS_LI_EFI)
 *   - IUNLINK unlink records (XFS_LI_IUNLINK)
 *
 * sb_logstart and sb_logblocks are in filesystem blocks (FSB), not basic blocks.
 * The journal starts at: byte_offset = sb_logstart * sb_blocksize
 *
 * For V5 filesystems, log records are aligned to the iclog size (32KB default).
 *
 * Some filesystems have been observed where sb_logstart doesn't match the
 * actual log position on disk.  We try FSB interpretation first, then fall
 * back to BB interpretation if no records are found.
 */
#include "libxfs.h"
#include "libxlog.h"
#include "recover.h"
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>

/* ─── Item-level parsers ─── */

static int
peek_item_type(char *data, int offset, int data_len)
{
	if (offset + 4 > data_len)
		return -1;
	return *(uint16_t *)(data + offset);
}

static void
dump_inode_item(FILE *outfd, char *item_data, int item_size, int item_idx)
{
	struct xfs_inode_log_format *ilf;
	struct xfs_log_dinode *ldi;
	int hdr_size;
	int ilf_fields;
	uint64_t ino;

	if (item_size < (int)sizeof(struct xfs_inode_log_format))
		return;

	ilf = (struct xfs_inode_log_format *)item_data;
	ilf_fields = ilf->ilf_fields;
	ino = ilf->ilf_ino;

	/* Detect 32-bit vs 64-bit inode log format */
	if (ilf->ilf_size == sizeof(struct xfs_inode_log_format)) {
		hdr_size = sizeof(struct xfs_inode_log_format);
	} else {
		hdr_size = offsetof(struct xfs_inode_log_format_32, ilf_blkno);
		ino = *(uint64_t *)(item_data +
			offsetof(struct xfs_inode_log_format_32, ilf_ino));
	}

	if (!(ilf_fields & XFS_ILOG_CORE))
		return;
	if (item_size < hdr_size + (int)sizeof(struct xfs_log_dinode))
		return;

	ldi = (struct xfs_log_dinode *)(item_data + hdr_size);

	fprintf(outfd, "    [item %d] INODE ino=%llu mode=0%o size=%lld "
		"nlink=%d fmt=%d nextents=%d nblocks=%lld flags=0x%x "
		"gen=%u uid=%u gid=%u\n",
		item_idx,
		(unsigned long long)ino,
		ldi->di_mode,
		(long long)ldi->di_size,
		ldi->di_nlink,
		ldi->di_format,
		ldi->di_nextents,
		(long long)ldi->di_nblocks,
		ldi->di_flags,
		ldi->di_gen,
		ldi->di_uid,
		ldi->di_gid);

	if ((ilf_fields & XFS_ILOG_DEXT) && ilf->ilf_dsize > 0) {
		int nrecs = ilf->ilf_dsize / sizeof(xfs_bmbt_rec_t);
		fprintf(outfd, "      [extents: %d records, dsize=%u]\n",
			nrecs, ilf->ilf_dsize);
	}
}

static void
dump_buf_item(FILE *outfd, char *item_data, int item_size, int item_idx)
{
	xfs_buf_log_format_t *blf;
	uint16_t blft;

	if (item_size < (int)sizeof(xfs_buf_log_format_t))
		return;

	blf = (xfs_buf_log_format_t *)item_data;
	blft = xfs_blft_from_flags(blf);

	fprintf(outfd, "    [item %d] BUF blkno=%lld len=%d flags=0x%x blft=%u",
		item_idx,
		(long long)blf->blf_blkno,
		blf->blf_len,
		blf->blf_flags,
		blft);

	switch (blft) {
	case XFS_BLFT_BTREE_BUF:  fputs(" (BTREE)", outfd); break;
	case XFS_BLFT_DINO_BUF:   fputs(" (INODE)", outfd); break;
	case XFS_BLFT_DIR_BLOCK_BUF: fputs(" (DIR)", outfd); break;
	case XFS_BLFT_DIR_DATA_BUF:  fputs(" (DIR_DATA)", outfd); break;
	case XFS_BLFT_AGF_BUF:    fputs(" (AGF)", outfd); break;
	case XFS_BLFT_AGI_BUF:    fputs(" (AGI)", outfd); break;
	case XFS_BLFT_SYMLINK_BUF: fputs(" (SYMLINK)", outfd); break;
	default: fprintf(outfd, " (type=%u)", blft); break;
	}
	fputc('\n', outfd);

	if (blf->blf_flags & XFS_BLF_CANCEL)
		fprintf(outfd, "      [CANCELLED — buffer was freed]\n");
}

static void
dump_efi_item(FILE *outfd, char *item_data, int item_size, int item_idx)
{
	xfs_efi_log_format_t *efi;

	if (item_size < (int)sizeof(xfs_efi_log_format_t))
		return;

	efi = (xfs_efi_log_format_t *)item_data;

	fprintf(outfd, "    [item %d] EFI id=%llu nextents=%u\n",
		item_idx,
		(unsigned long long)efi->efi_id,
		efi->efi_nextents);

	if (efi->efi_size == sizeof(xfs_efi_log_format_32_t)) {
		xfs_efi_log_format_32_t *efi32 =
			(xfs_efi_log_format_32_t *)item_data;
		for (uint32_t i = 0; i < efi->efi_nextents && i < 50; i++) {
			fprintf(outfd, "      extent[%u]: start=%llu len=%u\n",
				i,
				(unsigned long long)efi32->efi_extents[i].ext_start,
				efi32->efi_extents[i].ext_len);
		}
	} else {
		for (uint32_t i = 0; i < efi->efi_nextents && i < 50; i++) {
			fprintf(outfd, "      extent[%u]: start=%llu len=%u\n",
				i,
				(unsigned long long)efi->efi_extents[i].ext_start,
				efi->efi_extents[i].ext_len);
		}
	}
}

/* ─── Operation data parser ─── */

static void
parse_op_data(FILE *outfd, char *data, int data_len, int op_idx)
{
	int offset = 0;
	int item_idx = 0;
	int skipped_trans_hdr = 0;

	if (data_len < 4)
		return;

	/* Check for CIL checkpoint transaction header: "TRAN" = 0x5452414e */
	{
		xfs_trans_header_t *th = (xfs_trans_header_t *)data;
		if (th->th_magic == XFS_TRANS_HEADER_MAGIC &&
		    data_len >= (int)sizeof(xfs_trans_header_t)) {
			offset = sizeof(xfs_trans_header_t);
			skipped_trans_hdr = 1;
		}
	}

	/* Walk items by 2-byte type + 2-byte size prefix */
	while (offset + 4 <= data_len) {
		int item_type = peek_item_type(data, offset, data_len);
		int item_size = *(uint16_t *)(data + offset + 2);

		if (item_type < 0 || item_size < 4 ||
		    offset + item_size > data_len)
			break;

		switch (item_type) {
		case XFS_LI_INODE:
			dump_inode_item(outfd, data + offset, item_size,
					item_idx);
			break;
		case XFS_LI_BUF:
			dump_buf_item(outfd, data + offset, item_size,
				      item_idx);
			break;
		case XFS_LI_EFI:
			dump_efi_item(outfd, data + offset, item_size,
				      item_idx);
			break;
		case XFS_LI_IUNLINK:
			fprintf(outfd, "    [item %d] IUNLINK ino=%llu\n",
				item_idx,
				(unsigned long long)*(uint64_t *)
					(data + offset + 4));
			break;
		case XFS_LI_EFD:
			fprintf(outfd, "    [item %d] EFD (extent free done)\n",
				item_idx);
			break;
		default:
			break;
		}

		offset += item_size;
		item_idx++;
	}

	/*
	 * If structured walk found nothing and no trans_hdr seen,
	 * scan bytewise for XFS_LI_INODE in the raw data.
	 */
	if (item_idx == 0 && !skipped_trans_hdr) {
		for (offset = 0;
		     offset + (int)sizeof(struct xfs_inode_log_format) <= data_len;
		     offset++) {
			uint16_t *p = (uint16_t *)(data + offset);
			if (p[0] == XFS_LI_INODE &&
			    p[1] >= sizeof(struct xfs_inode_log_format) &&
			    offset + p[1] <= data_len) {
				dump_inode_item(outfd, data + offset, p[1],
						item_idx);
				item_idx++;
				offset += p[1] - 1;
			} else if (p[0] == XFS_LI_EFI &&
				   p[1] >= (int)sizeof(xfs_efi_log_format_t) &&
				   offset + p[1] <= data_len) {
				dump_efi_item(outfd, data + offset, p[1],
					      item_idx);
				item_idx++;
				offset += p[1] - 1;
			}
		}
	}
}

/* ─── Scan one journal window for log records ─── */

static int
scan_journal_window(recovery_context_t *ctx, FILE *outfd,
		    off_t window_off, size_t window_len,
		    const char *label)
{
	char *buf;
	ssize_t nread;
	int records_found = 0;
	size_t max_scan;

	/* Cap scan at 512MB */
	if (window_len > 512ULL * 1024 * 1024)
		max_scan = 512ULL * 1024 * 1024;
	else
		max_scan = window_len;

	if (ctx->flags & RECOV_FLAG_VERBOSE)
		printf("Pass 5: scanning %s window at off=%lld size=%zu\n",
			label, (long long)window_off, max_scan);

	buf = malloc(max_scan);
	if (!buf) {
		fprintf(stderr, "Pass 5: cannot allocate %zu bytes\n", max_scan);
		return -1;
	}

	nread = pread(ctx->device_fd, buf, max_scan, window_off);
	if (nread <= 0) {
		fprintf(stderr, "Pass 5: read error at %s offset %lld\n",
			label, (long long)window_off);
		free(buf);
		return -1;
	}

	/* Check first dword for diagnostics */
	{
		uint32_t first_word = be32_to_cpu(*(uint32_t *)buf);
		if (ctx->flags & RECOV_FLAG_VERBOSE)
			printf("Pass 5: first dword at %s: 0x%08x\n",
				label, first_word);
	}

	/* Scan for log record headers at 512-byte boundaries */
	for (size_t pos = 0;
	     pos + XLOG_HEADER_SIZE <= (size_t)nread;
	     pos += XLOG_HEADER_SIZE) {

		xlog_rec_header_t *head;
		uint32_t magic;
		int num_ops;
		int record_len;
		int op;

		head = (xlog_rec_header_t *)(buf + pos);
		magic = be32_to_cpu(head->h_magicno);

		if (magic != XLOG_HEADER_MAGIC_NUM)
			continue;

		num_ops = be32_to_cpu(head->h_num_logops);
		record_len = be32_to_cpu(head->h_len);

		/* Sanity checks */
		if (num_ops == 0 || num_ops > 500)
			continue;
		if (record_len < XLOG_HEADER_SIZE ||
		    record_len > 256 * 1024)
			continue;
		if (pos + (size_t)record_len > (size_t)nread)
			continue;

		records_found++;

		fprintf(outfd,
			"\n=== Record %d @ offset 0x%zx (%s) ===\n"
			"  magic=0x%x cycle=%u version=%u len=%d ops=%u\n"
			"  lsn=0x%llx tail_lsn=0x%llx prev_blk=%u fmt=%u\n",
			records_found, (size_t)window_off + pos,
			label,
			magic,
			be32_to_cpu(head->h_cycle),
			be32_to_cpu(head->h_version),
			record_len,
			num_ops,
			(unsigned long long)be64_to_cpu(head->h_lsn),
			(unsigned long long)be64_to_cpu(head->h_tail_lsn),
			be32_to_cpu(head->h_prev_block),
			be32_to_cpu(head->h_fmt));

		/* Walk log operations within this record */
		int data_len = record_len - XLOG_HEADER_SIZE;
		int data_pos = 0;

		for (op = 0; op < num_ops; op++) {
			xlog_op_header_t *oph;
			int oph_data_len;
			int op_data_off;

			/* Need at least an operation header */
			if (data_pos + (int)sizeof(xlog_op_header_t) > data_len)
				break;

			oph = (xlog_op_header_t *)(buf + pos +
				XLOG_HEADER_SIZE + data_pos);
			oph_data_len = be32_to_cpu(oph->oh_len);

			/*
			 * oh_len is the DATA portion only (not including
			 * the op header).  oh_len == 0 is valid.
			 */
			op_data_off = data_pos + (int)sizeof(xlog_op_header_t);
			if (op_data_off + oph_data_len > data_len)
				break;

			fprintf(outfd, "  [op %d] tid=%u len=%d "
				"client=0x%x flags=0x%x\n",
				op,
				be32_to_cpu(oph->oh_tid),
				oph_data_len,
				oph->oh_clientid,
				oph->oh_flags);

			if (oph_data_len > 0) {
				char *op_data = buf + pos +
					XLOG_HEADER_SIZE + op_data_off;
				parse_op_data(outfd, op_data,
					oph_data_len, op);
			}

			data_pos = op_data_off + oph_data_len;
		}
	}

	free(buf);
	return records_found;
}

/* ─── Public entry point ─── */

int
recover_journal_scan(recovery_context_t *ctx)
{
	struct xfs_mount *mp = ctx->mp;
	xfs_daddr_t log_start;
	int log_blocks;
	int bsize = mp->m_sb.sb_blocksize;
	off_t off_fsb, off_bb;
	size_t jsize_fsb, jsize_bb;
	int records_found = 0;
	FILE *outfd = NULL;
	char outpath[4096];

	log_start = mp->m_sb.sb_logstart;
	log_blocks = mp->m_sb.sb_logblocks;

	if (log_start == 0 || log_blocks == 0) {
		if (ctx->flags & RECOV_FLAG_VERBOSE)
			printf("Pass 5: no journal (external log device?)\n");
		return 0;
	}

	/*
	 * sb_logstart is nominally in FSB (filesystem blocks), but some
	 * implementations interpret it as BB (basic blocks).  We try both.
	 */
	off_fsb   = (off_t)log_start * bsize;
	off_bb    = (off_t)log_start * BBSIZE;
	jsize_fsb = (size_t)log_blocks * bsize;
	jsize_bb  = (size_t)log_blocks * BBSIZE;

	if (ctx->flags & RECOV_FLAG_VERBOSE) {
		printf("Pass 5: log_start=%llu log_blocks=%d bsize=%d\n"
		       "   FSB: off=%lld size=%zu\n"
		       "   BB:  off=%lld size=%zu\n",
		       (unsigned long long)log_start, log_blocks, bsize,
		       (long long)off_fsb, jsize_fsb,
		       (long long)off_bb, jsize_bb);
	}

	/* Create output file */
	snprintf(outpath, sizeof(outpath), "%s/journal_scan.txt",
		ctx->output_dir);
	outfd = fopen(outpath, "w");
	if (!outfd) {
		perror("fopen journal output");
		return -1;
	}

	fprintf(outfd, "# XFS Journal Scan\n");
	fprintf(outfd, "# device: %s\n", ctx->device_path);
	fprintf(outfd, "# log_start: %llu  log_blocks: %d  bsize: %d\n",
		(unsigned long long)log_start, log_blocks, bsize);

	/* Pass 1: try FSB interpretation */
	if (off_fsb != off_bb) {
		records_found = scan_journal_window(ctx, outfd,
			off_fsb, jsize_fsb, "FSB");
	}

	/* Pass 2: try BB interpretation if FSB found nothing */
	if (records_found <= 0) {
		int n = scan_journal_window(ctx, outfd,
			off_bb, jsize_bb, "BB");
		if (n > 0)
			records_found = n;
	}

	/*
	 * Pass 3: try midpoint of the filesystem (dblocks/2).
	 * Some XFS variants place the log near the midpoint
	 * regardless of what sb_logstart says.
	 */
	if (records_found <= 0) {
		off_t off_mid = (off_t)(mp->m_sb.sb_dblocks / 2) * bsize;
		size_t jsize_mid = (size_t)log_blocks * bsize;

		if (off_mid != off_fsb && off_mid != off_bb) {
			int n = scan_journal_window(ctx, outfd,
				off_mid, jsize_mid, "MID");
			if (n > 0)
				records_found = n;
		}
	}

	fclose(outfd);

	/* Register in manifest */
	{
		char relpath[512];
		snprintf(relpath, sizeof(relpath), "journal_scan.txt");
		manifest_add_file(ctx, RECOV_TYPE_C7, 0,
			"journal_scan", relpath, 0);
	}

	ctx->stats.chan[CHAN_C4] = records_found;

	if (ctx->flags & RECOV_FLAG_VERBOSE)
		printf("Pass 5: found %d log records\n", records_found);

	return 0;
}
