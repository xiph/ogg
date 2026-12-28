#!/usr/bin/env bash
# Build the libogg fuzz targets from a source checkout.
#
#   fuzz/build.sh fuzz     libFuzzer, no sanitizers
#   fuzz/build.sh asan     libFuzzer + ASan + UBSan
#   fuzz/build.sh cov      clang source coverage with the replay driver
#   fuzz/build.sh corpus   regenerate the seed corpus into fuzz/corpus
#
# Environment: CC (default clang), OGG_SRC (default: parent of this
# directory), OUT (default fuzz/out/<mode>).
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
MODE="${1:-fuzz}"
OGG_SRC="${OGG_SRC:-$HERE/..}"
OUT="${OUT:-$HERE/out/$MODE}"
CC="${CC:-clang}"
TARGETS=(fuzz_sync_demux fuzz_stream_roundtrip fuzz_bitpack)

mkdir -p "$OUT/include/ogg"
# config_types.h normally comes from configure or cmake.
sed -e 's/@INCLUDE_INTTYPES_H@/1/' -e 's/@INCLUDE_STDINT_H@/1/' \
    -e 's/@INCLUDE_SYS_TYPES_H@/1/' \
    -e 's/@SIZE16@/int16_t/' -e 's/@USIZE16@/uint16_t/' \
    -e 's/@SIZE32@/int32_t/' -e 's/@USIZE32@/uint32_t/' \
    -e 's/@SIZE64@/int64_t/' -e 's/@USIZE64@/uint64_t/' \
    "$OGG_SRC/include/ogg/config_types.h.in" > "$OUT/include/ogg/config_types.h"

INC=(-I"$OUT/include" -I"$OGG_SRC/include")
BASE=(-g -O1 -fno-omit-frame-pointer -Wall -Wextra -Wno-unused-parameter)
INSTR=()
LINK_ENGINE=(-fsanitize=fuzzer)
DRIVER=()

case "$MODE" in
  fuzz)
    INSTR=(-fsanitize=fuzzer-no-link) ;;
  asan)
    INSTR=(-fsanitize=fuzzer-no-link,address,undefined -fno-sanitize-recover=undefined)
    LINK_ENGINE=(-fsanitize=fuzzer,address,undefined) ;;
  cov)
    INSTR=(-fprofile-instr-generate -fcoverage-mapping)
    BASE=(-g -O0 -Wall -Wextra -Wno-unused-parameter)
    LINK_ENGINE=(-fprofile-instr-generate)
    DRIVER=("$HERE/standalone_main.c") ;;
  corpus)
    obj=()
    for f in framing bitwise; do
      $CC "${BASE[@]}" "${INC[@]}" -c "$OGG_SRC/src/$f.c" -o "$OUT/$f.o"
      obj+=("$OUT/$f.o")
    done
    $CC "${BASE[@]}" "${INC[@]}" "$HERE/gen_corpus.c" "${obj[@]}" -o "$OUT/gen_corpus"
    mkdir -p "$HERE/corpus"
    "$OUT/gen_corpus" "$HERE/corpus"
    exit 0 ;;
  *)
    echo "unknown mode: $MODE" >&2; exit 2 ;;
esac

# Two copies of libogg: checksum verification off (for mutated bitstreams)
# and on (for the round-trip target, whose pages carry valid checksums).
# Both route their allocations through the fault injector.
build_lib() { # $1=tag, rest=extra flags
  local tag="$1"; shift
  for f in framing bitwise; do
    $CC "${BASE[@]}" "${INSTR[@]}" "${INC[@]}" -include "$HERE/fuzz_alloc.h" "$@" \
        -c "$OGG_SRC/src/$f.c" -o "$OUT/${f}_$tag.o"
  done
}
build_lib nocrc -DDISABLE_CRC
build_lib crc

# The injector is not instrumented.
$CC -g -O1 -c "$HERE/fuzz_alloc.c" -o "$OUT/fuzz_alloc.o"

for t in "${TARGETS[@]}"; do
  tag=nocrc
  [ "$t" = fuzz_stream_roundtrip ] && tag=crc
  $CC "${BASE[@]}" "${INSTR[@]}" "${INC[@]}" -I"$HERE" "${LINK_ENGINE[@]}" \
      "$HERE/$t.c" "${DRIVER[@]}" \
      "$OUT/framing_$tag.o" "$OUT/bitwise_$tag.o" "$OUT/fuzz_alloc.o" \
      -o "$OUT/$t"
  echo "built $OUT/$t"
done
