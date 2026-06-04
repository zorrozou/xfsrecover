#!/bin/bash
# Phase 0 Baseline Tests: current xfsrecover tool
# Tests P0.3 ~ P0.8
set -u

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/lib_xfs_test.sh"

TS=$(date +%Y%m%d_%H%M%S)
TEST_LOG="$LOG_DIR/p0_baseline_${TS}.log"
mkdir -p "$LOG_DIR" "$MANIFEST_DIR" "$RECOVER_BASE"

exec > >(tee "$TEST_LOG") 2>&1

log "========== Phase 0 Baseline Tests =========="
log "Tool: $TOOL"
log "Log: $TEST_LOG"

# ─── P0.3: vdb1 (10G) single-extent files ───
run_p03() {
    local dev=/dev/vdb1
    local mani="$MANIFEST_DIR/p03_vdb1_10g.mani"
    log "=== P0.3: vdb1 (10G) single-extent files ==="

    xfs_prepare "$dev"
    > "$mani"

    # Small files (single extent, < block size)
    for i in $(seq 1 10); do
        dd if=/dev/urandom of="$TARGET_MNT/small_${i}.bin" bs=512 count=$((RANDOM % 20 + 1)) 2>/dev/null
        xfs_record "$TARGET_MNT/small_${i}.bin" "$mani"
    done

    # Medium files (1-10 MB, likely single extent)
    for i in $(seq 1 5); do
        dd if=/dev/urandom of="$TARGET_MNT/med_${i}.bin" bs=1M count=$((RANDOM % 10 + 1)) 2>/dev/null
        xfs_record "$TARGET_MNT/med_${i}.bin" "$mani"
    done

    # Show extent layout for one file
    xfs_extents "$TARGET_MNT/small_1.bin"

    xfs_detach

    local outdir
    outdir=$(xfs_run_recover "$dev" "$RECOVER_BASE/p03_${TS}")
    xfs_verify "$mani" "$outdir/RECOVER"
}

# ─── P0.4: vdb2 (100G) multi-extent + dir structure ───
run_p04() {
    local dev=/dev/vdb2
    local mani="$MANIFEST_DIR/p04_vdb2_100g.mani"
    log "=== P0.4: vdb2 (100G) multi-extent files ==="

    xfs_prepare "$dev"
    > "$mani"

    # Multi-extent files (fill FS partially first, then create large files)
    mkdir -p "$TARGET_MNT"/{docs,media,backup,logs}

    # Fill ~20G with fragmented allocation pattern
    for i in $(seq 1 50); do
        dd if=/dev/urandom of="$TARGET_MNT/logs/log_${i}" bs=1M count=400 2>/dev/null &
    done
    wait

    # Delete half to create holes
    rm -f "$TARGET_MNT"/logs/log_*[0-4]

    # Create target files (should be fragmented across the holes)
    dd if=/dev/urandom of="$TARGET_MNT/docs/report.pdf" bs=1M count=500 2>/dev/null
    xfs_record "$TARGET_MNT/docs/report.pdf" "$mani"
    xfs_extents "$TARGET_MNT/docs/report.pdf"

    dd if=/dev/urandom of="$TARGET_MNT/media/video.dat" bs=1M count=200 2>/dev/null
    xfs_record "$TARGET_MNT/media/video.dat" "$mani"
    xfs_extents "$TARGET_MNT/media/video.dat"

    # Small text files
    for i in $(seq 1 20); do
        base64 /dev/urandom | head -c $((RANDOM % 10000 + 1000)) > "$TARGET_MNT/docs/note_${i}.txt"
        xfs_record "$TARGET_MNT/docs/note_${i}.txt" "$mani"
    done

    xfs_detach

    local outdir
    outdir=$(xfs_run_recover "$dev" "$RECOVER_BASE/p04_${TS}")
    xfs_verify "$mani" "$outdir/RECOVER"
}

# ─── P0.5: vdb3 (500G) large file count ───
run_p05() {
    local dev=/dev/vdb3
    local mani="$MANIFEST_DIR/p05_vdb3_500g.mani"
    log "=== P0.5: vdb3 (500G) many files ==="

    xfs_prepare "$dev"
    > "$mani"

    # Generate 200 files across multiple directories
    mkdir -p "$TARGET_MNT"/{A,B,C,D,E}
    for d in A B C D E; do
        for i in $(seq 1 40); do
            dd if=/dev/urandom of="$TARGET_MNT/$d/data_${i}.bin" bs=1M count=$((RANDOM % 50 + 1)) 2>/dev/null
            xfs_record "$TARGET_MNT/$d/data_${i}.bin" "$mani"
        done &
    done
    wait

    log "Total files recorded: $(wc -l < "$mani")"

    xfs_detach

    local start_ts=$(date +%s)
    local outdir
    outdir=$(xfs_run_recover "$dev" "$RECOVER_BASE/p05_${TS}")
    local elapsed=$(($(date +%s) - start_ts))
    log "P0.5 vdb3 500G: tool elapsed=${elapsed}s"
    xfs_verify "$mani" "$outdir/RECOVER"
}

# ─── P0.6: vdb1 (10G) file signature types ───
run_p06() {
    local dev=/dev/vdb1
    local mani="$MANIFEST_DIR/p06_vdb1_sig.mani"
    log "=== P0.6: vdb1 (10G) file signatures ==="

    xfs_prepare "$dev"
    > "$mani"

    xfs_gen_sig_files "$TARGET_MNT/sigs"
    for f in "$TARGET_MNT"/sigs/*; do
        xfs_record "$f" "$mani"
    done

    # Additional known content files
    echo "Hello World! This is a test text file." > "$TARGET_MNT/readme.txt"
    xfs_record "$TARGET_MNT/readme.txt" "$mani"

    python3 -c "print('A'*4096)" > "$TARGET_MNT/onesect.txt" 2>/dev/null || \
        dd if=/dev/zero bs=4096 count=1 2>/dev/null | tr '\0' 'A' > "$TARGET_MNT/onesect.txt"
    xfs_record "$TARGET_MNT/onesect.txt" "$mani"

    xfs_detach

    local outdir
    outdir=$(xfs_run_recover "$dev" "$RECOVER_BASE/p06_${TS}")
    xfs_verify "$mani" "$outdir/RECOVER"
}

# ─── P0.7: vdb2 (100G) nested dirs + symlinks ───
run_p07() {
    local dev=/dev/vdb2
    local mani="$MANIFEST_DIR/p07_vdb2_dirs.mani"
    log "=== P0.7: vdb2 (100G) directory structures ==="

    xfs_prepare "$dev"
    > "$mani"

    # Deep directory structure
    local deep="$TARGET_MNT/a/b/c/d/e/f/g"
    mkdir -p "$deep"
    for i in $(seq 1 5); do
        dd if=/dev/urandom of="$deep/file_${i}.bin" bs=1M count=5 2>/dev/null
        xfs_record "$deep/file_${i}.bin" "$mani"
    done

    # Many small files in flat dir
    mkdir -p "$TARGET_MNT/flat"
    for i in $(seq 1 100); do
        echo "file content $i - $(date)" > "$TARGET_MNT/flat/f_${i}.txt"
        xfs_record "$TARGET_MNT/flat/f_${i}.txt" "$mani"
    done

    # Symlinks
    echo "symlink target data" > "$TARGET_MNT/symtarget.txt"
    xfs_record "$TARGET_MNT/symtarget.txt" "$mani"
    ln -s symtarget.txt "$TARGET_MNT/link_to_target"
    ln -s "$deep/file_1.bin" "$TARGET_MNT/link_to_deep_file"

    xfs_detach

    local outdir
    outdir=$(xfs_run_recover "$dev" "$RECOVER_BASE/p07_${TS}")
    xfs_verify "$mani" "$outdir/RECOVER"
}

# ─── P0.8: vdb4 (2T) large files, sparse, stress ───
run_p08() {
    local dev=/dev/vdb4
    local mani="$MANIFEST_DIR/p08_vdb4_2t.mani"
    log "=== P0.8: vdb4 (2T) large & sparse files ==="

    xfs_prepare "$dev"
    > "$mani"

    # Sparse file (1G hole in the middle)
    dd if=/dev/urandom of="$TARGET_MNT/sparse.bin" bs=1M count=100 2>/dev/null
    truncate -s 1G "$TARGET_MNT/sparse.bin" 2>/dev/null || true
    dd if=/dev/urandom of="$TARGET_MNT/sparse.bin" bs=1M count=100 oflag=append conv=notrunc 2>/dev/null
    xfs_record "$TARGET_MNT/sparse.bin" "$mani"
    xfs_extents "$TARGET_MNT/sparse.bin"

    # Large file (5G)
    dd if=/dev/urandom of="$TARGET_MNT/large.bin" bs=1M count=5120 2>/dev/null
    xfs_record "$TARGET_MNT/large.bin" "$mani"

    # Many small files in single dir
    mkdir -p "$TARGET_MNT/many"
    for i in $(seq 1 200); do
        dd if=/dev/urandom of="$TARGET_MNT/many/f_${i}.dat" bs=4K count=$((RANDOM % 100 + 1)) 2>/dev/null
    done
    for i in $(seq 1 200); do
        xfs_record "$TARGET_MNT/many/f_${i}.dat" "$mani"
    done

    log "Total files recorded for P0.8: $(wc -l < "$mani")"

    xfs_detach

    local start_ts=$(date +%s)
    local outdir
    outdir=$(xfs_run_recover "$dev" "$RECOVER_BASE/p08_${TS}")
    local elapsed=$(($(date +%s) - start_ts))
    log "P0.8 vdb4 2T: tool elapsed=${elapsed}s"
    xfs_verify "$mani" "$outdir/RECOVER"
}

# ─── Main ───
log "Starting baseline tests at $(date)"

run_p03
run_p04
run_p05
run_p06
run_p07
run_p08

log "========== Phase 0 Baseline Complete =========="
log "Log: $TEST_LOG"
