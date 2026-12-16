set -e
OUT="$1"
PLUCK="$2"
shift 2
FLAGS="$*"
for spec in 0:held 1:changing 2:held_auto 3:changing_auto; do
  index="${spec%%:*}"
  name="${spec#*:}"
  arm-linux-gnueabihf-g++ $FLAGS -DTEST "-DCHORDS_CASE=$index" -Isrc -Ithird_party/eurorack -fno-builtin -c tests/perf/guest/chords.cpp -o "$OUT/$name.o"
  arm-linux-gnueabihf-g++ -static -no-pie -nostdlib -Wl,--gc-sections,--allow-multiple-definition -T tests/perf/guest/pluck.ld \
    -o "$OUT/$name.elf" "$PLUCK/start.o" "$PLUCK/semihost.o" "$PLUCK/runtime.o" "$PLUCK/support.o" \
    "$OUT/$name.o" "$OUT/tape.o" "$PLUCK/er"/*.o /usr/arm-linux-gnueabihf/lib/libm.a -lgcc
done
