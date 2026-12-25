/* Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com> */
/*
 * tr_tile_test.c - 15 deterministic unit & Xvfb tests for TRTF v1 / tr_tile.
 */
#define _GNU_SOURCE
#include "tr_tile.h"
#include "tr_media.h"

#include <X11/Xlib.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, msg) do { \
    if (cond) { \
        g_pass++; \
    } else { \
        fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, msg); \
        g_fail++; \
    } \
} while (0)

typedef struct cap_pkt_s {
    uint8_t *data;
    size_t len;
    int is_keyframe;
    uint32_t frame_seq;
    uint16_t pkt_idx;
    uint16_t pkt_cnt;
} cap_pkt_t;

typedef struct cap_sink_s {
    cap_pkt_t *pkts;
    size_t count;
    size_t cap;
    int fail_on_idx; /* -1 = never fail */
    int fail_rc;
    int fail_once;
    uint32_t max_pkt_len;
} cap_sink_t;

static void sink_init(cap_sink_t *s) {
    memset(s, 0, sizeof(*s));
    s->fail_on_idx = -1;
    s->fail_rc = -3;
}

static void sink_clear(cap_sink_t *s) {
    for (size_t i = 0; i < s->count; i++) free(s->pkts[i].data);
    free(s->pkts);
    memset(s, 0, sizeof(*s));
    s->fail_on_idx = -1;
    s->fail_rc = -3;
}

static int sink_emit(void *user, const uint8_t *pkt, size_t pkt_len,
                     int is_keyframe, uint32_t frame_seq,
                     uint16_t pkt_idx, uint16_t pkt_cnt) {
    cap_sink_t *s = (cap_sink_t *)user;
    if (s->fail_on_idx >= 0 && (int)pkt_idx == s->fail_on_idx) {
        if (s->fail_once) s->fail_on_idx = -1;
        return s->fail_rc;
    }
    if (s->count == s->cap) {
        size_t ncap = s->cap ? s->cap * 2u : 64u;
        cap_pkt_t *np = (cap_pkt_t *)realloc(s->pkts, ncap * sizeof(*np));
        if (!np) return -1;
        s->pkts = np;
        s->cap = ncap;
    }
    uint8_t *copy = (uint8_t *)malloc(pkt_len);
    if (!copy) return -1;
    memcpy(copy, pkt, pkt_len);
    s->pkts[s->count].data = copy;
    s->pkts[s->count].len = pkt_len;
    s->pkts[s->count].is_keyframe = is_keyframe;
    s->pkts[s->count].frame_seq = frame_seq;
    s->pkts[s->count].pkt_idx = pkt_idx;
    s->pkts[s->count].pkt_cnt = pkt_cnt;
    s->count++;
    if ((uint32_t)pkt_len > s->max_pkt_len) s->max_pkt_len = (uint32_t)pkt_len;
    return 0;
}

static int compare_bgra_vs_rgba_exact(const uint8_t *bgra, const uint8_t *rgba, int w, int h) {
    size_t n = (size_t)w * (size_t)h;
    for (size_t i = 0; i < n; i++) {
        uint8_t b = bgra[i * 4 + 0];
        uint8_t g = bgra[i * 4 + 1];
        uint8_t r = bgra[i * 4 + 2];
        if (rgba[i * 4 + 0] != r || rgba[i * 4 + 1] != g ||
            rgba[i * 4 + 2] != b || rgba[i * 4 + 3] != 0xFFu) {
            return 0;
        }
    }
    return 1;
}

static void fill_bgra_solid(uint8_t *buf, int w, int h, uint8_t r, uint8_t g, uint8_t b, uint8_t xpad) {
    size_t n = (size_t)w * (size_t)h;
    for (size_t i = 0; i < n; i++) {
        buf[i * 4 + 0] = b;
        buf[i * 4 + 1] = g;
        buf[i * 4 + 2] = r;
        buf[i * 4 + 3] = xpad;
    }
}

static void draw_ui_scene(uint8_t *bgra, int w, int h) {
    fill_bgra_solid(bgra, w, h, 30, 34, 42, 0x00);
    /* Gradient band + crisp text-like grid lines with mixed filler byte */
    for (int y = 64; y < 320 && y < h; y++) {
        for (int x = 64; x < 768 && x < w; x++) {
            uint8_t *p = bgra + ((size_t)y * (size_t)w + (size_t)x) * 4u;
            int stroke = ((x % 7 == 0) || (y % 11 == 0));
            p[0] = stroke ? 240u : (uint8_t)((x * 3) & 0xFF);
            p[1] = stroke ? 220u : (uint8_t)((y * 5) & 0xFF);
            p[2] = stroke ? 64u : (uint8_t)(((x + y) * 2) & 0xFF);
            p[3] = ((x ^ y) & 1) ? 0x00u : 0x77u;
        }
    }
}

/* T01: 24B header and 12B descriptor little-endian layout */
static void test_t01_wire_layout(void) {
    uint8_t bgra[128 * 64 * 4];
    fill_bgra_solid(bgra, 128, 64, 0x12, 0x34, 0x56, 0x00);
    tr_tile_encoder_t enc;
    tr_tile_encoder_init(&enc, 2);
    cap_sink_t sink;
    sink_init(&sink);
    tr_tile_encode_opts_t opts = {0};
    opts.force_keyframe = 1;
    int rc = tr_tile_encoder_encode(&enc, bgra, 128, 64, 128 * 4, &opts, sink_emit, &sink, NULL, NULL);
    CHECK(rc == 1 && sink.count == 1, "T01 emits 1 packet");
    const uint8_t *p = sink.pkts[0].data;
    CHECK(memcmp(p, "TRTF", 4) == 0 && p[4] == 1u, "T01 magic+version");
    CHECK(p[5] == (TR_TF_KEYFRAME | TR_TF_LAST_PKT), "T01 flags KF+LAST");
    CHECK(tr_get_le16(p + 6) == 128u && tr_get_le16(p + 8) == 64u, "T01 dims");
    CHECK(tr_get_le16(p + 10) == 2u, "T01 tile_count=2");
    CHECK(tr_get_le32(p + 12) == 1u, "T01 frame_seq=1");
    CHECK(tr_get_le16(p + 16) == 0u && tr_get_le16(p + 18) == 1u, "T01 pkt_idx/cnt");
    CHECK(tr_get_le32(p + 20) == 0u, "T01 solid zlib_len=0");
    CHECK(tr_get_le16(p + 24) == 0u && tr_get_le16(p + 28) == 64u && p[32] == TR_TILE_SOLID, "T01 desc0");
    CHECK(p[33] == 0x12u && p[34] == 0x34u && p[35] == 0x56u, "T01 desc0 RGB");
    CHECK(tr_get_le16(p + 36) == 64u && tr_get_le16(p + 40) == 64u, "T01 desc1 x=64");
    uint8_t tack[8] = {'T','A','C','K', 0x78, 0x56, 0x34, 0x12};
    uint32_t tseq = 0;
    CHECK(tr_tile_parse_tack(tack, 8, &tseq) == 0 && tseq == 0x12345678u, "T01 TACK LE parse");
    sink_clear(&sink);
    tr_tile_encoder_reset(&enc, 1);
}

/* T02: 1080p keyframe bit-exact RGB roundtrip with X=0x00/0x77 -> A=0xFF */
static void test_t02_keyframe_1080p_exact(void) {
    const int w = 1920, h = 1080;
    uint8_t *bgra = (uint8_t *)malloc((size_t)w * h * 4u);
    uint8_t *rgba = (uint8_t *)calloc((size_t)w * h, 4u);
    CHECK(bgra && rgba, "T02 alloc");
    draw_ui_scene(bgra, w, h);

    tr_tile_encoder_t enc;
    tr_tile_encoder_init(&enc, 2);
    cap_sink_t sink;
    sink_init(&sink);
    tr_tile_encode_opts_t opts = {0};
    opts.force_keyframe = 1;
    tr_tile_encode_result_t res;
    int rc = tr_tile_encoder_encode(&enc, bgra, w, h, w * 4, &opts, sink_emit, &sink, NULL, &res);
    CHECK(rc > 0 && res.tiles_changed == 510u && res.tiles_solid > 400u, "T02 510 tiles w/ solid savings");
    for (size_t i = 0; i < sink.count; i++) {
        CHECK(tr_tile_decode_packet(sink.pkts[i].data, sink.pkts[i].len, rgba, w, h, NULL) == 0, "T02 decode pkt");
    }
    CHECK(compare_bgra_vs_rgba_exact(bgra, rgba, w, h), "T02 1080p bit-exact RGB + A=0xFF");

    sink_clear(&sink);
    tr_tile_encoder_reset(&enc, 1);
    free(bgra);
    free(rgba);
}

/* T03: Full solid 1080p frame -> 510 TR_TILE_SOLID, zlib_len == 0 */
static void test_t03_solid_zero_zlib(void) {
    const int w = 1920, h = 1080;
    uint8_t *bgra = (uint8_t *)malloc((size_t)w * h * 4u);
    fill_bgra_solid(bgra, w, h, 10, 20, 30, 0x00);
    tr_tile_encoder_t enc;
    tr_tile_encoder_init(&enc, 2);
    cap_sink_t sink;
    sink_init(&sink);
    tr_tile_encode_opts_t opts = {0};
    opts.force_keyframe = 1;
    tr_tile_encode_result_t res;
    int rc = tr_tile_encoder_encode(&enc, bgra, w, h, w * 4, &opts, sink_emit, &sink, NULL, &res);
    CHECK(rc > 0 && res.tiles_solid == 510u, "T03 all 510 solid");
    int all_zero_z = 1;
    for (size_t i = 0; i < sink.count; i++) {
        tr_tile_hdr_t hdr;
        if (tr_tile_parse_header(sink.pkts[i].data, sink.pkts[i].len, &hdr) != 0 || hdr.zlib_len != 0u) {
            all_zero_z = 0;
        }
    }
    CHECK(all_zero_z, "T03 every pkt has zlib_len==0");
    sink_clear(&sink);
    tr_tile_encoder_reset(&enc, 1);
    free(bgra);
}

/* T04 & T05: 5-tile typing delta (<8 KiB, 1 pkt), static -> 0 pkts, alpha-only noise -> 0 pkts */
static void test_t04_t05_delta_and_false_damage(void) {
    const int w = 1920, h = 1080;
    uint8_t *bgra = (uint8_t *)malloc((size_t)w * h * 4u);
    uint8_t *rgba = (uint8_t *)calloc((size_t)w * h, 4u);
    draw_ui_scene(bgra, w, h);

    tr_tile_encoder_t enc;
    tr_tile_encoder_init(&enc, 2);
    cap_sink_t sink;
    sink_init(&sink);
    tr_tile_encode_opts_t opts = {0};
    opts.force_keyframe = 1;
    CHECK(tr_tile_encoder_encode(&enc, bgra, w, h, w * 4, &opts, sink_emit, &sink, NULL, NULL) > 0, "T04 init kf");
    for (size_t i = 0; i < sink.count; i++) {
        CHECK(tr_tile_decode_packet(sink.pkts[i].data, sink.pkts[i].len, rgba, w, h, NULL) == 0, "T04 kf dec");
    }
    sink_clear(&sink);

    /* Modify 5 adjacent 64x64 tiles with high-contrast glyph pattern */
    for (int t = 0; t < 5; t++) {
        int bx = t * 64;
        for (int y = 0; y < 64; y++) {
            for (int x = 0; x < 64; x++) {
                uint8_t *p = bgra + ((size_t)(512 + y) * w + (size_t)(bx + x)) * 4u;
                int glyph = ((x ^ y) % 5 == 0);
                p[0] = glyph ? 255u : 24u;
                p[1] = glyph ? 255u : 28u;
                p[2] = glyph ? 255u : 36u;
                p[3] = 0x00u;
            }
        }
    }
    opts.force_keyframe = 0;
    tr_tile_encode_result_t res;
    int rc = tr_tile_encoder_encode(&enc, bgra, w, h, w * 4, &opts, sink_emit, &sink, NULL, &res);
    CHECK(rc == 1 && res.tiles_changed == 5u && sink.pkts[0].len < 8192u, "T04 5 tiles -> 1 pkt < 8KiB");
    CHECK(tr_tile_decode_packet(sink.pkts[0].data, sink.pkts[0].len, rgba, w, h, NULL) == 0, "T04 dec delta");
    CHECK(compare_bgra_vs_rgba_exact(bgra, rgba, w, h), "T04 delta canvas exact");
    sink_clear(&sink);

    /* Unchanged frame -> 0 packets */
    CHECK(tr_tile_encoder_encode(&enc, bgra, w, h, w * 4, &opts, sink_emit, &sink, NULL, NULL) == 0, "T04 unchanged -> 0");

    /* T05: flip 4th filler byte across screen + set dirty_mask -> 0 packets */
    uint64_t mask[TR_TILE_MASK_WORDS];
    tr_tile_mask_zero(mask);
    tr_tile_mask_mark_rect(mask, w, h, 0, 0, w, h);
    for (size_t i = 0; i < (size_t)w * h; i++) bgra[i * 4 + 3] ^= 0xFFu;
    opts.dirty_mask = mask;
    CHECK(tr_tile_encoder_encode(&enc, bgra, w, h, w * 4, &opts, sink_emit, &sink, NULL, NULL) == 0, "T05 alpha-only -> 0");

    tr_tile_encoder_reset(&enc, 1);
    free(bgra);
    free(rgba);
}

/* T06 & T07: Odd window dimensions (777x531, 63x19) and dimension change forces KF */
static void test_t06_t07_odd_dims_and_resize(void) {
    const int dims[3][2] = {{777, 531}, {63, 19}, {1280, 720}};
    tr_tile_encoder_t enc;
    tr_tile_encoder_init(&enc, 2);
    for (int d = 0; d < 3; d++) {
        int w = dims[d][0], h = dims[d][1];
        uint8_t *bgra = (uint8_t *)malloc((size_t)w * h * 4u);
        uint8_t *rgba = (uint8_t *)calloc((size_t)w * h, 4u);
        for (int y = 0; y < h; y++) {
            for (int x = 0; x < w; x++) {
                uint8_t *p = bgra + ((size_t)y * w + x) * 4u;
                p[0] = (uint8_t)((x * 7 + y) & 0xFF);
                p[1] = (uint8_t)((y * 11 + d * 37) & 0xFF);
                p[2] = (uint8_t)(((x ^ y) * 5) & 0xFF);
                p[3] = 0x11u;
            }
        }
        cap_sink_t sink;
        sink_init(&sink);
        tr_tile_encode_opts_t opts = {0};
        tr_tile_encode_result_t res;
        int rc = tr_tile_encoder_encode(&enc, bgra, w, h, w * 4, &opts, sink_emit, &sink, NULL, &res);
        CHECK(rc > 0 && res.is_keyframe == 1, "T06/T07 resize forces KF");
        for (size_t i = 0; i < sink.count; i++) {
            CHECK(tr_tile_decode_packet(sink.pkts[i].data, sink.pkts[i].len, rgba, w, h, NULL) == 0, "T06 decode odd");
        }
        CHECK(compare_bgra_vs_rgba_exact(bgra, rgba, w, h), "T06 odd dims exact");
        sink_clear(&sink);
        free(bgra);
        free(rgba);
    }
    tr_tile_encoder_reset(&enc, 1);
}

/* T08: /dev/urandom full white noise + mixed high-compression-then-random adversarial frame <= 65536 */
static void test_t08_urandom_and_mixed_cap(void) {
    const int w = 1280, h = 720;
    size_t sz = (size_t)w * h * 4u;
    uint8_t *bgra = (uint8_t *)malloc(sz);
    uint8_t *rgba = (uint8_t *)calloc((size_t)w * h, 4u);
    int fd = open("/dev/urandom", O_RDONLY);
    CHECK(fd >= 0, "T08 open urandom");
    if (fd >= 0) {
        size_t off = 0;
        while (off < sz) {
            ssize_t n = read(fd, bgra + off, sz - off);
            if (n <= 0) break;
            off += (size_t)n;
        }
        close(fd);
    }

    tr_tile_encoder_t enc;
    tr_tile_encoder_init(&enc, 2);
    cap_sink_t sink;
    sink_init(&sink);
    tr_tile_encode_opts_t opts = {0};
    opts.force_keyframe = 1;
    opts.pkt_cap = 65536u;
    int rc = tr_tile_encoder_encode(&enc, bgra, w, h, w * 4, &opts, sink_emit, &sink, NULL, NULL);
    CHECK(rc > 0 && sink.max_pkt_len <= 65536u, "T08 urandom all pkts <= 65536");
    for (size_t i = 0; i < sink.count; i++) {
        CHECK(tr_tile_decode_packet(sink.pkts[i].data, sink.pkts[i].len, rgba, w, h, NULL) == 0, "T08 dec urandom");
    }
    CHECK(compare_bgra_vs_rgba_exact(bgra, rgba, w, h), "T08 urandom bit-exact");
    sink_clear(&sink);

    /* Mixed adversarial: top half repeating pattern (high compression), bottom half random noise */
    for (int y = 0; y < h / 2; y++) {
        for (int x = 0; x < w; x++) {
            uint8_t *p = bgra + ((size_t)y * w + x) * 4u;
            p[0] = (uint8_t)((x & 15) * 16);
            p[1] = (uint8_t)((y & 15) * 16);
            p[2] = 0x80u;
            p[3] = 0xFFu;
        }
    }
    tr_tile_encoder_reset(&enc, 0);
    rc = tr_tile_encoder_encode(&enc, bgra, w, h, w * 4, &opts, sink_emit, &sink, NULL, NULL);
    CHECK(rc > 0 && sink.max_pkt_len <= 65536u, "T08 mixed adversarial all pkts <= 65536");
    memset(rgba, 0, sz);
    for (size_t i = 0; i < sink.count; i++) {
        CHECK(tr_tile_decode_packet(sink.pkts[i].data, sink.pkts[i].len, rgba, w, h, NULL) == 0, "T08 dec mixed");
    }
    CHECK(compare_bgra_vs_rgba_exact(bgra, rgba, w, h), "T08 mixed bit-exact");

    sink_clear(&sink);
    tr_tile_encoder_reset(&enc, 1);
    free(bgra);
    free(rgba);
}

/* T09 & T10: First-pkt backpressure rollback & mid-frame backpressure zero-tear recovery */
static void test_t09_t10_backpressure_and_resync(void) {
    const int w = 640, h = 480;
    size_t sz = (size_t)w * h * 4u;
    uint8_t *bgra = (uint8_t *)malloc(sz);
    uint8_t *rgba = (uint8_t *)calloc((size_t)w * h, 4u);
    /* High-entropy pixels so a frame takes multiple packets */
    uint32_t seed = 0x12345678u;
    for (size_t i = 0; i < sz; i++) {
        seed = seed * 1664525u + 1013904223u;
        bgra[i] = (uint8_t)(seed >> 24);
    }

    tr_tile_encoder_t enc;
    tr_tile_encoder_init(&enc, 2);
    cap_sink_t sink;
    sink_init(&sink);
    tr_tile_encode_opts_t opts = {0};
    opts.force_keyframe = 1;
    CHECK(tr_tile_encoder_encode(&enc, bgra, w, h, w * 4, &opts, sink_emit, &sink, NULL, NULL) > 2, "T09 init multi-pkt");
    for (size_t i = 0; i < sink.count; i++) {
        CHECK(tr_tile_decode_packet(sink.pkts[i].data, sink.pkts[i].len, rgba, w, h, NULL) == 0, "T09 init dec");
    }
    sink_clear(&sink);

    /* Modify 2 tiles -> fail on pkt 0 -> verify next_seq rolled back & next frame is non-KF */
    for (int y = 0; y < 64; y++) {
        for (int x = 0; x < 128; x++) {
            bgra[((size_t)y * w + x) * 4 + 0] ^= 0x55u;
        }
    }
    opts.force_keyframe = 0;
    sink.fail_on_idx = 0;
    sink.fail_once = 1;
    uint64_t uncomm[TR_TILE_MASK_WORDS];
    tr_tile_mask_zero(uncomm);
    int rc = tr_tile_encoder_encode(&enc, bgra, w, h, w * 4, &opts, sink_emit, &sink, uncomm, NULL);
    CHECK(rc == -3 && enc.next_seq == 2u && tr_tile_mask_any(uncomm), "T09 pkt0 rollback seq=2");

    tr_tile_encode_result_t res;
    opts.dirty_mask = uncomm;
    rc = tr_tile_encoder_encode(&enc, bgra, w, h, w * 4, &opts, sink_emit, &sink, NULL, &res);
    CHECK(rc == 1 && res.frame_seq == 2u && res.is_keyframe == 0, "T09 retry non-KF seq=2");
    CHECK(tr_tile_decode_packet(sink.pkts[0].data, sink.pkts[0].len, rgba, w, h, NULL) == 0, "T09 retry dec");
    CHECK(compare_bgra_vs_rgba_exact(bgra, rgba, w, h), "T09 canvas exact");
    sink_clear(&sink);

    /* T10: Mutate whole frame -> fail on pkt_idx == 2 -> verify resync KF yields 100% exact canvas */
    for (size_t i = 0; i < sz; i++) {
        seed = seed * 1664525u + 1013904223u;
        bgra[i] = (uint8_t)(seed >> 24);
    }
    opts.dirty_mask = NULL;
    sink.fail_on_idx = 2;
    sink.fail_once = 1;
    tr_tile_mask_zero(uncomm);
    rc = tr_tile_encoder_encode(&enc, bgra, w, h, w * 4, &opts, sink_emit, &sink, uncomm, NULL);
    CHECK(rc == -3 && enc.need_resync_keyframe == 1, "T10 mid-frame abort arms resync KF");
    /* Apply the partial pkts 0..1 to receiver (simulating wire arrival before abort) */
    for (size_t i = 0; i < sink.count; i++) {
        CHECK(tr_tile_decode_packet(sink.pkts[i].data, sink.pkts[i].len, rgba, w, h, NULL) == 0, "T10 partial dec");
    }
    sink_clear(&sink);

    /* Next frame recovers with KF and produces zero-tear exact canvas */
    rc = tr_tile_encoder_encode(&enc, bgra, w, h, w * 4, &opts, sink_emit, &sink, NULL, &res);
    CHECK(rc > 0 && res.is_keyframe == 1, "T10 recovery emits KF");
    for (size_t i = 0; i < sink.count; i++) {
        CHECK(tr_tile_decode_packet(sink.pkts[i].data, sink.pkts[i].len, rgba, w, h, NULL) == 0, "T10 recovery dec");
    }
    CHECK(compare_bgra_vs_rgba_exact(bgra, rgba, w, h), "T10 zero-tear exact canvas");

    sink_clear(&sink);
    tr_tile_encoder_reset(&enc, 1);
    free(bgra);
    free(rgba);
}

/* T11: RGB565 motion frame + 150ms lossless RGBA8888 settle */
static void test_t11_rgb565_and_150ms_settle(void) {
    const int w = 256, h = 128;
    uint8_t *bgra = (uint8_t *)malloc((size_t)w * h * 4u);
    uint8_t *rgba = (uint8_t *)calloc((size_t)w * h, 4u);
    fill_bgra_solid(bgra, w, h, 10, 10, 10, 0xFF);

    tr_tile_encoder_t enc;
    tr_tile_encoder_init(&enc, 2);
    cap_sink_t sink;
    sink_init(&sink);
    tr_tile_encode_opts_t opts = {0};
    opts.force_keyframe = 1;
    opts.now_us = 1000000ull;
    CHECK(tr_tile_encoder_encode(&enc, bgra, w, h, w * 4, &opts, sink_emit, &sink, NULL, NULL) > 0, "T11 init kf");
    for (size_t i = 0; i < sink.count; i++) {
        CHECK(tr_tile_decode_packet(sink.pkts[i].data, sink.pkts[i].len, rgba, w, h, NULL) == 0, "T11 kf dec");
    }
    sink_clear(&sink);

    /* Non-565-aligned gradient so RGB565 is quantifiably lossy until settle */
    for (int y = 0; y < 64; y++) {
        for (int x = 0; x < 128; x++) {
            uint8_t *p = bgra + ((size_t)y * w + x) * 4u;
            p[0] = (uint8_t)(x * 2 + 1);
            p[1] = (uint8_t)(y * 3 + 1);
            p[2] = (uint8_t)((x + y) + 3);
            p[3] = 0xFFu;
        }
    }
    opts.force_keyframe = 0;
    opts.use_rgb565 = 1;
    opts.now_us = 2000000ull;
    tr_tile_encode_result_t res;
    CHECK(tr_tile_encoder_encode(&enc, bgra, w, h, w * 4, &opts, sink_emit, &sink, NULL, &res) == 1, "T11 rgb565 emit");
    CHECK(res.used_rgb565 == 1 && (sink.pkts[0].data[5] & TR_TF_PIXFMT_RGB565) != 0, "T11 flag RGB565 set");
    CHECK(tr_tile_decode_packet(sink.pkts[0].data, sink.pkts[0].len, rgba, w, h, NULL) == 0, "T11 rgb565 dec");
    CHECK(!compare_bgra_vs_rgba_exact(bgra, rgba, w, h), "T11 rgb565 is lossy before settle");
    CHECK(!tr_tile_encoder_needs_settle(&enc, 2100000ull), "T11 not due at +100ms");
    CHECK(tr_tile_encoder_needs_settle(&enc, 2160000ull), "T11 due at +160ms");
    sink_clear(&sink);

    /* Settle pass with empty dirty_mask -> re-sends tainted tiles as lossless RGBA8888 */
    uint64_t empty_mask[TR_TILE_MASK_WORDS];
    tr_tile_mask_zero(empty_mask);
    opts.use_rgb565 = 0;
    opts.now_us = 2160000ull;
    opts.dirty_mask = empty_mask;
    CHECK(tr_tile_encoder_encode(&enc, bgra, w, h, w * 4, &opts, sink_emit, &sink, NULL, &res) == 1, "T11 settle emit");
    CHECK(res.used_rgb565 == 0 && (sink.pkts[0].data[5] & TR_TF_PIXFMT_RGB565) == 0, "T11 settle RGBA8888");
    CHECK(tr_tile_decode_packet(sink.pkts[0].data, sink.pkts[0].len, rgba, w, h, NULL) == 0, "T11 settle dec");
    CHECK(compare_bgra_vs_rgba_exact(bgra, rgba, w, h), "T11 lossless exact after settle");
    CHECK(!tr_tile_encoder_needs_settle(&enc, 2500000ull), "T11 tainted mask cleared");

    sink_clear(&sink);
    tr_tile_encoder_reset(&enc, 1);
    free(bgra);
    free(rgba);
}

/* T12: tr_media in TILES mode with start_paused=1 on temporary Xvfb (0 capture idle, TRTF on wake, 0 x264) */
typedef struct t12_ctx_s {
    int pkts;
    int keyframes;
    int valid_decode;
    uint8_t *canvas;
    int w;
    int h;
} t12_ctx_t;

static int t12_on_tile(void *user, const uint8_t *pkt, size_t len,
                       int is_kf, uint32_t seq, uint16_t pidx, uint16_t pcnt) {
    (void)seq; (void)pidx; (void)pcnt;
    t12_ctx_t *c = (t12_ctx_t *)user;
    if (tr_tile_decode_packet(pkt, len, c->canvas, c->w, c->h, NULL) == 0) {
        __atomic_add_fetch(&c->valid_decode, 1, __ATOMIC_RELEASE);
    }
    if (is_kf) __atomic_add_fetch(&c->keyframes, 1, __ATOMIC_RELEASE);
    __atomic_add_fetch(&c->pkts, 1, __ATOMIC_RELEASE);
    return 0;
}

static void test_t12_media_tiles_idle_and_active(void) {
    const char *disp = ":96";
    pid_t xpid = fork();
    if (xpid == 0) {
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) { dup2(dn, 1); dup2(dn, 2); if (dn > 2) close(dn); }
        execlp("Xvfb", "Xvfb", disp, "-screen", "0", "640x480x24", "-nolisten", "tcp", "-ac", (char *)NULL);
        _exit(127);
    }
    CHECK(xpid > 0, "T12 Xvfb fork");
    int ready = 0;
    for (int i = 0; i < 60; i++) {
        if (access("/tmp/.X11-unix/X96", F_OK) == 0) { ready = 1; break; }
        usleep(50000);
    }
    CHECK(ready, "T12 Xvfb ready");
    if (!ready) { if (xpid > 0) { kill(xpid, SIGKILL); waitpid(xpid, NULL, 0); } return; }

    t12_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.w = 640; ctx.h = 480;
    ctx.canvas = (uint8_t *)calloc((size_t)ctx.w * ctx.h, 4u);

    tr_media_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.display_name = disp;
    cfg.start_paused = 1;
    cfg.skip_clean_frames = 1;
    cfg.out_mode = TR_MEDIA_OUT_TILES;
    cfg.tile_fps = 60;
    cfg.on_tile_packet = t12_on_tile;
    cfg.user = &ctx;

    tr_media *m = tr_media_create(&cfg);
    CHECK(m != NULL && tr_media_start(m) == 0, "T12 tr_media start paused");
    usleep(250000);
    CHECK(tr_media_frames_captured(m) == 0 && __atomic_load_n(&ctx.pkts, __ATOMIC_ACQUIRE) == 0, "T12 0 capture while paused");

    tr_media_set_active(m, 1);
    for (int i = 0; i < 40 && __atomic_load_n(&ctx.pkts, __ATOMIC_ACQUIRE) == 0; i++) usleep(25000);
    CHECK(__atomic_load_n(&ctx.pkts, __ATOMIC_ACQUIRE) > 0 &&
          __atomic_load_n(&ctx.keyframes, __ATOMIC_ACQUIRE) > 0 &&
          __atomic_load_n(&ctx.valid_decode, __ATOMIC_ACQUIRE) == __atomic_load_n(&ctx.pkts, __ATOMIC_ACQUIRE),
          "T12 active emits valid TRTF KF");

    tr_media_set_active(m, 0);
    usleep(150000);
    uint64_t cap_after_pause = tr_media_frames_captured(m);
    usleep(250000);
    CHECK(tr_media_frames_captured(m) == cap_after_pause, "T12 returns to 0 capture on pause");

    tr_media_destroy(m);
    free(ctx.canvas);
    kill(xpid, SIGTERM);
    waitpid(xpid, NULL, 0);
}

/* T13, T14, T15: Must-Fail wire tampering tests */
static void test_t13_t14_t15_must_fail(void) {
    const int w = 128, h = 128;
    uint8_t bgra[128 * 128 * 4];
    uint8_t rgba[128 * 128 * 4];
    for (int i = 0; i < 128 * 128 * 4; i++) bgra[i] = (uint8_t)((i * 37) & 0xFF);

    tr_tile_encoder_t enc;
    tr_tile_encoder_init(&enc, 2);
    cap_sink_t sink;
    sink_init(&sink);
    tr_tile_encode_opts_t opts = {0};
    opts.force_keyframe = 1;
    CHECK(tr_tile_encoder_encode(&enc, bgra, w, h, w * 4, &opts, sink_emit, &sink, NULL, NULL) == 1, "MF base pkt");
    size_t plen = sink.pkts[0].len;
    uint8_t *mut = (uint8_t *)malloc(plen + 16u);
    CHECK(mut != NULL, "MF alloc");

    /* T13: bad magic, bad version, reserved flags bit, mismatched LAST_PKT */
    memcpy(mut, sink.pkts[0].data, plen);
    mut[0] = 'X';
    CHECK(tr_tile_decode_packet(mut, plen, rgba, w, h, NULL) < 0, "T13 bad magic rejected");

    memcpy(mut, sink.pkts[0].data, plen);
    mut[4] = 2u;
    CHECK(tr_tile_decode_packet(mut, plen, rgba, w, h, NULL) < 0, "T13 bad version rejected");

    memcpy(mut, sink.pkts[0].data, plen);
    mut[5] |= 0x80u;
    CHECK(tr_tile_decode_packet(mut, plen, rgba, w, h, NULL) < 0, "T13 reserved flag bit rejected");

    memcpy(mut, sink.pkts[0].data, plen);
    mut[5] &= (uint8_t)(~TR_TF_LAST_PKT);
    CHECK(tr_tile_decode_packet(mut, plen, rgba, w, h, NULL) < 0, "T13 missing LAST_PKT on final pkt rejected");

    /* T14: truncated zlib stream & corrupted zlib byte */
    memcpy(mut, sink.pkts[0].data, plen);
    CHECK(tr_tile_decode_packet(mut, plen - 5u, rgba, w, h, NULL) < 0, "T14 truncated pkt rejected");
    tr_put_le32(mut + 20u, tr_get_le32(mut + 20u) - 5u);
    CHECK(tr_tile_decode_packet(mut, plen - 5u, rgba, w, h, NULL) < 0, "T14 truncated zlib stream rejected");

    memcpy(mut, sink.pkts[0].data, plen);
    mut[plen - 3u] ^= 0xFFu;
    CHECK(tr_tile_decode_packet(mut, plen, rgba, w, h, NULL) < 0, "T14 corrupted zlib byte rejected");

    /* T15: out-of-bounds tile rect (x+w > frame_w, y+h > frame_h, w == 0, invalid tflags) */
    memcpy(mut, sink.pkts[0].data, plen);
    tr_put_le16(mut + TR_TILE_HDR_BYTES + 0u, 96u); /* 96 + 64 = 160 > 128 */
    CHECK(tr_tile_decode_packet(mut, plen, rgba, w, h, NULL) < 0, "T15 x+w > frame_w rejected");

    memcpy(mut, sink.pkts[0].data, plen);
    tr_put_le16(mut + TR_TILE_HDR_BYTES + 2u, 96u); /* 96 + 64 = 160 > 128 */
    CHECK(tr_tile_decode_packet(mut, plen, rgba, w, h, NULL) < 0, "T15 y+h > frame_h rejected");

    memcpy(mut, sink.pkts[0].data, plen);
    tr_put_le16(mut + TR_TILE_HDR_BYTES + 4u, 0u); /* w == 0 */
    CHECK(tr_tile_decode_packet(mut, plen, rgba, w, h, NULL) < 0, "T15 w==0 rejected");

    memcpy(mut, sink.pkts[0].data, plen);
    mut[TR_TILE_HDR_BYTES + 8u] = 2u; /* invalid tflags */
    CHECK(tr_tile_decode_packet(mut, plen, rgba, w, h, NULL) < 0, "T15 bad tflags rejected");

    free(mut);
    sink_clear(&sink);
    tr_tile_encoder_reset(&enc, 1);
}

int main(void) {
    test_t01_wire_layout();
    test_t02_keyframe_1080p_exact();
    test_t03_solid_zero_zlib();
    test_t04_t05_delta_and_false_damage();
    test_t06_t07_odd_dims_and_resize();
    test_t08_urandom_and_mixed_cap();
    test_t09_t10_backpressure_and_resync();
    test_t11_rgb565_and_150ms_settle();
    test_t12_media_tiles_idle_and_active();
    test_t13_t14_t15_must_fail();

    printf("TR_TILE_TEST: %d/%d PASS (%d FAIL)\n", g_pass, g_pass + g_fail, g_fail);
    return g_fail == 0 ? 0 : 1;
}
