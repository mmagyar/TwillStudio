set -e
OUT="$1"
DSP="$2"
shift 2
arm-linux-gnueabihf-g++ "$@" -DTEST -Isrc -Ithird_party/eurorack -include cstdio -w -c tests/perf/guest/chord_wake.cpp -o "$OUT/chord_wake.o"
arm-linux-gnueabihf-g++ -static -Wl,--gc-sections -o "$OUT/chord_wake" "$OUT/chord_wake.o" "$DSP"/dsp*.o
