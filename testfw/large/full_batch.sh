#!/bin/bash
# Full-dataset scenarios on the master copy, one at a time.  Each output is
# graded (with --orig for PARTIAL files) and removed only when grading
# succeeded; results go to /data1/full_results/<scenario>/.
#   full_batch.sh <tool> <scenario>...
TOOL=$1; shift
for sc in "$@"; do
	ORIGIN=master GT=/data1/gt_master.tsv TOOL=$TOOL OUT_BASE=/data2/runs \
		bash "$HOME/tools/scenario.sh" "full_$sc" "$sc" -q
	R=/data2/runs/full_$sc; lost=-; [ -f "$R/lost.list" ] && lost=$R/lost.list
	mkdir -p "/data1/full_results/$sc"
	if sudo python3 "$HOME/tools/evaluate.py" /data1/gt_master.tsv "$lost" "$R/out" \
		--orig /data/zorrozou_home --json "/data1/full_results/$sc/eval.json" \
		> "/data1/full_results/$sc/eval.txt" 2>&1; then
		sudo cp "$R"/{run.json,tool.out,tool.err} "$R/out/manifest.json" "/data1/full_results/$sc/" 2>/dev/null
		sudo rm -rf "$R/out"
	else
		echo "grading failed for $sc; output kept in $R/out"
	fi
done
