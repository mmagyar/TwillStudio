set -e
OUT="$1"
shift
i=0
pids=""
for rate in 24000 32000; do
  for f in $(find third_party/eurorack/plaits/dsp -name '*.cc' | sort) src/engine/PlaitsDspRate.cpp; do
    i=$((i + 1))
    arm-linux-gnueabihf-g++ "$@" -DTEST -DTWILL_PERF_COUNTERS=1 "-DPLAITS_SAMPLE_RATE=$rate" -Isrc -Ithird_party/eurorack \
      -include cstdio -include src/engine/PlaitsRate.h -w -ffunction-sections -fdata-sections -c "$f" -o "$OUT/rate$i.o" &
    pids="$pids $!"
    if [ $((i % 8)) -eq 0 ]; then
      for p in $pids; do wait "$p"; done
      pids=""
    fi
  done
done
for p in $pids; do wait "$p"; done
