/* libogg encode side + encode->decode round trip.
 *
 * The input is a small program: packets are submitted with
 * ogg_stream_packetin()/ogg_stream_iovecin(), pages are pulled with
 * ogg_stream_pageout()/pageout_fill()/flush()/flush_fill(), and every page
 * produced is appended to a physical bitstream.  That bitstream is then fed
 * back through ogg_sync_* and ogg_stream_pagein()/packetout(), and the
 * packets coming out must be exactly the packets that went in.
 *
 * Packet payloads are generated from a per-packet seed, so a few input bytes
 * can describe packets far larger than a page (65025+ bytes) without the
 * input itself having to be large.
 *
 * Input layout:
 *   byte 0     serial number (sign-extended, so negative serials occur)
 *   byte 1     chunk-size seed for the decode pass
 *   byte 2     allocation fault injection (see fuzz_common.h)
 *   then ops:  op byte, low 3 bits select the operation (see below)
 *
 * Works with or without -DDISABLE_CRC: the encoder writes valid checksums.
 */
#include <limits.h>
#include <string.h>
#include <ogg/ogg.h>
#include "fuzz_common.h"

#define MAX_PACKETS 2048
#define MAX_TOTAL (3u << 20) /* payload bytes per run */

typedef struct {
  long bytes;
  uint32_t seed;
  ogg_int64_t granulepos;
  int e_o_s;
} expect_t;

static expect_t expect[MAX_PACKETS];
static int nexpect;

static unsigned char *stream; /* physical bitstream produced by the encoder */
static size_t stream_len, stream_cap;
static unsigned char *scratch;
static size_t scratch_cap;

static void fill(unsigned char *p, long n, uint32_t seed) {
  long i;
  uint32_t s = seed * 2654435761u + 1;
  for (i = 0; i < n; i++) p[i] = (unsigned char)(fuzz_rng(&s) >> 11);
}

static int reserve(unsigned char **buf, size_t *cap, size_t need) {
  if (need > *cap) {
    size_t ncap = need + need / 2 + 4096;
    unsigned char *n = (unsigned char *)realloc(*buf, ncap);
    if (!n) return -1;
    *buf = n;
    *cap = ncap;
  }
  return 0;
}

/* Packet lengths cluster around the interesting boundaries: lacing value
   255, and 255*255 = 65025 (largest packet that fits one page). */
static long pick_len(fuzz_in *in) {
  uint8_t k = in_u8(in);
  uint16_t v = in_u16(in);
  switch (k & 7) {
    case 0: return 0;
    case 1: return v & 0xff;
    case 2: {
      long l = 255L * (v & 7) + (long)(v >> 14) - 1;
      return l < 0 ? 0 : l;
    }
    case 3: return v & 0xfff;
    case 4: return v;
    case 5: return 65025L - 2 + (v & 3);
    case 6: return 65025L * (1 + (v & 3)) - 1 + ((v >> 2) & 3);
    default: return (long)v * 4;
  }
}

static int serialno;
static long next_pageno;
static int pages_out;

static int emit_page(const ogg_page *og) {
  int i, nseg;
  long body = 0;

  nseg = og->header[26];
  FUZZ_CHECK(og->header_len == 27 + nseg);
  for (i = 0; i < nseg; i++) body += og->header[27 + i];
  FUZZ_CHECK(og->body_len == body);
  FUZZ_CHECK(nseg > 0);
  FUZZ_CHECK(ogg_page_version(og) == 0);
  FUZZ_CHECK(ogg_page_serialno(og) == serialno);
  FUZZ_CHECK(ogg_page_pageno(og) == next_pageno);
  FUZZ_CHECK(!!ogg_page_bos(og) == (pages_out == 0));
  next_pageno++;
  pages_out++;

  if (reserve(&stream, &stream_cap,
              stream_len + (size_t)og->header_len + (size_t)og->body_len))
    return -1;
  memcpy(stream + stream_len, og->header, (size_t)og->header_len);
  stream_len += (size_t)og->header_len;
  memcpy(stream + stream_len, og->body, (size_t)og->body_len);
  stream_len += (size_t)og->body_len;
  return 0;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  fuzz_in in;
  ogg_stream_state os;
  ogg_page og;
  ogg_int64_t granule = 0;
  uint32_t rng, pseed = 1;
  size_t total = 0;
  int done = 0, failed = 0, next_eos = 0;
  uint8_t chunk_seed, fault;

  if (size < 4 || size > 4096) return 0;
  in.p = data;
  in.left = size;
  /* unsigned multiply: 0x80 * 0x01010101 does not fit in a signed int */
  serialno = (int)((uint32_t)in_u8(&in) * 0x01010101u);
  chunk_seed = in_u8(&in);
  fault = in_u8(&in);
  rng = 0xabcdef01u ^ chunk_seed;

  nexpect = 0;
  stream_len = 0;
  next_pageno = 0;
  pages_out = 0;

  fuzz_alloc_arm_from(fault);
  if (ogg_stream_init(&os, serialno)) {
    FUZZ_CHECK(fuzz_alloc_failed());
    fuzz_alloc_arm(-1);
    return 0;
  }
  FUZZ_CHECK(ogg_stream_eos(&os) == 0);

  while (in.left && !done && !failed) {
    uint8_t op = in_u8(&in);
    switch (op & 7) {
      case 0:
      case 1:
      case 2:
      case 3: { /* submit a packet */
        long len = pick_len(&in);
        int e_o_s = next_eos;
        int r;
        if (nexpect == MAX_PACKETS || total + (size_t)len > MAX_TOTAL) {
          done = 1;
          break;
        }
        if (reserve(&scratch, &scratch_cap, (size_t)len + 1)) {
          done = 1;
          break;
        }
        fill(scratch, len, pseed);
        granule = (op & 0x80) ? -1 : granule + (op >> 3);

        if ((op & 7) < 2) {
          ogg_packet pk;
          memset(&pk, 0, sizeof(pk));
          pk.packet = scratch;
          pk.bytes = len;
          pk.e_o_s = e_o_s;
          pk.granulepos = granule;
          /* b_o_s and packetno are ignored by the encoder */
          pk.b_o_s = op >> 6 & 1;
          pk.packetno = (ogg_int64_t)fuzz_rng(&rng);
          r = ogg_stream_packetin(&os, &pk);
        } else {
          /* same packet, split over several iovecs (some of them empty) */
          ogg_iovec_t iov[6];
          int count = (op & 7) == 2 ? 1 + (int)(fuzz_rng(&rng) % 6)
                                    : (int)(fuzz_rng(&rng) % 3);
          long off = 0;
          int i;
          if (count == 0) len = 0;
          for (i = 0; i < count; i++) {
            long part = i == count - 1 ? len - off
                                       : (long)(fuzz_rng(&rng) %
                                                (uint32_t)(len - off + 1));
            if (fuzz_rng(&rng) % 5 == 0 && i != count - 1) part = 0;
            iov[i].iov_base = scratch + off;
            iov[i].iov_len = (size_t)part;
            off += part;
          }
          r = ogg_stream_iovecin(&os, iov, count, e_o_s, granule);
        }
        if (r != 0) {
          FUZZ_CHECK(fuzz_alloc_failed());
          failed = 1;
          break;
        }
        expect[nexpect].bytes = len;
        expect[nexpect].seed = pseed;
        expect[nexpect].granulepos = granule;
        expect[nexpect].e_o_s = e_o_s;
        nexpect++;
        pseed++;
        total += (size_t)len;
        FUZZ_CHECK(ogg_stream_eos(&os) == e_o_s);
        if (e_o_s) done = 1;
        break;
      }
      case 4: /* drain nominal-size pages */
        while (ogg_stream_pageout(&os, &og))
          if (emit_page(&og)) failed = 1;
        break;
      case 5: { /* drain with a caller-chosen fill level */
        int nfill = (op & 8) ? (int)in_u16(&in) : (int)(int16_t)in_u16(&in) * 4;
        while (ogg_stream_pageout_fill(&os, &og, nfill))
          if (emit_page(&og)) failed = 1;
        break;
      }
      case 6: /* force a page out */
        if (op & 8) {
          if (ogg_stream_flush(&os, &og) && emit_page(&og)) failed = 1;
        } else {
          int nfill = (int)in_u16(&in);
          if (ogg_stream_flush_fill(&os, &og, nfill) && emit_page(&og))
            failed = 1;
        }
        break;
      case 7:
        if (op & 8) {
          next_eos = 1;
        } else {
          /* length overflow must be rejected without touching the stream */
          ogg_iovec_t iov[2];
          unsigned char dummy = 0;
          iov[0].iov_base = &dummy;
          iov[0].iov_len = (op & 16) ? (size_t)LONG_MAX : (size_t)LONG_MAX + 1u;
          iov[1].iov_base = &dummy;
          iov[1].iov_len = 1 + (size_t)(op >> 5);
          FUZZ_CHECK(ogg_stream_iovecin(&os, iov, 2, 0, 0) == -1);
          FUZZ_CHECK(ogg_stream_check(&os) == 0);
          /* a NULL vector is a documented no-op */
          FUZZ_CHECK(ogg_stream_iovecin(&os, NULL, 3, 0, 0) == 0);
          FUZZ_CHECK(ogg_stream_init(NULL, 0) == -1);
          if ((op & 0xe0) == 0xe0) {
            /* a single representable but absurd length passes the vector
               checks and must be stopped by the body-storage overflow guard
               before anything is copied; that guard tears the stream down,
               so this ends the run */
            iov[0].iov_len = (size_t)LONG_MAX - (size_t)(in_u8(&in) & 63);
            FUZZ_CHECK(ogg_stream_iovecin(&os, iov, 1, 0, 0) == -1);
            FUZZ_CHECK(ogg_stream_check(&os) != 0);
            failed = 1;
          }
        }
        break;
    }
  }

  /* flush whatever is still buffered */
  while (!failed && ogg_stream_flush(&os, &og))
    if (emit_page(&og)) failed = 1;

  if (fuzz_alloc_failed() || failed) {
    ogg_stream_clear(&os);
    fuzz_alloc_arm(-1);
    return 0;
  }
  ogg_stream_clear(&os);
  FUZZ_CHECK(ogg_stream_check(&os) != 0);
  FUZZ_CHECK(ogg_stream_eos(&os) == 1);

  /* ---- decode pass ---- */
  {
    ogg_sync_state oy;
    ogg_stream_state ds;
    size_t pos = 0;
    int got = 0, pages_in = 0;

    ogg_sync_init(&oy);
    if (ogg_stream_init(&ds, serialno)) {
      FUZZ_CHECK(fuzz_alloc_failed());
      ogg_sync_clear(&oy);
      fuzz_alloc_arm(-1);
      return 0;
    }

    while (pos < stream_len && !failed) {
      static const long sizes[] = {1, 5, 27, 28, 255, 4096, 65307, 200000};
      long n = sizes[fuzz_rng(&rng) % (sizeof(sizes) / sizeof(sizes[0]))];
      char *buf;
      int r;
      if ((size_t)n > stream_len - pos) n = (long)(stream_len - pos);
      buf = ogg_sync_buffer(&oy, n);
      if (!buf) {
        FUZZ_CHECK(fuzz_alloc_failed());
        failed = 1;
        break;
      }
      memcpy(buf, stream + pos, (size_t)n);
      ogg_sync_wrote(&oy, n);
      pos += (size_t)n;

      while ((r = ogg_sync_pageout(&oy, &og)) != 0) {
        ogg_packet op;
        /* our own output must never lose sync */
        FUZZ_CHECK(r == 1);
        pages_in++;
        if (ogg_stream_pagein(&ds, &og)) {
          FUZZ_CHECK(fuzz_alloc_failed());
          failed = 1;
          break;
        }
        while ((r = ogg_stream_packetout(&ds, &op)) != 0) {
          const expect_t *e;
          FUZZ_CHECK(r == 1); /* no holes either */
          FUZZ_CHECK(got < nexpect);
          e = &expect[got];
          FUZZ_CHECK(op.bytes == e->bytes);
          FUZZ_CHECK(op.packetno == got);
          FUZZ_CHECK(!!op.b_o_s == (got == 0));
          FUZZ_CHECK(!!op.e_o_s == e->e_o_s);
          /* only the last packet completed on a page carries its granule
             position; the others report -1.  The initial header page is
             always stamped with granule position 0. */
          FUZZ_CHECK(op.granulepos == -1 || op.granulepos == e->granulepos ||
                     (got == 0 && op.granulepos == 0));
          if (reserve(&scratch, &scratch_cap, (size_t)e->bytes + 1)) {
            failed = 1;
            break;
          }
          fill(scratch, e->bytes, e->seed);
          FUZZ_CHECK(memcmp(scratch, op.packet, (size_t)e->bytes) == 0);
          got++;
        }
      }
    }
    if (!failed && !fuzz_alloc_failed()) {
      FUZZ_CHECK(pages_in == pages_out);
      FUZZ_CHECK(got == nexpect);
    }
    ogg_stream_clear(&ds);
    ogg_sync_clear(&oy);
  }

  fuzz_alloc_arm(-1);
  return 0;
}
