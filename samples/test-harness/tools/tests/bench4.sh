#!/bin/zsh
# usage: bench4.sh <mode>... ; REPS (default "0 1 2"); no screenshots; prints the mean frame time over frames 400..1000
T="$(cd "$(dirname "$0")" && pwd)"; cd "$T/../../../.."; C=samples/test-harness/config; S=${RTXGI_TEST_OUT:-/tmp/rtxgi-tests}; mkdir -p $S
for m in "$@"; do line="$m:"; for r in ${=REPS:-0 1 2}; do
  out=$(SEQ="100000 1 1" RTXGI_TRACE_REPEAT=$r LIMIT=${LIMIT:-120} LOAD=${LOAD:-32} STALL=${STALL:-6} $T/guard.sh $C/x-$m.ini $S/q-$m-$r ${MAXGB:-9})
  case "$out" in *STALLED*|*BUSY*|*OVER*) echo "$line x$r $out" | cut -c1-200; exit 1;; esac
  ms=$(grep "^Frame " $S/q-$m-$r/log.txt | awk -F'[ :]+' '$2>=400 && $2<=1000 {s+=$3; n++} END {if(n) printf "%.2f", s/n; else print "?"}')
  line="$line  x$r=$ms"
done; echo "$line"; done
