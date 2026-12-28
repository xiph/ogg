# libogg fuzz targets

Three libFuzzer-style targets (`LLVMFuzzerTestOneInput`) for `framing.c` and
`bitwise.c`. They build with libFuzzer, AFL++ or, through
`standalone_main.c`, as plain replay programs with any C compiler.

| Target | Exercises | Checks |
|---|---|---|
| `fuzz_sync_demux` | `ogg_sync_buffer`/`wrote` fed in irregular chunks, `ogg_sync_pageout` or `ogg_sync_pageseek`, demux into up to eight logical streams, `packetpeek`, `ogg_page_checksum_set`, injected `ogg_sync_reset`/`ogg_stream_reset`/`ogg_stream_reset_serialno` | page header and body consistency, `pageseek` return value accounting, peek equals out, increasing `packetno` |
| `fuzz_stream_roundtrip` | `ogg_stream_packetin`, multi-part `ogg_stream_iovecin`, `pageout`, `pageout_fill`, `flush`, `flush_fill`, end of stream, length-overflow rejection; then decodes its own output | packets out are identical to packets in; no holes, no resync |
| `fuzz_bitpack` | every `oggpack_*` and `oggpackB_*` entry point, including invalid widths and reads past the end | an independent bit-at-a-time model of the buffer, every value read and the reader position |

## Building

`fuzz/build.sh fuzz|asan|cov|corpus` builds everything described below from a
source checkout (clang required); the outputs go to `fuzz/out/<mode>/`.
Seeds are in `fuzz/corpus/<target>/`, the dictionary is `fuzz/ogg.dict`.

`fuzz_sync_demux` wants libogg built with `-DDISABLE_CRC`
(`configure --disable-crc`), otherwise almost every mutated page is rejected
by the checksum. `fuzz_stream_roundtrip` works either way and is more useful
with checksums enabled.

Allocation failures are injected by compiling libogg with
`-include fuzz/fuzz_alloc.h` and linking `fuzz_alloc.c`; an input byte arms
the injector. Without the forced include the targets still build and run,
the injector simply never fires.

```
clang -g -O1 -fsanitize=fuzzer-no-link -DDISABLE_CRC -Iinclude \
      -include fuzz/fuzz_alloc.h -c src/framing.c src/bitwise.c
clang -g -O1 -c fuzz/fuzz_alloc.c
clang -g -O1 -fsanitize=fuzzer -Iinclude -Ifuzz fuzz/fuzz_sync_demux.c \
      framing.o bitwise.o fuzz_alloc.o -o fuzz_sync_demux
```

## Input formats

Described at the top of each source file. `fuzz_sync_demux` takes a raw Ogg
bitstream whose last four bytes are also read as control bytes, so existing
`.ogg` files can be used as seeds unchanged.

## API contract assumptions

The targets stay inside the documented contract in two places where libogg
does no checking of its own: `oggpack_writetrunc()` is never asked to
truncate to more bits than have been written, and `oggpack_adv1()` is never
called on a reader that is at or past the end of its buffer.
