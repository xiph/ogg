/* libogg decode side: page sync + multi-stream demux.
 *
 * The whole input is treated as a physical Ogg bitstream.  Its last four
 * bytes double as control bytes (so real .ogg files are usable as seeds):
 *
 *   c0  bit0: ogg_sync_pageseek() instead of ogg_sync_pageout()
 *       bit1: ogg_stream_packetpeek() before every packetout
 *       bit2: recompute the page checksum in place
 *       bit3: over-ask ogg_sync_buffer() (request more than is written)
 *       bit4: finish with an unrepresentably large ogg_sync_buffer() request
 *   c1  seed for the chunk sizes used to feed ogg_sync_buffer/wrote
 *   c2  reset period: every (c2&31)+1 pages inject ogg_sync_reset,
 *       ogg_stream_reset or ogg_stream_reset_serialno (c2>>5 selects, 0=off)
 *   c3  allocation fault injection (see fuzz_common.h)
 *
 * Build libogg with -DDISABLE_CRC (configure --disable-crc), otherwise
 * almost every mutated page is rejected by the checksum.
 */
#include <limits.h>
#include <string.h>
#include <ogg/ogg.h>
#include "fuzz_common.h"

#define MAX_STREAMS 8

typedef struct {
  ogg_stream_state *os;
  int serial;
  ogg_int64_t last_packetno;
  int have_packetno;
} stream_slot;

static stream_slot slots[MAX_STREAMS];
static int nslots;
static volatile uint8_t sink;

static void touch(const unsigned char *p, long n) {
  uint8_t acc = 0;
  long i;
  for (i = 0; i < n; i++) acc ^= p[i];
  sink ^= acc;
}

static stream_slot *find_stream(int serial, uint32_t *rng) {
  int i;
  for (i = 0; i < nslots; i++)
    if (slots[i].serial == serial) return &slots[i];
  if (nslots < MAX_STREAMS) {
    stream_slot *s = &slots[nslots];
    s->os = (ogg_stream_state *)malloc(sizeof(*s->os));
    if (!s->os) return NULL;
    if (ogg_stream_init(s->os, serial)) {
      /* only reachable with allocation failure; state was not set up */
      free(s->os);
      s->os = NULL;
      return NULL;
    }
    s->serial = serial;
    s->have_packetno = 0;
    nslots++;
    return s;
  }
  /* table full: recycle a slot for the new logical stream */
  {
    stream_slot *s = &slots[fuzz_rng(rng) % MAX_STREAMS];
    if (ogg_stream_reset_serialno(s->os, serial)) return NULL;
    s->serial = serial;
    s->have_packetno = 0;
    return s;
  }
}

static void check_page(const ogg_page *og) {
  long body = 0;
  int i, nseg, packets = 0;

  FUZZ_CHECK(og->header_len >= 27);
  nseg = og->header[26];
  FUZZ_CHECK(og->header_len == 27 + nseg);
  for (i = 0; i < nseg; i++) {
    body += og->header[27 + i];
    if (og->header[27 + i] < 255) packets++;
  }
  FUZZ_CHECK(og->body_len == body);
  FUZZ_CHECK(memcmp(og->header, "OggS", 4) == 0);
  touch(og->header, og->header_len);
  touch(og->body, og->body_len);

  FUZZ_CHECK(ogg_page_packets(og) == packets);
  FUZZ_CHECK(ogg_page_version(og) == og->header[4]);
  FUZZ_CHECK(ogg_page_continued(og) == (og->header[5] & 1));
  FUZZ_CHECK(!!ogg_page_bos(og) == !!(og->header[5] & 2));
  FUZZ_CHECK(!!ogg_page_eos(og) == !!(og->header[5] & 4));
  (void)ogg_page_granulepos(og);
  (void)ogg_page_pageno(og);
}

static void drain_packets(stream_slot *s, const ogg_page *og, int peek) {
  int out = 0;
  for (;;) {
    ogg_packet pk, op;
    int pr = -2, r;
    if (peek) {
      memset(&pk, 0, sizeof(pk));
      pr = ogg_stream_packetpeek(s->os, &pk);
      /* peeking at a hole consumes the hole marker, like packetout does */
      if (pr < 0) continue;
      /* with a NULL packet, peek only reports availability */
      FUZZ_CHECK(ogg_stream_packetpeek(s->os, NULL) == pr);
    }
    memset(&op, 0, sizeof(op));
    r = ogg_stream_packetout(s->os, &op);
    if (peek) {
      FUZZ_CHECK(pr == r);
      if (r == 1) {
        FUZZ_CHECK(pk.packet == op.packet && pk.bytes == op.bytes);
        FUZZ_CHECK(pk.packetno == op.packetno);
        FUZZ_CHECK(pk.granulepos == op.granulepos);
        FUZZ_CHECK(pk.b_o_s == op.b_o_s && pk.e_o_s == op.e_o_s);
      }
    }
    if (r == 0) break;
    if (r < 0) continue; /* hole in the data */
    FUZZ_CHECK(op.bytes >= 0);
    FUZZ_CHECK(op.packet != NULL);
    touch(op.packet, op.bytes);
    if (s->have_packetno) FUZZ_CHECK(op.packetno > s->last_packetno);
    s->last_packetno = op.packetno;
    s->have_packetno = 1;
    out++;
  }
  /* a page can only complete as many packets as it has terminating
     (<255) lacing values */
  FUZZ_CHECK(out <= ogg_page_packets(og));
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  ogg_sync_state *oy;
  ogg_page og;
  uint8_t c0, c1, c2, c3;
  uint32_t rng;
  size_t pos = 0;
  long pages = 0;
  int i, dead = 0;
  int64_t fed = 0, consumed = 0;

  if (size < 4 || size > (1u << 20)) return 0;
  c0 = data[size - 4];
  c1 = data[size - 3];
  c2 = data[size - 2];
  c3 = data[size - 1];
  rng = 0x1234567u ^ c1;
  nslots = 0;

  oy = (ogg_sync_state *)malloc(sizeof(*oy));
  if (!oy) return 0;
  ogg_sync_init(oy);
  fuzz_alloc_arm_from(c3);

  while (pos < size && !dead) {
    static const long sizes[] = {1,  2,   3,   4,    7,    26,    27,   28,
                                 64, 255, 282, 1000, 4096, 65307, 70000};
    long n = sizes[fuzz_rng(&rng) % (sizeof(sizes) / sizeof(sizes[0]))];
    long ask;
    char *buf;

    if ((size_t)n > size - pos) n = (long)(size - pos);
    ask = n;
    if (c0 & 8) ask += (long)(fuzz_rng(&rng) % 9000);
    buf = ogg_sync_buffer(oy, ask);
    if (!buf) {
      /* only an allocation failure may get us here.  libogg then drops
         everything buffered and leaves the state as if freshly
         initialised (ogg_sync_check() still reports it usable). */
      FUZZ_CHECK(fuzz_alloc_failed());
      FUZZ_CHECK(oy->data == NULL && oy->fill == 0 && oy->storage == 0);
      break;
    }
    memcpy(buf, data + pos, (size_t)n);
    FUZZ_CHECK(ogg_sync_wrote(oy, n) == 0);
    pos += (size_t)n;
    fed += n;

    for (;;) {
      stream_slot *s;
      int got = 0;

      if (c0 & 1) {
        long r = ogg_sync_pageseek(oy, &og);
        if (r == 0) break;
        if (r < 0) {
          consumed += -r;
          FUZZ_CHECK(consumed <= fed);
          continue;
        }
        FUZZ_CHECK(r == og.header_len + og.body_len);
        consumed += r;
        got = 1;
      } else {
        int r = ogg_sync_pageout(oy, &og);
        if (r == 0) break;
        if (r < 0) continue; /* skipped bytes, not yet synced */
        consumed += og.header_len + og.body_len;
        got = 1;
      }
      if (!got) continue;
      FUZZ_CHECK(consumed <= fed);
      FUZZ_CHECK(oy->returned <= oy->fill && oy->fill <= oy->storage);
      pages++;

      check_page(&og);
      if (c0 & 4) {
        unsigned char crc[4];
        ogg_page_checksum_set(&og);
        memcpy(crc, og.header + 22, 4);
        ogg_page_checksum_set(&og);
        FUZZ_CHECK(memcmp(crc, og.header + 22, 4) == 0);
      }

      s = find_stream(ogg_page_serialno(&og), &rng);
      if (!s) {
        FUZZ_CHECK(fuzz_alloc_failed());
        dead = 1;
        break;
      }
      if (ogg_stream_pagein(s->os, &og) == 0) {
        drain_packets(s, &og, c0 & 2);
      } else if (ogg_stream_check(s->os)) {
        /* stream state was torn down by an allocation failure */
        FUZZ_CHECK(fuzz_alloc_failed());
        dead = 1;
        break;
      }
      (void)ogg_stream_eos(s->os);

      if ((c2 >> 5) && pages % ((c2 & 31) + 1) == 0) {
        switch ((c2 >> 5) + (fuzz_rng(&rng) & 1)) {
          case 1:
          case 2:
            FUZZ_CHECK(ogg_sync_reset(oy) == 0);
            fed = consumed = 0;
            break;
          case 3:
          case 4:
            FUZZ_CHECK(ogg_stream_reset(s->os) == 0);
            s->have_packetno = 0;
            break;
          default: {
            int serial = (int)fuzz_rng(&rng);
            FUZZ_CHECK(ogg_stream_reset_serialno(s->os, serial) == 0);
            s->serial = serial;
            s->have_packetno = 0;
            break;
          }
        }
      }
    }
  }

  for (i = 0; i < nslots; i++) {
    if (slots[i].os) ogg_stream_destroy(slots[i].os);
    slots[i].os = NULL;
  }
  fuzz_alloc_arm(-1);

  /* a request that cannot be represented must be refused, and (as with an
     allocation failure) leaves an empty, reusable state behind */
  if (c0 & 16) {
    FUZZ_CHECK(ogg_sync_buffer(oy, INT_MAX - (long)(c1 & 63)) == NULL);
    FUZZ_CHECK(oy->data == NULL && oy->fill == 0 && oy->storage == 0);
    FUZZ_CHECK(ogg_sync_buffer(oy, 16) != NULL);
    FUZZ_CHECK(ogg_sync_wrote(oy, 17 + oy->storage) == -1);
  }
  ogg_sync_destroy(oy);

  {
    /* ogg_packet_clear() frees a packet the caller allocated */
    ogg_packet op;
    memset(&op, 0, sizeof(op));
    op.packet = (unsigned char *)malloc(16);
    op.bytes = 16;
    ogg_packet_clear(&op);
    FUZZ_CHECK(op.packet == NULL && op.bytes == 0);
  }
  return 0;
}
