set -e
OUT="$1"
shift
FLAGS="$* -DTWILL_PERF_GUEST=1"
CFLAGS="-O2 -marm -mcpu=cortex-a15 -mfpu=neon -mfloat-abi=hard -fno-stack-protector"
rm -rf "$OUT/er"
mkdir -p "$OUT/er"
arm-linux-gnueabihf-gcc $CFLAGS -c tests/perf/guest/start.s -o "$OUT/start.o"
arm-linux-gnueabihf-gcc $CFLAGS -c tests/perf/guest/semihost.c -o "$OUT/semihost.o"
arm-linux-gnueabihf-gcc $CFLAGS -ffunction-sections -fdata-sections -fno-builtin -c tests/perf/guest/runtime.c -o "$OUT/runtime.o"
arm-linux-gnueabihf-g++ $FLAGS -fno-builtin -ffunction-sections -fdata-sections -c tests/perf/guest/pluck_support.cpp -o "$OUT/support.o"
arm-linux-gnueabihf-g++ $FLAGS -DTEST -DTWILL_PERF_COUNTERS=1 -Isrc -Ithird_party/eurorack -fno-builtin -c tests/perf/guest/pluck.cpp -o "$OUT/pluck.o"
i=0
pids=""
for f in $(find third_party/eurorack -name '*.cc' | sort) src/engine/PlaitsVoice.cpp src/perf/Counters.cpp; do
  i=$((i + 1))
  o="$OUT/er/$i.o"
  arm-linux-gnueabihf-g++ $FLAGS -DTEST -DTWILL_PERF_COUNTERS=1 -Isrc -Ithird_party/eurorack -include cstdio -w -ffunction-sections -fdata-sections -c "$f" -o "$o" &
  pids="$pids $!"
  if [ $((i % 8)) -eq 0 ]; then
    for p in $pids; do wait "$p"; done
    pids=""
  fi
done
for p in $pids; do wait "$p"; done
sh tests/perf/guest/build-plaits-rates.sh "$OUT/er" $FLAGS
arm-linux-gnueabihf-g++ -static -no-pie -nostdlib -Wl,--gc-sections -T tests/perf/guest/pluck.ld -o "$OUT/pluck.elf" \
  "$OUT/start.o" "$OUT/semihost.o" "$OUT/pluck.o" "$OUT/runtime.o" "$OUT/support.o" "$OUT/tape.o" "$OUT/er"/*.o \
  /usr/arm-linux-gnueabihf/lib/libm.a -lgcc
mkdir -p "$OUT/ee"
i=0
pids=""
for f in src/engine/Engine.cpp src/engine/Dispatch.cpp src/engine/Snapshot.cpp src/model/Project.cpp; do
  i=$((i + 1))
  o="$OUT/ee/$i.o"
  arm-linux-gnueabihf-g++ $FLAGS -DTEST -DTWILL_PERF_COUNTERS=1 -Isrc -Ithird_party/eurorack -include cstdio -w -ffunction-sections -fdata-sections -c "$f" -o "$o" &
  pids="$pids $!"
done
for p in $pids; do wait "$p"; done
arm-linux-gnueabihf-g++ $FLAGS -DTWILL_PERF_COUNTERS=1 -Isrc -Ithird_party/eurorack -fno-builtin -ffunction-sections -fdata-sections -c tests/perf/guest/engine_stubs.cpp -o "$OUT/engine_stubs.o"
arm-linux-gnueabihf-g++ $FLAGS -DTWILL_PERF_COUNTERS=1 -Isrc -Ithird_party/eurorack -fno-builtin -c tests/perf/guest/engine_check.cpp -o "$OUT/engine_check.o"
arm-linux-gnueabihf-g++ -static -no-pie -nostdlib -Wl,--gc-sections -T tests/perf/guest/pluck.ld -o "$OUT/engine.elf" \
  "$OUT/start.o" "$OUT/semihost.o" "$OUT/engine_check.o" "$OUT/runtime.o" "$OUT/support.o" "$OUT/engine_stubs.o" \
  "$OUT/ee"/*.o "$OUT/er"/*.o /usr/arm-linux-gnueabihf/lib/libm.a -lgcc
