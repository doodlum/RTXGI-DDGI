#!/bin/zsh
T="$(cd "$(dirname "$0")" && pwd)"; cd "$T/../../../.."; S=${RTXGI_TEST_OUT:-/tmp/rtxgi-tests}; mkdir -p $S; C=samples/test-harness/config
mkdir -p $S/final2
keep() { for r in 4 8; do cp $S/q-$1-$r/log.txt $S/final2/$1$2-$r.$(date +%H%M%S).log 2>/dev/null; done }
export RTXGI_RT_ONLY_COPIES=1
for m in s-lod s-tex s-dxr w-lod w-tex w-dxr w-lod-rr w-dxr-rr w-lod-r45 w-dxr-r45 w-lod-ov w-dxr-ov d-20k d-20k-dxr d-20k-static d-rest d-20k-mov d-20k-rr d-20k-dxr-rr a-0 a-1 a-2 a-3 s-lod-ac s-dxr-ac w-lod-ac w-dxr-ac d-20k-ac d-20k-dxr-ac w-lod-ov-ac w-dxr-ov-ac s-lod w-lod d-20k s-dxr w-dxr w-lod-ov s-lod-h s-dxr-h w-lod-h w-dxr-h w-lod-ac-h w-dxr-ac-h; do
  STALL=40 REPS="4 8" $T/bench4.sh $m; keep $m
done
for p in 1 2 3; do echo "profile $p"; RTXGI_SW_PROFILE=$p STALL=40 REPS="4 8" $T/bench4.sh w-lod; keep w-lod .p$p; done
for l in 8 32; do for m in s-lod s-dxr s-lod-ac s-dxr-ac; do echo "lights $l"; RTXGI_TEST_LIGHTS=$l STALL=60 LIMIT=400 REPS="4 8" $T/bench4.sh $m; keep $m .l$l; done; done
echo "lights 32 all"; for m in s-lod s-lod-ac; do RTXGI_LIGHTS_ALL=1 RTXGI_TEST_LIGHTS=32 STALL=60 LIMIT=400 REPS="4 8" $T/bench4.sh $m; keep $m .l32all; done
unset RTXGI_RT_ONLY_COPIES
echo "dynamic"
SEQ="100000 1 1" STALL=25 $T/guard.sh $C/x-d-20k-static.ini $S/v9-static | cut -c1-60
SEQ="100000 1 1" STALL=25 $T/guard.sh $C/x-d-rest.ini $S/v9-rest | cut -c1-60
RTXGI_CAMERA_WALK=300 SEQ="100000 1 1" STALL=25 $T/guard.sh $C/x-d-rest.ini $S/v9-restwalk | cut -c1-60
SEQ="100000 1 1" STALL=25 $T/guard.sh $C/x-d-20k-mov.ini $S/v9-mov | cut -c1-60
RTXGI_CAMERA_WALK=600 RTXGI_CAMERA_WALK_AMP=80 SEQ="100000 1 1" STALL=25 $T/guard.sh $C/x-w-lod.ini $S/v9-walk | cut -c1-60
RTXGI_CAMERA_WALK=600 RTXGI_CAMERA_WALK_AMP=80 SEQ="100000 1 1" STALL=25 $T/guard.sh $C/x-w-stream.ini $S/v9-stream | cut -c1-60
RTXGI_CAMERA_JUMP="400 90" SEQ="100000 1 1" STALL=25 $T/guard.sh $C/x-w-lod.ini $S/v9-jump | cut -c1-60
RTXGI_CAMERA_JUMP="400 90" SEQ="398 2 8" STALL=40 $T/guard.sh $C/x-w-lod-ac.ini $S/v9-jump-ac 9 | cut -c1-60
RTXGI_WORLD_CHANGE=400 SEQ="398 2 8" STALL=40 $T/guard.sh $C/x-s-lod-ac.ini $S/v9-world-ac 9 | cut -c1-60
RTXGI_CAMERA_WALK=600 RTXGI_CAMERA_WALK_AMP=80 SEQ="100000 1 1" STALL=60 LOAD=240 $T/guard.sh $C/x-w-200k.ini $S/v9-w-200k 12 | cut -c1-60
SEQ="100000 1 1" STALL=60 LOAD=240 $T/guard.sh $C/x-d-200k-over.ini $S/v9-200k-over 12 | cut -c1-60
for m in now slow; do RTXGI_RT_VIEW=1 SEQ="500 130 3" STALL=20 $T/guard.sh $C/x-d-wake-$m.ini $S/v9-wake-$m 9 | cut -c1-40; done
echo "wake"; for i in 0 1 2; do python3 $T/imgdiff.py $S/v9-wake-slow/R-BackBuffer-$i.png $S/v9-wake-now/R-BackBuffer-$i.png; done
for m in s-lod s-tex s-dxr s-lod-ac s-dxr-ac s-lod-h w-lod w-dxr w-lod-h w-dxr-h; do SEQ="900 20 2" STALL=25 $T/guard.sh $C/x-$m.ini $S/v9-$m 9 | cut -c1-40; done
RTXGI_DDGI_SM50=0 SEQ="900 20 2" STALL=25 $T/guard.sh $C/x-s-lod.ini $S/v9-s-lod-sm0 9 | cut -c1-40
d() { echo "$1 vs $2 (frame $3)"; python3 $T/imgdiff.py $S/v9-$1/R-BackBuffer-$3.png $S/v9-$2/R-BackBuffer-$4.png; }
d s-lod s-dxr 1 1; d s-tex s-dxr 1 1; d s-lod s-tex 1 1; d s-dxr s-dxr 0 1; d s-lod-ac s-dxr-ac 1 1; d s-lod-ac s-lod 1 1; d s-dxr-ac s-dxr 1 1
d w-lod w-dxr 1 1; d w-lod w-lod 0 1; d s-lod-h s-lod 1 1; d w-lod-h w-lod 1 1; d w-dxr-h w-dxr 1 1; d w-lod-h w-dxr-h 1 1
d s-lod s-lod-sm0 0 0; d s-lod s-lod-sm0 1 1
echo "jump-ac"; for i in 2 3 4; do python3 $T/imgdiff.py $S/v9-jump-ac/R-BackBuffer-7.png $S/v9-jump-ac/R-BackBuffer-$i.png; done
echo "world-ac"; for i in 1 2 4 7; do python3 $T/imgdiff.py $S/v9-world-ac/R-BackBuffer-0.png $S/v9-world-ac/R-BackBuffer-$i.png; done
echo "ALL DONE"
