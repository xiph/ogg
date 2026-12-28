/* libogg bit packer (oggpack_* LSb-first and oggpackB_* MSb-first), checked
 * against an independent bit-at-a-time model.
 *
 * Phase 1 drives the writer (write, writealign, writecopy, writetrunc,
 * reset) and after every operation compares bit count, byte count and buffer
 * contents with the model.  Phase 2 reads the result back, and phase 3 reads
 * the raw fuzz input, with read/look/adv/read1/look1/adv1 in arbitrary order
 * including requests that run off the end; every returned value and the
 * reader position are compared with the model.
 *
 * Input layout:
 *   byte 0      bit0: MSb-first (oggpackB_*) instead of LSb-first
 *   byte 1      allocation fault injection (see fuzz_common.h)
 *   bytes 2-3   length of the write program; the rest is the read program
 */
#include <string.h>
#include <ogg/ogg.h>
#include "fuzz_common.h"

#define MODEL_BYTES (1 << 16)

static unsigned char model[MODEL_BYTES + 8];
static long mbits;
static int msb;

/* ---- thin dispatch over the two bit orders ---- */
#define PICK(fn) (msb ? oggpackB_##fn : oggpack_##fn)

static void model_put(int bit) {
  if (bit) model[mbits >> 3] |= (unsigned char)(msb ? 0x80 >> (mbits & 7)
                                                    : 1 << (mbits & 7));
  mbits++;
}

static int src_bit(const unsigned char *p, long i) {
  return msb ? (p[i >> 3] >> (7 - (i & 7))) & 1 : (p[i >> 3] >> (i & 7)) & 1;
}

static void model_trunc(long bits) {
  long i;
  for (i = bits; i < mbits; i++)
    model[i >> 3] &= (unsigned char)~(msb ? 0x80 >> (i & 7) : 1 << (i & 7));
  mbits = bits;
}

static void check_writer(oggpack_buffer *b) {
  FUZZ_CHECK(PICK(writecheck)(b) == 0);
  FUZZ_CHECK(PICK(bits)(b) == mbits);
  FUZZ_CHECK(PICK(bytes)(b) == (mbits + 7) / 8);
  FUZZ_CHECK(memcmp(PICK(get_buffer)(b), model, (size_t)((mbits + 7) / 8)) ==
             0);
}

/* Returns 0 if the writer is still alive afterwards. */
static int write_phase(oggpack_buffer *b, fuzz_in *in, const uint8_t *data,
                       size_t size) {
  while (in->left) {
    uint8_t op = in_u8(in);
    int invalid = 0;
    switch (op & 7) {
      case 0:
      case 1:
      case 2: {
        uint32_t v = in_u32(in);
        int n = in_u8(in) % 36 - 1; /* -1..34; valid range is 0..32 */
        int i;
        if (n >= 0 && n <= 32) {
          if (mbits + n > MODEL_BYTES * 8L) return 0;
          if (msb)
            for (i = n - 1; i >= 0; i--) model_put((v >> i) & 1);
          else
            for (i = 0; i < n; i++) model_put((v >> i) & 1);
        } else {
          invalid = 1;
        }
        /* bits above n must be ignored */
        PICK(write)(b, (unsigned long)v | ((op & 8) ? ~0xffffffffUL : 0), n);
        break;
      }
      case 3:
        while (mbits & 7) model_put(0);
        PICK(writealign)(b);
        break;
      case 4:
      case 5: {
        /* copy a bit range that starts on a byte boundary of the input */
        size_t off = in_u16(in) % size;
        long bits = (long)(in_u16(in) % ((size - off) * 8 + 1));
        long i;
        if ((op & 7) == 5 && bits > 64) bits %= 65;
        if (mbits + bits > MODEL_BYTES * 8L) return 0;
        for (i = 0; i < bits; i++) model_put(src_bit(data + off, i));
        PICK(writecopy)(b, (void *)(data + off), bits);
        break;
      }
      case 6: {
        /* truncating beyond the current length is outside the API contract */
        long bits = mbits ? (long)(in_u32(in) % (uint32_t)(mbits + 1)) : 0;
        model_trunc(bits);
        PICK(writetrunc)(b, bits);
        break;
      }
      default:
        model_trunc(0);
        PICK(reset)(b);
        break;
    }
    if (PICK(writecheck)(b) != 0) {
      /* the writer tears itself down on bad arguments and on allocation
         failure; nothing else may kill it */
      FUZZ_CHECK(invalid || fuzz_alloc_failed());
      FUZZ_CHECK(PICK(get_buffer)(b) == NULL);
      FUZZ_CHECK(PICK(bytes)(b) == 0 && PICK(bits)(b) == 0);
      /* writes to a dead writer are ignored */
      PICK(write)(b, 1, 1);
      PICK(writealign)(b);
      PICK(reset)(b);
      PICK(writetrunc)(b, 0);
      FUZZ_CHECK(PICK(writecheck)(b) != 0);
      return -1;
    }
    FUZZ_CHECK(!invalid);
    check_writer(b);
  }
  return 0;
}

/* Expected value of the next n bits at bit position pos of buf. */
static unsigned long expect_bits(const unsigned char *buf, long pos, int n) {
  unsigned long v = 0;
  int i;
  if (msb) {
    for (i = 0; i < n; i++) v = (v << 1) | (unsigned long)src_bit(buf, pos + i);
  } else {
    for (i = 0; i < n; i++) v |= (unsigned long)src_bit(buf, pos + i) << i;
  }
  return v;
}

static void read_phase(const unsigned char *src, long bytes, fuzz_in in) {
  oggpack_buffer b;
  /* exact-size copy so that any overread is a heap-buffer-overflow */
  unsigned char *buf = (unsigned char *)malloc(bytes ? (size_t)bytes : 1);
  long total = bytes * 8, pos = 0;
  int dead = 0;

  if (!buf) return;
  memcpy(buf, src, (size_t)bytes);
  PICK(readinit)(&b, buf, (int)bytes);

  while (in.left) {
    uint8_t op = in_u8(&in);
    switch (op & 7) {
      case 0:
      case 6:
      case 7: { /* read; case 7 looks first */
        int n = in_u8(&in) % 36 - 1;
        int ok = !dead && n >= 0 && n <= 32 && pos + n <= total;
        long r;
        if ((op & 7) == 7) {
          r = PICK(look)(&b, n);
          FUZZ_CHECK(ok ? (unsigned long)r == expect_bits(buf, pos, n)
                        : r == -1);
        }
        r = PICK(read)(&b, n);
        if (ok) {
          FUZZ_CHECK((unsigned long)r == expect_bits(buf, pos, n));
          pos += n;
        } else {
          FUZZ_CHECK(r == -1);
          dead = 1;
          pos = total + 1;
        }
        break;
      }
      case 1: { /* look never moves or poisons the reader */
        int n = in_u8(&in) % 36 - 1;
        long r = PICK(look)(&b, n);
        if (!dead && n >= 0 && n <= 32 && pos + n <= total)
          FUZZ_CHECK((unsigned long)r == expect_bits(buf, pos, n));
        else
          FUZZ_CHECK(r == -1);
        break;
      }
      case 2: {
        int n = in_u8(&in) % 80;
        PICK(adv)(&b, n);
        if (!dead && pos + n <= total) {
          pos += n;
        } else {
          dead = 1;
          pos = total + 1;
        }
        break;
      }
      case 3: {
        long r = PICK(read1)(&b);
        if (!dead && pos < total) {
          FUZZ_CHECK((unsigned long)r == expect_bits(buf, pos, 1));
          pos++;
        } else {
          FUZZ_CHECK(r == -1);
          dead = 1;
          pos = total + 1;
        }
        break;
      }
      case 4: {
        long r = PICK(look1)(&b);
        if (!dead && pos < total)
          FUZZ_CHECK((unsigned long)r == expect_bits(buf, pos, 1));
        else
          FUZZ_CHECK(r == -1);
        break;
      }
      default:
        /* adv1 has no bounds check of its own; advancing past the end is
           outside the API contract, so stay inside */
        if (!dead && pos < total) {
          PICK(adv1)(&b);
          pos++;
        }
        break;
    }
    FUZZ_CHECK(PICK(bits)(&b) == pos);
    FUZZ_CHECK(PICK(bytes)(&b) == (pos + 7) / 8);
  }
  free(buf);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  oggpack_buffer wb;
  fuzz_in wr, rd;
  size_t wlen;

  if (size < 5 || size > 4096) return 0;
  msb = data[0] & 1;
  wlen = (size_t)(data[2] | data[3] << 8) % (size - 4 + 1);
  wr.p = data + 4;
  wr.left = wlen;
  rd.p = data + 4 + wlen;
  rd.left = size - 4 - wlen;

  memset(model, 0, sizeof(model));
  mbits = 0;

  fuzz_alloc_arm_from(data[1]);
  PICK(writeinit)(&wb);
  if (PICK(writecheck)(&wb) != 0) {
    FUZZ_CHECK(fuzz_alloc_failed());
  } else {
    check_writer(&wb);
    if (write_phase(&wb, &wr, data, size) == 0)
      read_phase(PICK(get_buffer)(&wb), PICK(bytes)(&wb), rd);
  }
  PICK(writeclear)(&wb);
  fuzz_alloc_arm(-1);

  read_phase(data, (long)size, rd);
  return 0;
}
