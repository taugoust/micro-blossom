#!/usr/bin/env bash
# Classify, parse and check one on-core run's log.
#   oncore_report.sh ONCORE_DIR SET_DIR VARIANT
#     ONCORE_DIR  the run's oncore directory (run.log; its batches/manifest.json describes the batches the run
#                 packed, e.g. ONCORE_BATCH_SHOTS=256)
#     SET_DIR     the set directory (graph.json, expected.txt, shots.bin, model-VARIANT.bin, batches-VARIANT/)
#     VARIANT     plain | offloading
# The batch manifest is ONCORE_DIR/batches/manifest.json when the run has one, else
# SET_DIR/batches-VARIANT/manifest.json (the set's own batching).
# Writes ONCORE_DIR/classify-VARIANT.json, parse-VARIANT.json, parse-VARIANT.log and log-counts-VARIANT.txt.
# Exit 0 only if the parse passes (every mismatch logged and classified TIE or expected-status) and every batch's
# LOG count equals its firmware mismatch count.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
if [ $# -ne 3 ]; then echo "usage: $0 ONCORE_DIR SET_DIR plain|offloading" >&2; exit 2; fi
R=$1; S=$2; V=$3
case "$V" in plain|offloading) ;; *) echo "variant must be plain or offloading" >&2; exit 2 ;; esac
MAN=$R/batches/manifest.json
[ -f "$MAN" ] || MAN=$S/batches-$V/manifest.json
python3 -I "$HERE/oncore_mismatch.py" "$R/run.log" "$MAN" "$S" --variant "$V" --out "$R/classify-$V.json" > "$R/classify-$V.log" 2>&1 \
  || { echo "classify failed: $R/classify-$V.log"; exit 1; }
python3 -I "$HERE/oncore_parse.py" "$R/run.log" "$MAN" "$R/parse-$V.json" --mhz 737 --classify "$R/classify-$V.json" \
  > "$R/parse-$V.log" 2>&1
PARSE_RC=$?
python3 -I - "$R/run.log" > "$R/log-counts-$V.txt" <<'EOF'
import re, sys
logged, mism, over = {}, {}, []
for line in open(sys.argv[1]):
    if line.startswith("LOG "):
        m = re.match(r"LOG (\d+) count=(\d+)", line)
        logged[int(m.group(1))] = int(m.group(2))
    elif line.startswith("BATCH "):
        b = int(line.split()[1])
        mism[b] = int(re.search(r"mismatches=(-?\d+)", line).group(1))
bad = []
for b in sorted(mism):
    n = logged.get(b, 0)
    if n != mism[b]:
        bad.append((b, mism[b], n))
print("batches %d, mismatches %d, logged %d" % (len(mism), sum(mism.values()), sum(logged.values())))
print("LOG_COUNT_EQUALS_MISMATCHES %s (%d of %d batches equal)" % (
    "PASS" if not bad else "FAIL", len(mism) - len(bad), len(mism)))
for b, m, n in bad:
    print("  batch %d: mismatches %d, LOG count %d" % (b, m, n))
sys.exit(1 if bad else 0)
EOF
LOGCOUNT_RC=$?
python3 -I -c "import json,sys; d=json.load(open(sys.argv[1])); print('classes', d['classes'])" "$R/classify-$V.json"
cat "$R/log-counts-$V.txt"
grep -E '^(validated|PASS|NOT validated|ERROR)' "$R/parse-$V.log" | head -20
if [ "$PARSE_RC" = 0 ] && [ "$LOGCOUNT_RC" = 0 ]; then echo "REPORT PASS"; exit 0; fi
echo "REPORT FAIL (parse rc=$PARSE_RC, log counts rc=$LOGCOUNT_RC)"
exit 1
