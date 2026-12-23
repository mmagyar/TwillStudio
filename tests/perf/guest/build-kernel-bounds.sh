set -e
OUT="$1"
DSP="$2"
shift 2
FLAGS="$* -DTEST -DTWILL_PERF_COUNTERS=1 -Isrc -Ithird_party/eurorack -Ithird_party/dr_libs -include cstdio -w -ffunction-sections -fdata-sections"
i=0
pids=""
for f in tests/perf/guest/kernel_bounds.cpp src/engine/PlaitsVoice.cpp src/engine/Engine.cpp src/engine/Dispatch.cpp src/engine/Effects.cpp src/engine/Snapshot.cpp src/engine/Sample.cpp src/engine/Resampler.cpp src/model/Project.cpp src/perf/Counters.cpp src/perf/RealtimeAudit.cpp; do
  i=$((i + 1))
  arm-linux-gnueabihf-g++ $FLAGS -c "$f" -o "$OUT/$i.o" &
  pids="$pids $!"
done
for p in $pids; do wait "$p"; done
arm-linux-gnueabihf-g++ -static -Wl,--gc-sections -o "$OUT/kernel_bounds" "$OUT"/*.o "$DSP"/dsp*.o "$DSP"/rate*.o
