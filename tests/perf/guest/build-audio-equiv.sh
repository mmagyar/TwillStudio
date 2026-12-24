set -e
OUT="$1"
shift
FLAGS="$* -DTWILL_PERF_GUEST=1 -mno-unaligned-access"
CFLAGS="-O2 -marm -mcpu=cortex-a15 -mfpu=neon -mfloat-abi=hard -fno-stack-protector -ffp-contract=off"
rm -rf "$OUT/objs"
mkdir -p "$OUT/objs"
arm-linux-gnueabihf-gcc $CFLAGS -c tests/perf/guest/start.s -o "$OUT/start.o"
arm-linux-gnueabihf-gcc $CFLAGS -c tests/perf/guest/semihost.c -o "$OUT/semihost.o"
arm-linux-gnueabihf-gcc $CFLAGS -ffunction-sections -fdata-sections -fno-builtin -c tests/perf/guest/runtime.c -o "$OUT/runtime.o"
arm-linux-gnueabihf-g++ $FLAGS -fno-builtin -ffunction-sections -fdata-sections -c tests/perf/guest/audio_equiv_support.cpp -o "$OUT/support.o"
arm-linux-gnueabihf-g++ $FLAGS -DTEST -DTWILL_PERF_COUNTERS=1 -Isrc -Ithird_party/eurorack -fno-builtin -ffunction-sections -fdata-sections -c tests/perf/guest/audio_equiv_stubs.cpp -o "$OUT/stubs.o"
i=0
pids=""
for f in $(find third_party/eurorack -name '*.cc' | sort) src/engine/PlaitsVoice.cpp src/engine/Engine.cpp src/engine/Dispatch.cpp src/engine/Effects.cpp src/engine/Snapshot.cpp src/model/Project.cpp src/perf/Counters.cpp; do
  i=$((i + 1))
  case "$f" in
    third_party/*) o="$OUT/objs/dsp$i.o" ;;
    *) o="$OUT/objs/$i.o" ;;
  esac
  arm-linux-gnueabihf-g++ $FLAGS -DTEST -DTWILL_PERF_COUNTERS=1 -Isrc -Ithird_party/eurorack -include cstdio -w -ffunction-sections -fdata-sections -c "$f" -o "$o" &
  pids="$pids $!"
  if [ $((i % 8)) -eq 0 ]; then
    for p in $pids; do wait "$p"; done
    pids=""
  fi
done
for p in $pids; do wait "$p"; done
sh tests/perf/guest/build-plaits-rates.sh "$OUT/objs" $FLAGS
for rate in 24000 32000 48000; do
  arm-linux-gnueabihf-g++ $FLAGS -DTEST -DTWILL_PERF_COUNTERS=1 "-DEQUIV_SAMPLE_RATE=$rate" -Isrc -Ithird_party/eurorack -fno-builtin -ffunction-sections -fdata-sections -c tests/perf/guest/audio_equivalence.cpp -o "$OUT/main_$rate.o"
  arm-linux-gnueabihf-g++ -static -no-pie -nostdlib -Wl,--gc-sections -T tests/perf/guest/pluck.ld -o "$OUT/audio_equiv_$rate.elf" \
    "$OUT/start.o" "$OUT/semihost.o" "$OUT/main_$rate.o" "$OUT/runtime.o" "$OUT/support.o" "$OUT/stubs.o" "$OUT/tape.o" "$OUT/objs"/*.o \
    /usr/arm-linux-gnueabihf/lib/libm.a -lgcc
done
