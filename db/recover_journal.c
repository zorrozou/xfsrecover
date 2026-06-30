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
#include <sys/stat.h>

/* M5/B4 — xlog_unpack_data equivalent.
 *
 * iclog v2 writes replace the first __be32 of every BBSIZE-aligned chunk in
 * the record DATA area with the cycle number.  The original first __be32 of
 * each chunk is saved in rhead->h_cycle_data[i] (and rhead->h_ext[]
 * extension headers when h_size > 32K).
 *
 * Without unpacking, any inode log item or other op data that happens to
 * straddle a 512B boundary will see the second 4 bytes onward intact but
 * the first 4 bytes corrupted to a small cycle integer — typically 1 or 2.
 *
 * Implementation: walks first BBTOBB(h_len) chunks, for each chunk i replaces
 * dp[0..3] with h_cycle_data[i].  Skips beyond i=64 because we don't bother
 * supporting >32K iclogs in this pass (rare in practice; would need
 * h_ext[] extension headers we don't capture).
 */
static void
xlog_unpack_record_data(xlog_rec_header_t *rhead, char *dp, int data_len)
{
	int max_bb = data_len / BBSIZE;
	int i;
	int cap = (int)(sizeof(rhead->h_cycle_data) /
			sizeof(rhead->h_cycle_data[0]));
	if (max_bb > cap)
		max_bb = cap;
	for (i = 0; i < max_bb; i++) {
		__be32 saved = rhead->h_cycle_data[i];
		memcpy(dp + i * BBSIZE, &saved, sizeof(saved));
	}
}

/* Forward decl for cross-file use */
struct journal_inode_snapshot {
	xfs_ino_t	ino;
	uint16_t	di_mode;
	uint64_t	di_size;
	uint64_t	di_nblocks;
	uint32_t	di_nextents;
	int		di_format;
	uint64_t	di_lsn;       /* M11: log dinode flush sequence */
	int		has_dext;
	void		*dext_data;
	uint32_t	dext_size;
	int		has_ddata;
	void		*ddata;
	uint32_t	ddata_size;
};

/* Inject snapshot into recovered_inode_t and run through C1 output path. */
static void
journal_inject_inode(recovery_context_t *ctx,
		     struct journal_inode_snapshot *snap);

/* ─── Item-level parsers ─── */

static int
peek_item_type(char *data, int offset, int data_len)
{
	if (offset + 4 > data_len)
		return -1;
	return *(uint16_t *)(data + offset);
}

static void
dump_inode_item(FILE *outfd, char *item_data, int item_size, int item_idx,
		recovery_context_t *ctx)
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

	int dext_off = hdr_size + (int)sizeof(struct xfs_log_dinode);
	int dext_size = 0;
	void *dext_data = NULL;
	int ddata_size = 0;
	void *ddata = NULL;

	if ((ilf_fields & XFS_ILOG_DEXT) && ilf->ilf_dsize > 0) {
		int nrecs = ilf->ilf_dsize / sizeof(xfs_bmbt_rec_t);
		fprintf(outfd, "      [extents: %d records, dsize=%u]\n",
			nrecs, ilf->ilf_dsize);
		if (dext_off + (int)ilf->ilf_dsize <= item_size) {
			dext_size = ilf->ilf_dsize;
			dext_data = item_data + dext_off;
		}
	} else if ((ilf_fields & XFS_ILOG_DBROOT) && ilf->ilf_dsize > 0) {
		fprintf(outfd, "      [bmbt root: dsize=%u]\n", ilf->ilf_dsize);
		/* DBROOT: bmdr root in same place; don't decode for now */
	} else if ((ilf_fields & XFS_ILOG_DDATA) && ilf->ilf_dsize > 0) {
		fprintf(outfd, "      [local data: dsize=%u]\n", ilf->ilf_dsize);
		if (dext_off + (int)ilf->ilf_dsize <= item_size) {
			ddata_size = ilf->ilf_dsize;
			ddata = item_data + dext_off;
		}
	}

	/* M5/B3 — Inject this snapshot through the C1 recovery pipeline.
	 *
	 * The journal here may carry the snapshot of an inode that was just
	 * deleted (mode/size/extents still intact at journal commit time
	 * even though the on-disk inode buffer has since been zeroed by
	 * xfs_inode_uninit).  This is the only path that can reach those
	 * fields after a clean rm.
	 */
	if (ctx) {
		struct journal_inode_snapshot snap;
		memset(&snap, 0, sizeof(snap));
		snap.ino       = ino;
		snap.di_mode   = ldi->di_mode;
		snap.di_size   = ldi->di_size;
		snap.di_nblocks = ldi->di_nblocks;
		snap.di_nextents = ldi->di_nextents;
		snap.di_format = ldi->di_format;
		snap.di_lsn    = ldi->di_lsn;  /* M11: log dinode LSN (host endian in CPU log dinode) */
		if (dext_size > 0) {
			snap.has_dext   = 1;
			snap.dext_data  = dext_data;
			snap.dext_size  = dext_size;
		}
		if (ddata_size > 0) {
			snap.has_ddata = 1;
			snap.ddata     = ddata;
			snap.ddata_size = ddata_size;
		}
		journal_inject_inode(ctx, &snap);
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
parse_op_data(FILE *outfd, char *data, int data_len, int op_idx,
	      recovery_context_t *ctx)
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
					item_idx, ctx);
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
						item_idx, ctx);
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
		    const char *label){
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

		/* M5/B4: unpack cycle data — restore the first __be32 of
		 * each BBSIZE chunk in the data area from h_cycle_data[].
		 * Without this, any item that crosses a 512B boundary will
		 * have its first 4 bytes corrupted.
		 *
		 * We unpack into a private copy so subsequent header scans
		 * for further records still see the original cycle bytes. */
		int data_len_in_record = record_len - XLOG_HEADER_SIZE;
		char *unpacked_data = NULL;
		char *eff_data;  /* effective data pointer for op walking */
		if (data_len_in_record > 0) {
			unpacked_data = malloc(data_len_in_record);
			if (unpacked_data) {
				memcpy(unpacked_data,
					buf + pos + XLOG_HEADER_SIZE,
					data_len_in_record);
				xlog_unpack_record_data(head, unpacked_data,
					data_len_in_record);
				eff_data = unpacked_data;
			} else {
				eff_data = buf + pos + XLOG_HEADER_SIZE;
			}
		} else {
			eff_data = buf + pos + XLOG_HEADER_SIZE;
		}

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
		int data_len = data_len_in_record;
		int data_pos = 0;

		/* M5/B3 — CIL state machine.
		 *
		 * In modern XFS Continuous Item Logging (CIL) format, each
		 * op data is a single item segment (not a (type,size)-prefixed
		 * stream).  The first op of an item is its xfs_inode_log_format
		 * header (or buf/efi header), and the next ops carry the
		 * payload (inode core, then DEXT/DBROOT/DDATA based on
		 * ilf_fields).
		 *
		 * We track the most recent ilf seen and consume subsequent ops
		 * as its payload. */
		struct xfs_inode_log_format pending_ilf;
		int   pending_ilf_valid = 0;
		int   pending_phase     = 0;  /* 0 = expect core; 1 = expect dext/dbroot/ddata */
		struct journal_inode_snapshot pending_snap;

		for (op = 0; op < num_ops; op++) {
			xlog_op_header_t *oph;
			int oph_data_len;
			int op_data_off;

			/* Need at least an operation header */
			if (data_pos + (int)sizeof(xlog_op_header_t) > data_len)
				break;

			oph = (xlog_op_header_t *)(eff_data + data_pos);
			oph_data_len = be32_to_cpu(oph->oh_len);

			/*
			 * oh_len is the DATA portion only (not including
			 * the op header).  oh_len == 0 is valid.
			 * Defensive: bound oph_data_len to prevent runaway.
			 */
			op_data_off = data_pos + (int)sizeof(xlog_op_header_t);
			if (oph_data_len < 0 || oph_data_len > data_len)
				break;
			if (op_data_off + oph_data_len > data_len)
				break;

			fprintf(outfd, "  [op %d] tid=%u len=%d "
				"client=0x%x flags=0x%x\n",
				op,
				be32_to_cpu(oph->oh_tid),
				oph_data_len,
				oph->oh_clientid,
				oph->oh_flags);

			char *op_data = eff_data + op_data_off;

			if (oph_data_len > 0) {
				/* If pending ilf is waiting for payload(s),
				 * try to identify what this op carries. */
				if (pending_ilf_valid) {
					if (pending_phase == 0 &&
					    oph_data_len >=
						(int)sizeof(struct xfs_log_dinode)) {
						struct xfs_log_dinode *ldi =
							(struct xfs_log_dinode *)op_data;
						/* Sanity: di_magic is 'IN' = 0x494e */
						if (ldi->di_magic == 0x494e ||
						    ldi->di_magic == cpu_to_be16(0x494e)) {
							/* Capture inode core */
							pending_snap.di_mode    = ldi->di_mode;
							pending_snap.di_size    = ldi->di_size;
							pending_snap.di_nblocks = ldi->di_nblocks;
							pending_snap.di_nextents = ldi->di_nextents;
							pending_snap.di_format  = ldi->di_format;
							pending_snap.di_lsn     = ldi->di_lsn;
							fprintf(outfd,
								"    [INODE-CORE ino=%llu mode=0%o size=%llu fmt=%d nextents=%u lsn=0x%llx]\n",
								(unsigned long long)pending_snap.ino,
								(unsigned)ldi->di_mode,
								(unsigned long long)ldi->di_size,
								ldi->di_format,
								ldi->di_nextents,
								(unsigned long long)ldi->di_lsn);
							pending_phase = 1;
						}
					} else if (pending_phase == 1 &&
						   pending_ilf.ilf_dsize > 0 &&
						   oph_data_len == (int)pending_ilf.ilf_dsize) {
						/* Likely DEXT (extents) or DDATA payload */
						uint32_t fields = pending_ilf.ilf_fields;
						if (fields & XFS_ILOG_DEXT) {
							int nrecs = oph_data_len /
							    (int)sizeof(xfs_bmbt_rec_t);
							fprintf(outfd,
								"    [DEXT %d records, %d bytes]\n",
								nrecs, oph_data_len);
							pending_snap.has_dext  = 1;
							pending_snap.dext_data = op_data;
							pending_snap.dext_size = oph_data_len;
						} else if (fields & XFS_ILOG_DDATA) {
							fprintf(outfd,
								"    [DDATA %d bytes]\n",
								oph_data_len);
							pending_snap.has_ddata = 1;
							pending_snap.ddata     = op_data;
							pending_snap.ddata_size = oph_data_len;
						}
						/* Inject regardless of fork-fork transitions */
						if (ctx)
							journal_inject_inode(ctx, &pending_snap);
						pending_ilf_valid = 0;
					} else {
						/* Anything else terminates the pending ilf;
						 * inject what we have and reset. */
						if (ctx && pending_phase >= 1)
							journal_inject_inode(ctx, &pending_snap);
						pending_ilf_valid = 0;
					}
				}

				/* Recognize a new ilf header: small (~56B) and
				 * starts with ilf_type = XFS_LI_INODE. */
				if (!pending_ilf_valid &&
				    oph_data_len >=
					(int)sizeof(struct xfs_inode_log_format)) {
					uint16_t maybe_type =
						*(uint16_t *)op_data;
					if (maybe_type == XFS_LI_INODE) {
						struct xfs_inode_log_format *ilf =
							(struct xfs_inode_log_format *)op_data;
						pending_ilf = *ilf;
						pending_ilf_valid = 1;
						pending_phase = 0;
						memset(&pending_snap, 0, sizeof(pending_snap));
						pending_snap.ino = ilf->ilf_ino;
						fprintf(outfd,
							"    [ILF ino=%llu fields=0x%x dsize=%u]\n",
							(unsigned long long)ilf->ilf_ino,
							ilf->ilf_fields,
							ilf->ilf_dsize);
					}
				}

				/* Also keep the legacy bytewise-stream parser
				 * for non-CIL records (BUF/EFI prefixed by
				 * (type,size) inside a single op). */
				parse_op_data(outfd, op_data,
					oph_data_len, op, ctx);
			}

			data_pos = op_data_off + oph_data_len;
		}

		/* If a pending ilf still has unresolved payload at end of
		 * record, inject what we collected so far. */
		if (ctx && pending_ilf_valid && pending_phase >= 1)
			journal_inject_inode(ctx, &pending_snap);

		free(unpacked_data);
	}

	free(buf);
	return records_found;
}

/* M5/B3 — Inject snapshot of an inode found in journal into the C1
 * recovery flow.  The snapshot carries (at minimum) di_mode/di_size
 * and possibly an extent list (DEXT) or local data (DDATA).
 *
 * For the EXTENTS-format case we decode each xfs_bmbt_rec from snap->dext_data
 * and add to recovered_inode_t.extents[], then call recover_output_inode
 * just like the C1 inode_btree walker does.
 *
 * M11 — earliest-wins is correct for *deleted* inodes (we want the snapshot
 * before the rm commit) but WRONG for alive inodes whose on-disk buffer is
 * stale: there we want the LATEST snapshot, since that's what the kernel
 * would have replayed at mount time to recover the in-memory ifork.
 *
 * Strategy: collect all snapshots per-ino into a bucket, then resolve at
 * end-of-journal-scan:
 *   - If on-disk LSN exists (recovered_disk_lsn > 0)
 *     and any journal snapshot's lsn > disk_lsn → use latest journal snapshot
 *     (replace any existing C1 output for this ino).
 *   - If on-disk LSN absent (inode was freed/zeroed by rm before umount):
 *     use earliest valid snapshot (= di_mode != 0, has DEXT or DDATA),
 *     emitting through the regular C1 path.  This preserves M5 behavior.
 */
/* Cap on distinct inodes tracked for journal-aware replay.  4096 was too low
 * for a busy filesystem and silently dropped snapshots for ino #4097+.  Each
 * bucket is ~588 B, so 65536 costs ~38 MiB of BSS — cheap relative to the
 * 100+ GiB images we scan. */
#define MAX_JINJ_INO       65536
#define MAX_JINJ_PER_INO   8
struct jinj_snap_buf {
	uint64_t  di_lsn;
	uint16_t  di_mode;
	uint64_t  di_size;
	uint32_t  di_nextents;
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
	int       nsnaps;
	struct jinj_snap_buf snaps[MAX_JINJ_PER_INO];
};
static struct jinj_bucket jinj_buckets[MAX_JINJ_INO];
static int                jinj_bucket_n = 0;

static struct jinj_bucket *
jinj_bucket_find_or_alloc(xfs_ino_t ino)
{
	int i;
	for (i = 0; i < jinj_bucket_n; i++)
		if (jinj_buckets[i].ino == ino)
			return &jinj_buckets[i];
	if (jinj_bucket_n >= MAX_JINJ_INO)
		return NULL;
	jinj_buckets[jinj_bucket_n].ino    = ino;
	jinj_buckets[jinj_bucket_n].nsnaps = 0;
	return &jinj_buckets[jinj_bucket_n++];
}

static void
journal_inject_inode(recovery_context_t *ctx,
		     struct journal_inode_snapshot *snap)
{
	if (snap->ino == 0) return;
	(void)ctx;

	struct jinj_bucket *b = jinj_bucket_find_or_alloc(snap->ino);
	if (!b)
		return;
	if (b->nsnaps >= MAX_JINJ_PER_INO) {
		/* Drop oldest (= snaps[0]) to keep the most recent N — payloads
		 * are malloc'd, so free first. */
		if (b->snaps[0].dext_data) free(b->snaps[0].dext_data);
		if (b->snaps[0].ddata)     free(b->snaps[0].ddata);
		memmove(&b->snaps[0], &b->snaps[1],
			sizeof(b->snaps[0]) * (MAX_JINJ_PER_INO - 1));
		b->nsnaps = MAX_JINJ_PER_INO - 1;
	}

	struct jinj_snap_buf *s = &b->snaps[b->nsnaps];
	memset(s, 0, sizeof(*s));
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
			s->has_dext  = 1;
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
	b->nsnaps++;
}

/* Build a recovered_inode_t from a captured snap and emit it through the
 * specified output path (recover_output_inode for new, recover_replace_inode
 * for replay-overwrite). */
static void
emit_snap(recovery_context_t *ctx, xfs_ino_t ino,
	  struct jinj_snap_buf *s, int is_replay)
{
	/* Skip non-regular for now */
	if ((s->di_mode & 0170000) == 0) return;

	recovered_inode_t *ri = calloc(1, sizeof(*ri));
	if (!ri) return;
	ri->ino       = ino;
	ri->di_mode   = s->di_mode;
	ri->di_size   = s->di_size;
	ri->del_tier  = is_replay ? DEL_NONE : DEL_HIGH;
	ri->fmt       = s->di_format;
	ri->nextents  = (int)s->di_nextents;
	ri->di_lsn    = s->di_lsn;
	ri->from_journal = 1;

	if (s->has_dext && s->dext_size > 0) {
		int nrecs = s->dext_size / sizeof(xfs_bmbt_rec_t);
		if (nrecs > 0) {
			ri->extents = calloc(nrecs, sizeof(*ri->extents));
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

	if (is_replay) {
		recover_replace_inode(ctx, ri);
	} else {
		/* B1: count journal-injected file once (C4 channel). */
		ctx->stats.inodes_high_conf++;
		ctx->stats.chan[CHAN_C4]++;
		ctx->stats.inodes_recovered++;
		recover_output_inode(ctx, ri);
	}

	free(ri->extents);
	free(ri->local_data);
	free(ri->name);
	free(ri);
}

/* M11 — resolve all journal snapshots and emit final outputs.  Called
 * after all journal records have been parsed.
 *
 * For each ino bucket:
 *  - Look up on-disk LSN via recover_disk_lsn_lookup().
 *  - If on-disk record exists:
 *      Pick latest journal snapshot with mode != 0 AND payload present
 *      (DEXT for EXTENTS, DDATA for LOCAL).  If its LSN > disk LSN,
 *      emit as a replay (overwrites the stale C1 output).  Otherwise
 *      do nothing — the on-disk version Pass 2 wrote is already current.
 *  - If no on-disk record:
 *      Pick earliest snapshot with mode != 0 AND payload present (the
 *      "before delete" state).  Emit as fresh C1.
 */
static void
journal_resolve_snapshots(recovery_context_t *ctx)
{
	int b;
	int replay = !(ctx->flags & RECOV_FLAG_NO_REPLAY);

	for (b = 0; b < jinj_bucket_n; b++) {
		struct jinj_bucket *bucket = &jinj_buckets[b];
		if (bucket->nsnaps == 0)
			continue;

		uint64_t disk_lsn = 0;
		int has_disk = recover_disk_lsn_lookup(ctx, bucket->ino, &disk_lsn);

		struct jinj_snap_buf *picked = NULL;
		int is_replay = 0;

		if (has_disk && replay) {
			/* Find latest snapshot with mode!=0 and payload */
			int i;
			for (i = bucket->nsnaps - 1; i >= 0; i--) {
				struct jinj_snap_buf *s = &bucket->snaps[i];
				if (s->di_mode == 0)
					continue;
				if (!s->has_dext && !s->has_ddata)
					continue;
				if (s->di_lsn > disk_lsn) {
					picked = s;
					is_replay = 1;
				}
				break;  /* latest payload-bearing wins; older are stale */
			}
		}

		if (!picked) {
			/* No on-disk version, OR replay disabled, OR latest journal
			 * snapshot is older/equal to disk — fall back to the M5
			 * earliest-payload-bearing snapshot path (deleted-file recovery).
			 */
			int i;
			for (i = 0; i < bucket->nsnaps; i++) {
				struct jinj_snap_buf *s = &bucket->snaps[i];
				if (s->di_mode == 0)
					continue;
				if (!s->has_dext && !s->has_ddata)
					continue;
				picked = s;
				is_replay = 0;
				break;
			}
			/* Skip if on-disk version exists AND C1 actually output this
			 * inode (don't duplicate).  But has_disk just means C1 SAW
			 * the inode — it may have skipped it as DEL_NONE (live inode
			 * in a crash scenario).  In that case C1 produced no output,
			 * so M5 should emit — the journal DEXT has the extent map
			 * (including fragmented extents) that lets us reassemble. */
			if (picked && has_disk && !is_replay) {
				recovered_file_t *rf;
				int already_output = 0;
				for (rf = ctx->file_list; rf; rf = rf->next) {
					if (rf->ino == bucket->ino) {
						already_output = 1;
						break;
					}
				}
				if (already_output)
					picked = NULL;
			}
		}

		if (picked)
			emit_snap(ctx, bucket->ino, picked, is_replay);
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
}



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

	/* M11 — resolve all collected snapshots.  Earliest-wins for deleted
	 * inodes, latest-wins (replay) for alive inodes whose on-disk fields
	 * are stale relative to a journal commit. */
	journal_resolve_snapshots(ctx);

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
