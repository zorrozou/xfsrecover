#!/bin/bash
# XFS data recovery test framework - common library
#
# Path / device configuration is fully env-driven so the same scripts work on:
#   - the production test server (/mnt/work + /dev/vdb*),
#   - a developer laptop with loop-mounted sparse files (testfw/local-run.sh),
#   - CI workers under whatever path they prefer.
#
# Defaults below match the original test-server layout for backward
# compatibility with run_all.sh (no env exports needed when running there).
set -u

# Source root: where this lib lives.  testfw/local-run.sh sets TESTFW_DIR
# explicitly; the production driver run_all.sh also sets it.
: "${TESTFW_DIR:=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)}"

WORK=${WORK:-/mnt/work}
TARGET_MNT=${TARGET_MNT:-/mnt/target}
LOG_DIR=${LOG_DIR:-$WORK/logs}
MANIFEST_DIR=${MANIFEST_DIR:-$WORK/manifests}
RECOVER_BASE=${RECOVER_BASE:-$WORK/recover_out}
TOOL=${TOOL:-$WORK/xfs_recover/build/db/xfsrecover}

# Device whitelist.  Both fields are env-overridable: tests on the production
# server keep the /dev/vdb1..5 default; loopback / dev tooling can pass its
# own list (e.g. ALLOWED_DEVS="/dev/loop42 /dev/loop43" for local-run.sh).
ALLOWED_DEVS=${ALLOWED_DEVS:-"/dev/vdb1 /dev/vdb2 /dev/vdb3 /dev/vdb4 /dev/vdb5"}

die() { echo "[FATAL] $*" >&2; exit 1; }
log() { echo "[$(date +%H:%M:%S)] $*"; }

assert_allowed_dev() {
    local dev="$1"
    for d in $ALLOWED_DEVS; do
        [ "$dev" = "$d" ] && return 0
    done
    die "DEVICE $dev NOT IN WHITELIST ($ALLOWED_DEVS); refuse to operate."
}

# Prepare XFS filesystem
# Usage: xfs_prepare <dev> [mkfs_opts...]
xfs_prepare() {
    local dev="$1"; shift
    local extra="$*"
    assert_allowed_dev "$dev"
    # Aggressive unmount: device, target, and any stray mounts
    for mp in $(mount | grep "$dev" | awk '{print $3}'); do
        sudo umount "$mp" 2>/dev/null || sudo umount -l "$mp" 2>/dev/null || true
    done
    sudo umount "$dev" 2>/dev/null || sudo umount -l "$dev" 2>/dev/null || true
    sudo umount "$TARGET_MNT" 2>/dev/null || sudo umount -l "$TARGET_MNT" 2>/dev/null || true
    sleep 1
    log "mkfs.xfs $dev (opts: $extra)"
    sudo mkfs.xfs -f -m crc=1 -m reflink=0 $extra "$dev" || die "mkfs.xfs failed"
    sudo mount -o noatime "$dev" "$TARGET_MNT" || die "mount failed"
    sudo chown ubuntu:ubuntu "$TARGET_MNT"
    log "mounted $dev at $TARGET_MNT (noatime)"
}

# Record file metadata
# Usage: xfs_record <filepath> <manifest_file>
xfs_record() {
    local f="$1" mani="$2"
    local ino size md5
    mkdir -p "$(dirname "$mani")" 2>/dev/null || true
    ino=$(stat -c %i "$f")
    size=$(stat -c %s "$f")
    md5=$(md5sum "$f" | awk '{print $1}')
    echo "$ino|$size|$md5|$f" >> "$mani"
    log "record: ino=$ino size=$size md5=$md5 path=$f"
}

# Show extent layout
# Usage: xfs_extents <filepath>
xfs_extents() {
    local f="$1"
    sudo xfs_bmap -v "$f" 2>/dev/null || sudo filefrag -v "$f" 2>/dev/null | grep -E "ext:|extents found" | tail -5
}

# Unmount target filesystem completely
xfs_detach() {
    sync
    sudo umount "$TARGET_MNT" 2>/dev/null || true
    # Ensure it's really gone
    for i in $(seq 1 5); do
        mount | grep -q "$TARGET_MNT" || break
        sudo umount "$TARGET_MNT" 2>/dev/null || true
        sleep 1
    done
    log "unmounted $TARGET_MNT"
}

# Run xfsrecover tool
# Usage: xfs_run_recover <dev> [output_dir]
# Outputs the output directory path on stdout (for capture).
# All log messages and tool output go to stderr.
xfs_run_recover() {
    local dev="$1"
    local outdir="${2:-$RECOVER_BASE/$(date +%Y%m%d_%H%M%S)}"
    assert_allowed_dev "$dev"
    mkdir -p "$outdir"
    log "running xfsrecover on $dev -> $outdir" >&2
    local start_ts=$(date +%s)
    (cd "$outdir" && sudo "$TOOL" "$dev" >&2)
    local rc=$?
    local end_ts=$(date +%s)
    log "xfsrecover exit=$rc, elapsed=$((end_ts - start_ts))s" >&2
    echo "$outdir"
}

# Verify recovered files against manifest
# manifest format: ino|size|md5|original_path
# Recovery tool creates: RECOVER/{offset}_{index}_file
# Strategy: for each manifest entry, brute-force check all recovered files
xfs_verify() {
    local mani="$1"
    local rdir="${2:-./RECOVER}"
    local total=0 ok=0 missing=0
    log "verifying recovery: manifest=$mani recover_dir=$rdir"

    [ ! -d "$rdir" ] && { log "ERROR: recover dir $rdir not found"; return 1; }

    # Build list of recovered files (cached)
    local rf_cache
    rf_cache=$(mktemp)
    find "$rdir" -maxdepth 1 -type f > "$rf_cache"
    local rf_count
    rf_count=$(wc -l < "$rf_cache")
    log "recovered files in $rdir: $rf_count"

    while IFS='|' read -r ino size md5 path; do
        total=$((total + 1))
        local fname
        fname=$(basename "$path")
        local found=""

        while read -r rf; do
            [ -z "$rf" ] && continue
            local rsize
            rsize=$(stat -c %s "$rf" 2>/dev/null || echo 0)
            # Recovered file must be >= original size (block-aligned recovery)
            if [ "$rsize" -ge "$size" ] 2>/dev/null; then
                local rmd5
                rmd5=$(head -c "$size" "$rf" 2>/dev/null | md5sum | awk '{print $1}')
                if [ "$rmd5" = "$md5" ]; then
                    found="$rf"
                    break
                fi
            fi
        done < "$rf_cache"

        if [ -z "$found" ]; then
            missing=$((missing + 1))
            echo "  MISS ino=$ino size=$size $fname"
        else
            ok=$((ok + 1))
            echo "  OK   ino=$ino size=$size $fname -> $(basename "$found")"
        fi
    done < "$mani"

    rm -f "$rf_cache"

    local pct="0"
    [ "$total" -gt 0 ] && pct=$((ok * 100 / total))
    echo "---"
    log "RESULT: $ok/$total recovered ($pct%) missing=$missing"
    [ "$ok" -eq "$total" ]
}

# Generate test files of various sizes
# Usage: xfs_gen_files <target_dir> <count> [size_mb]
xfs_gen_files() {
    local dir="$1" count="$2" size_mb="${3:-1}"
    mkdir -p "$dir"
    for i in $(seq 1 "$count"); do
        dd if=/dev/urandom of="$dir/file_${i}.bin" bs=1M count="$size_mb" 2>/dev/null
    done
    log "generated $count files ($size_mb MB each) in $dir"
}

# Generate files with known signatures (for C6 carving tests)
# Usage: xfs_gen_sig_files <target_dir>
xfs_gen_sig_files() {
    local dir="$1"
    mkdir -p "$dir"

    # JPEG
    printf '\xff\xd8\xff\xe0\x00\x10JFIF\x00\x01\x01\x00\x00\x01\x00\x01\x00\x00' > "$dir/test.jpg"
    dd if=/dev/urandom bs=1K count=50 2>/dev/null >> "$dir/test.jpg"
    printf '\xff\xd9' >> "$dir/test.jpg"

    # PNG
    printf '\x89PNG\r\n\x1a\n' > "$dir/test.png"
    dd if=/dev/urandom bs=1K count=30 2>/dev/null >> "$dir/test.png"

    # PDF
    echo '%PDF-1.4' > "$dir/test.pdf"
    dd if=/dev/urandom bs=1K count=40 2>/dev/null >> "$dir/test.pdf"

    # GZIP
    printf '\x1f\x8b\x08' > "$dir/test.gz"
    dd if=/dev/urandom bs=1K count=20 2>/dev/null >> "$dir/test.gz"

    # SQLite
    printf 'SQLite format 3\x00' > "$dir/test.db"
    dd if=/dev/urandom bs=1K count=100 2>/dev/null >> "$dir/test.db"

    # XML
    echo '<?xml version="1.0"?>' > "$dir/test.xml"
    dd if=/dev/urandom bs=1K count=10 2>/dev/null >> "$dir/test.xml"

    # JSON
    echo '{"data": "' > "$dir/test.json"
    dd if=/dev/urandom bs=1K count=15 2>/dev/null >> "$dir/test.json"
    echo '"}' >> "$dir/test.json"

    log "generated signature test files in $dir"
}

log "lib_xfs_test.sh loaded (v1). TOOL=$TOOL"
