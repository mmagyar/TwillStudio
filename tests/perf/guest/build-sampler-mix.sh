set -e
OUT="$1"
GUEST="$2"
shift 2
FLAGS="$* -DTWILL_PERF_GUEST=1 -DTEST -Isrc -Ithird_party/eurorack -ffunction-sections -fdata-sections"
arm-linux-gnueabihf-g++ $FLAGS -include cstdio -w -c src/engine/Engine.cpp -o "$OUT/engine.o"
for spec in 0:mono 1:stereo 2:edges 3:overread; do
  index="${spec%%:*}"
  name="${spec#*:}"
  arm-linux-gnueabihf-g++ $FLAGS -fno-builtin -fno-access-control "-DSAMPLER_MIX_CASE=$index" -c tests/perf/guest/sampler_mix.cpp -o "$OUT/$name.o"
  arm-linux-gnueabihf-g++ -static -no-pie -nostdlib -Wl,--gc-sections -T tests/perf/guest/sampler_mix.ld -o "$OUT/$name.elf" \
    "$GUEST/start.o" "$GUEST/semihost.o" "$OUT/$name.o" "$OUT/engine.o" "$OUT/tape.o" \
    /usr/arm-linux-gnueabihf/lib/libm.a -lgcc
done
