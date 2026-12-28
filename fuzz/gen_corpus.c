/* Seed corpus generator for the libogg fuzz targets.
 *
 *   gen_corpus <outdir>
 *
 * Writes <outdir>/fuzz_sync_demux, /fuzz_stream_roundtrip and /fuzz_bitpack.
 * The demux seeds are real Ogg bitstreams produced with libogg itself
 * (payloads are synthetic; no codec is involved), each followed by the four
 * control bytes the target reads from the end of its input.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <ogg/ogg.h>

static char path[4096];
static const char *outdir;

static void put(const char *sub, const char *name, const unsigned char *p,
                size_t n) {
  FILE *f;
  snprintf(path, sizeof(path), "%s/%s", outdir, sub);
  mkdir(path, 0777);
  snprintf(path, sizeof(path), "%s/%s/%s", outdir, sub, name);
  f = fopen(path, "wb");
  if (!f) {
    perror(path);
    exit(1);
  }
  fwrite(p, 1, n, f);
  fclose(f);
}

/* growable byte buffer */
typedef struct {
  unsigned char *p;
  size_t n, cap;
} buf_t;

static void add(buf_t *b, const void *p, size_t n) {
  if (b->n + n > b->cap) {
    b->cap = (b->n + n) * 2 + 4096;
    b->p = (unsigned char *)realloc(b->p, b->cap);
    if (!b->p) exit(1);
  }
  memcpy(b->p + b->n, p, n);
  b->n += n;
}

static void add_page(buf_t *b, const ogg_page *og) {
  add(b, og->header, (size_t)og->header_len);
  add(b, og->body, (size_t)og->body_len);
}

static unsigned char payload[400000];

/* Encode npackets packets of the given sizes into one logical stream. */
static void encode(buf_t *out, int serial, const long *sizes, int npackets,
                   int flush_each) {
  ogg_stream_state os;
  ogg_page og;
  int i;
  ogg_stream_init(&os, serial);
  for (i = 0; i < npackets; i++) {
    ogg_packet op;
    memset(&op, 0, sizeof(op));
    op.packet = payload + i;
    op.bytes = sizes[i];
    op.e_o_s = i == npackets - 1;
    op.granulepos = (ogg_int64_t)(i + 1) * 960;
    ogg_stream_packetin(&os, &op);
    if (flush_each) {
      while (ogg_stream_flush(&os, &og)) add_page(out, &og);
    } else {
      while (ogg_stream_pageout(&os, &og)) add_page(out, &og);
    }
  }
  while (ogg_stream_flush(&os, &og)) add_page(out, &og);
  ogg_stream_clear(&os);
}

static void demux_seed(const char *name, const buf_t *b, unsigned c0,
                       unsigned c1, unsigned c2) {
  buf_t t = {0, 0, 0};
  unsigned char ctl[4];
  ctl[0] = (unsigned char)c0;
  ctl[1] = (unsigned char)c1;
  ctl[2] = (unsigned char)c2;
  ctl[3] = 0;
  add(&t, b->p, b->n);
  add(&t, ctl, 4);
  put("fuzz_sync_demux", name, t.p, t.n);
  free(t.p);
}

/* Split a physical stream into its pages. */
static int split_pages(const buf_t *b, size_t *off, size_t *len, int max) {
  size_t pos = 0;
  int n = 0;
  while (pos + 27 <= b->n && n < max) {
    size_t hl = 27 + b->p[pos + 26], bl = 0, i;
    for (i = 0; i < b->p[pos + 26]; i++) bl += b->p[pos + 27 + i];
    off[n] = pos;
    len[n] = hl + bl;
    pos += hl + bl;
    n++;
  }
  return n;
}

int main(int argc, char **argv) {
  size_t i;
  if (argc != 2) {
    fprintf(stderr, "usage: %s outdir\n", argv[0]);
    return 2;
  }
  outdir = argv[1];
  mkdir(outdir, 0777);
  for (i = 0; i < sizeof(payload); i++)
    payload[i] = (unsigned char)((i * 2654435761u) >> 13);

  /* ---- fuzz_sync_demux ---- */
  {
    static const long small[] = {30, 45, 1, 0, 200, 254, 255, 256, 17, 510, 3};
    static const long big[] = {19, 70000, 5, 65025, 65024, 100};
    long tiny[300];
    buf_t a = {0, 0, 0}, b = {0, 0, 0}, c = {0, 0, 0}, m = {0, 0, 0};
    buf_t x = {0, 0, 0};
    size_t off[64], len[64];
    int n, k;

    encode(&a, 0x1234, small, 11, 0);
    demux_seed("small_pageout", &a, 0, 1, 0);
    demux_seed("small_pageseek_peek", &a, 1 | 2 | 4, 7, 0);
    demux_seed("small_oversized_request", &a, 16, 7, 0);

    encode(&b, -7, big, 6, 0);
    demux_seed("spanning_packets", &b, 0, 3, 0);
    demux_seed("spanning_packets_seek", &b, 1 | 8, 9, 0);

    for (k = 0; k < 300; k++) tiny[k] = k % 7;
    encode(&c, 99, tiny, 300, 0);
    demux_seed("many_tiny_packets_255_segments", &c, 2, 5, 0);

    /* one page per packet */
    x.n = 0;
    encode(&x, 5, small, 11, 1);
    demux_seed("page_per_packet", &x, 0, 2, 0);
    demux_seed("page_per_packet_resets", &x, 1, 2, 0x22);
    demux_seed("page_per_packet_stream_resets", &x, 2, 2, 0x61);
    demux_seed("page_per_packet_serial_resets", &x, 0, 2, 0xa0);

    /* three logical streams, pages interleaved (grouped multiplex) */
    {
      buf_t s[3] = {{0, 0, 0}, {0, 0, 0}, {0, 0, 0}};
      size_t o[3][64], l[3][64];
      int cnt[3], j;
      for (k = 0; k < 3; k++) {
        encode(&s[k], 1000 + k, small, 11, 1);
        cnt[k] = split_pages(&s[k], o[k], l[k], 64);
      }
      for (j = 0; j < 64; j++)
        for (k = 0; k < 3; k++)
          if (j < cnt[k]) add(&m, s[k].p + o[k][j], l[k][j]);
      demux_seed("multiplex_3_streams", &m, 0, 4, 0);
      demux_seed("multiplex_3_streams_seek", &m, 3, 11, 0);
      for (k = 0; k < 3; k++) free(s[k].p);
    }

    /* more logical streams than the target has slots */
    x.n = 0;
    for (k = 0; k < 11; k++) encode(&x, 50 + k, small, 3, 0);
    demux_seed("chained_11_streams", &x, 0, 6, 0);

    /* holes: drop a page from the middle, and from a spanning packet */
    x.n = 0;
    encode(&x, 5, small, 11, 1);
    n = split_pages(&x, off, len, 64);
    {
      buf_t h = {0, 0, 0};
      for (k = 0; k < n; k++)
        if (k != 3 && k != 4) add(&h, x.p + off[k], len[k]);
      demux_seed("hole_dropped_pages", &h, 2, 1, 0);
      free(h.p);
    }
    n = split_pages(&b, off, len, 64);
    {
      buf_t h = {0, 0, 0};
      for (k = 0; k < n; k++)
        if (k != 2) add(&h, b.p + off[k], len[k]);
      demux_seed("hole_inside_spanning_packet", &h, 0, 1, 0);
      h.n = 0;
      /* duplicate and reorder pages */
      for (k = 0; k < n; k++) {
        add(&h, b.p + off[k], len[k]);
        if (k == 1) add(&h, b.p + off[0], len[0]);
      }
      demux_seed("duplicated_page", &h, 1, 1, 0);
      free(h.p);
    }

    /* garbage between pages and a truncated tail: resync paths */
    {
      buf_t g = {0, 0, 0};
      n = split_pages(&a, off, len, 64);
      add(&g, "junkOggjunkOggS\0\0", 17);
      for (k = 0; k < n; k++) {
        add(&g, a.p + off[k], len[k]);
        add(&g, "OggOgOggS\x01", 10);
      }
      add(&g, a.p, a.n / 2);
      demux_seed("garbage_resync", &g, 0, 1, 0);
      demux_seed("garbage_resync_seek", &g, 1, 8, 0);
      free(g.p);
    }

    /* header-only fragments */
    {
      buf_t g = {0, 0, 0};
      add(&g, a.p, 27);
      demux_seed("truncated_header", &g, 0, 0, 0);
      g.n = 0;
      add(&g, "OggS", 4);
      demux_seed("capture_only", &g, 1, 0, 0);
      free(g.p);
    }
    /* allocation failure on a healthy stream */
    {
      buf_t t = {0, 0, 0};
      unsigned char ctl[4] = {0, 1, 0, 0xF2};
      add(&t, b.p, b.n);
      add(&t, ctl, 4);
      put("fuzz_sync_demux", "alloc_fail", t.p, t.n);
      free(t.p);
    }
    free(a.p);
    free(b.p);
    free(c.p);
    free(m.p);
    free(x.p);
  }

  /* ---- fuzz_stream_roundtrip ---- */
  {
    /* serial, chunk seed, fault, then ops (see the target's header) */
    static const unsigned char s1[] = {1, 0, 0, 0x08, 1, 10, 0, 0x08, 1, 200, 0,
                                       4, 0x08, 3, 0, 9, 4};
    static const unsigned char s2[] = {0xff, 3, 0, 0x0a, 6, 1, 0, 4,
                                       0x12, 5, 0, 0, 0x0b, 4, 0xff, 0xff, 4};
    static const unsigned char s3[] = {7, 9, 0, 0x00, 6, 3, 0, 0x0e,
                                       0x01, 2, 0xff, 0x40, 0x0d, 0x10, 0x00,
                                       0x06, 0x00, 0x01, 0x0f, 0x03, 2, 2, 0};
    static const unsigned char s4[] = {2, 1, 0, 0x07, 0x17, 0x27, 0x08, 1, 5, 0,
                                       0x0f, 0x09, 1, 7, 0};
    static const unsigned char s5[] = {3, 5, 0xF1, 0x08, 4, 0xff, 0xff,
                                       0x0a, 7, 0xff, 0xff, 4};
    unsigned char s6[3 + 4 * 300];
    int k;
    put("fuzz_stream_roundtrip", "small_packets", s1, sizeof(s1));
    put("fuzz_stream_roundtrip", "spanning_iovec", s2, sizeof(s2));
    put("fuzz_stream_roundtrip", "fill_and_flush", s3, sizeof(s3));
    put("fuzz_stream_roundtrip", "overflow_probe_eos", s4, sizeof(s4));
    put("fuzz_stream_roundtrip", "alloc_fail", s5, sizeof(s5));
    {
      static const unsigned char s7[] = {4, 1, 0, 0x08, 1, 9, 0, 4, 0xe7, 5};
      put("fuzz_stream_roundtrip", "absurd_length", s7, sizeof(s7));
    }
    s6[0] = 9;
    s6[1] = 2;
    s6[2] = 0;
    for (k = 0; k < 300; k++) {
      s6[3 + 4 * k] = (unsigned char)(0x08 | (k % 3 == 2 ? 2 : 0));
      s6[4 + 4 * k] = 1;
      s6[5 + 4 * k] = (unsigned char)(k % 5);
      s6[6 + 4 * k] = 0;
    }
    put("fuzz_stream_roundtrip", "300_tiny_packets", s6, sizeof(s6));
  }

  /* ---- fuzz_bitpack ---- */
  {
    static const unsigned char b1[] = {
        0, 0, 21, 0,
        /* write program */
        0, 0xef, 0xbe, 0xad, 0xde, 33, 1, 1, 0, 0, 0, 2, 3, 4, 0, 0, 40, 0,
        6, 5, 0, 0, 0,
        /* read program */
        0, 33, 7, 8, 1, 5, 3, 4, 5, 2, 9, 0, 33, 0, 33, 0, 33};
    static const unsigned char b2[] = {1,    0,    15,   0,    1,   0x78, 0x56,
                                       0x34, 0x12, 18,   5,    2,   0,    13,
                                       0,    3,    4,    0,    0,   200,  0,
                                       6,    10,   3,    2,    70,  1,    33,
                                       3,    3,    4,    0,    1};
    static const unsigned char b3[] = {0, 0, 6, 0, 0, 1, 2, 3, 4, 35,
                                       0, 5, 1, 5, 7, 20, 2, 79, 3};
    static const unsigned char b4[] = {1, 0xF0, 6, 0, 0, 1, 2, 3, 4, 9, 0, 9};
    static const unsigned char b5[] = {0, 0, 9, 0, 0, 1, 1, 1, 1, 33, 7, 3,
                                       6, 0, 0, 0, 0, 0, 33, 3, 3};
    put("fuzz_bitpack", "lsb_mixed", b1, sizeof(b1));
    put("fuzz_bitpack", "msb_mixed", b2, sizeof(b2));
    put("fuzz_bitpack", "invalid_width", b3, sizeof(b3));
    put("fuzz_bitpack", "alloc_fail", b4, sizeof(b4));
    put("fuzz_bitpack", "reset_trunc", b5, sizeof(b5));
  }
  return 0;
}
