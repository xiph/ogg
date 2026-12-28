/* Shared helpers for the libogg fuzz targets.
 *
 * Every target is a libFuzzer-style LLVMFuzzerTestOneInput() and builds
 * with libFuzzer, AFL++ (afl-clang-fast -fsanitize=fuzzer) or the
 * standalone replay driver in standalone_main.c.
 */
#ifndef LIBOGG_FUZZ_COMMON_H
#define LIBOGG_FUZZ_COMMON_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

/* Invariant check that survives NDEBUG. */
#define FUZZ_CHECK(cond)                                                  \
  do {                                                                    \
    if (!(cond)) {                                                        \
      fprintf(stderr, "FUZZ_CHECK failed: %s (%s:%d)\n", #cond, __FILE__, \
              __LINE__);                                                  \
      abort();                                                            \
    }                                                                     \
  } while (0)

/* xorshift32: deterministic filler so that small inputs can describe large
   packets and irregular chunk sizes. */
static inline uint32_t fuzz_rng(uint32_t *s) {
  uint32_t x = *s ? *s : 0x9e3779b9u;
  x ^= x << 13;
  x ^= x >> 17;
  x ^= x << 5;
  return *s = x;
}

/* Sequential reader over the fuzz input; reads past the end yield zeros. */
typedef struct {
  const uint8_t *p;
  size_t left;
} fuzz_in;

static inline uint8_t in_u8(fuzz_in *in) {
  if (!in->left) return 0;
  in->left--;
  return *in->p++;
}
static inline uint16_t in_u16(fuzz_in *in) {
  uint16_t v = in_u8(in);
  return (uint16_t)(v | (in_u8(in) << 8));
}
static inline uint32_t in_u32(fuzz_in *in) {
  uint32_t v = in_u16(in);
  return v | ((uint32_t)in_u16(in) << 16);
}

/* Allocation fault injection (fuzz_alloc.c).  libogg itself is compiled with
   -include fuzz_alloc.h so that its malloc/realloc/calloc go through these
   wrappers.  With a negative countdown (the default) nothing ever fails. */
void fuzz_alloc_arm(int countdown);
int fuzz_alloc_failed(void);

/* A control byte >= 0xF0 arms the injector: the (c & 15)-th allocation made
   by libogg from now on fails.  ~6% of random inputs, so the bulk of the
   corpus still exercises the no-failure paths. */
static inline void fuzz_alloc_arm_from(uint8_t c) {
  fuzz_alloc_arm(c >= 0xF0 ? (c & 0x0F) : -1);
}

#endif
