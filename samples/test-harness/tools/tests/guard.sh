#!/bin/zsh
setopt nonomatch
# usage: guard.sh <config> <out> [maxGB] ; runs once, logs RSS, kills over the limit or after frame 1000 / timeout
T="$(cd "$(dirname "$0")" && pwd)"; cd "$T/../../../.."
P='wine64-preloader.*TestHarness'
if pgrep -f "$P" >/dev/null; then echo BUSY; exit 1; fi
MAX=${3:-9}; D=out/run/d3d12/sponza; rm -rf $D; rm -f out/run/d3d12/log.txt
RTXGI_SCREENSHOT_SEQ="${SEQ:-900 20 3}" ./run-macos.sh "$1" > "$2.run.txt" 2>&1 &
peak=0; start=$(date +%s)
for i in {1..${LIMIT:-300}}; do
  sleep 2
  pid=$(pgrep -f "$P" | head -1); [ -z "$pid" ] && { [ $i -gt 10 ] && break; continue; }
  rss=$(ps -o rss= -p $pid 2>/dev/null | tr -d ' '); rss=$((${rss:-0}/1048576.0))
  (( rss > peak )) && peak=$rss
  if (( rss > MAX )); then echo "OVER LIMIT: $rss GB"; break; fi
  grep -q "Frame 1000:" out/run/d3d12/log.txt 2>/dev/null && break
  # stall watchdog: the app logs every 100 frames; no new line for ${STALL:-24} polls (after ${LOAD:-45} polls to load) = hung or black
  n=$(grep -c "^Frame " out/run/d3d12/log.txt 2>/dev/null); n=${n:-0}
  if [ "$n" != "$lastn" ]; then lastn=$n; lasti=$i; fi
  if (( i > ${LOAD:-45} && i - ${lasti:-0} > ${STALL:-24} )) && [ "$n" = 0 ]; then echo "STALLED: no frame after $((i*2)) s"; break; fi
  if (( n > 0 && i - lasti > ${STALL:-24} )); then echo "STALLED at $n00 frames"; break; fi
done
for p in $(pgrep -f "$P"); do kill $p; done; sleep 3; for p in $(pgrep -f "$P"); do kill -9 $p; done
mkdir -p "$2"; cp $D/R-BackBuffer-*.png "$2"/ 2>/dev/null || true; cp out/run/d3d12/log.txt "$2"/log.txt
echo "peak RSS ${peak} GB, $(( $(date +%s) - start )) s, last: $(grep "^Frame " "$2"/log.txt | tail -1 | cut -c1-230)"
