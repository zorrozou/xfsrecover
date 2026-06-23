#!/bin/bash
# run_all_matrix.sh <dev> <label>
# Generate corpus once, run all 5 scenarios on <dev>, audit each, print matrices.
set -u
DEV="$1"; LABEL="$2"
HERE="$(cd "$(dirname "$0")" && pwd)"
CORPUS="${CORPUS:-/mnt/work/corpus}"
TOOL=${TOOL:-/mnt/work/xfs_recover/build/db/xfsrecover}

if [ ! -f "$CORPUS/corpus.manifest" ]; then
	echo "=== generating corpus ==="
	bash "$HERE/gen_corpus.sh" "$CORPUS"
fi
echo "corpus: $(wc -l < "$CORPUS/corpus.manifest") files"

for SCEN in rm-clean rm-dirty reformat-xfs reformat-ext4 sb-corrupt; do
	OUT="/mnt/work/matout/${LABEL}_${SCEN}"
	rm -rf "$OUT"; mkdir -p "$OUT"
	echo "########## $LABEL / $SCEN ##########"
	TOOL="$TOOL" bash "$HERE/run_scenario.sh" "$DEV" "$SCEN" "$CORPUS" "$OUT" 2>&1 | tail -1
	python3 "$HERE/audit.py" "$CORPUS/corpus.manifest" "$OUT/RECOVER" "$SCEN" 2>&1
done
echo "########## MATRIX DONE ($LABEL) ##########"
