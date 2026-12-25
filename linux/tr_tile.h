/* Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com> */
/*
 * tr_tile.h - Lossless/hybrid 64x64 delta tile encoder and TRTF v1 wire codec.
 *
 * Wire format (all multi-byte fields Little-Endian):
 *   TRTF v1 Packet = 24B Header + (tile_count * 12B TileDesc) + zlib_len B
 *   TACK v1 Packet = 4B "TACK" + 4B LE acked_frame_seq
 */
#ifndef TR_TILE_H
#define TR_TILE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TR_TILE_SIZE              64
#define TR_TILE_HDR_BYTES         24u
#define TR_TILE_DESC_BYTES        12u
#define TR_TILE_MAX_PER_PKT       256u
#define TR_TILE_DEFAULT_PKT_CAP   65536u
#define TR_TILE_MAX_DIM           8192
#define TR_TILE_MAX_GRID_W        128
#define TR_TILE_MAX_GRID_H        128
#define TR_TILE_MAX_TILES         (TR_TILE_MAX_GRID_W * TR_TILE_MAX_GRID_H)
#define TR_TILE_MASK_WORDS        (TR_TILE_MAX_TILES / 64)
#define TR_TILE_MAX_PKTS_PER_FRM  4096u
#define TR_TILE_SETTLE_US         150000ull

#define TR_TRTF_VERSION           1u
#define TR_TF_KEYFRAME            0x01u
#define TR_TF_LAST_PKT            0x02u
#define TR_TF_PIXFMT_RGB565       0x04u
#define TR_TF_FLAGS_MASK          0x07u

#define TR_TILE_RAW               0x00u
#define TR_TILE_SOLID             0x01u

/* Little-endian alignment-safe helpers */
static inline void tr_put_le16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static inline void tr_put_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static inline uint16_t tr_get_le16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t tr_get_le32(const uint8_t *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

/* Tile mask helpers */
static inline void tr_tile_mask_zero(uint64_t mask[TR_TILE_MASK_WORDS]) {
    for (int i = 0; i < TR_TILE_MASK_WORDS; i++) mask[i] = 0ull;
}

static inline void tr_tile_mask_set(uint64_t mask[TR_TILE_MASK_WORDS], int idx) {
    if (idx >= 0 && idx < TR_TILE_MAX_TILES) {
        mask[idx >> 6] |= (1ull << (idx & 63));
    }
}

static inline void tr_tile_mask_clear(uint64_t mask[TR_TILE_MASK_WORDS], int idx) {
    if (idx >= 0 && idx < TR_TILE_MAX_TILES) {
        mask[idx >> 6] &= ~(1ull << (idx & 63));
    }
}

static inline int tr_tile_mask_test(const uint64_t mask[TR_TILE_MASK_WORDS], int idx) {
    if (idx < 0 || idx >= TR_TILE_MAX_TILES) return 0;
    return (int)((mask[idx >> 6] >> (idx & 63)) & 1ull);
}

static inline int tr_tile_mask_any(const uint64_t mask[TR_TILE_MASK_WORDS]) {
    for (int i = 0; i < TR_TILE_MASK_WORDS; i++) {
        if (mask[i] != 0ull) return 1;
    }
    return 0;
}

static inline void tr_tile_mask_or(uint64_t dst[TR_TILE_MASK_WORDS],
                                   const uint64_t src[TR_TILE_MASK_WORDS]) {
    for (int i = 0; i < TR_TILE_MASK_WORDS; i++) dst[i] |= src[i];
}

static inline void tr_tile_mask_mark_rect(uint64_t mask[TR_TILE_MASK_WORDS],
                                          int frame_w, int frame_h,
                                          int rx, int ry, int rw, int rh) {
    if (frame_w <= 0 || frame_h <= 0 || rw <= 0 || rh <= 0) return;
    int x0 = rx < 0 ? 0 : rx;
    int y0 = ry < 0 ? 0 : ry;
    int x1 = rx + rw;
    int y1 = ry + rh;
    if (x1 > frame_w) x1 = frame_w;
    if (y1 > frame_h) y1 = frame_h;
    if (x0 >= x1 || y0 >= y1) return;
    int grid_w = (frame_w + TR_TILE_SIZE - 1) / TR_TILE_SIZE;
    int gx0 = x0 / TR_TILE_SIZE;
    int gx1 = (x1 - 1) / TR_TILE_SIZE;
    int gy0 = y0 / TR_TILE_SIZE;
    int gy1 = (y1 - 1) / TR_TILE_SIZE;
    for (int gy = gy0; gy <= gy1; gy++) {
        for (int gx = gx0; gx <= gx1; gx++) {
            tr_tile_mask_set(mask, gy * grid_w + gx);
        }
    }
}

typedef struct tr_tile_hdr_s {
    uint8_t version;
    uint8_t flags;
    uint16_t frame_w;
    uint16_t frame_h;
    uint16_t tile_count;
    uint32_t frame_seq;
    uint16_t pkt_idx;
    uint16_t pkt_cnt;
    uint32_t zlib_len;
} tr_tile_hdr_t;

typedef struct tr_tile_desc_s {
    uint16_t x;
    uint16_t y;
    uint16_t w;
    uint16_t h;
    uint8_t tflags;
    uint8_t r;
    uint8_t g;
    uint8_t b;
} tr_tile_desc_t;

/* Callback fired for each sealed TRTF v1 packet. Return 0 on success, -3 backpressure, <0 error. */
typedef int (*tr_tile_emit_fn)(void *user,
                               const uint8_t *pkt,
                               size_t pkt_len,
                               int is_keyframe,
                               uint32_t frame_seq,
                               uint16_t pkt_idx,
                               uint16_t pkt_cnt);

typedef struct tr_tile_encoder_s {
    uint8_t *prev_bgra;
    size_t prev_cap;
    int prev_w;
    int prev_h;
    int has_prev;
    int need_resync_keyframe;
    uint32_t next_seq;
    int zlib_level;

    /* Reusable staging buffers (freed on reset with free_buffers=1) */
    uint8_t *stage_buf;
    size_t stage_cap;
    uint8_t *tile_pix_buf; /* 64*64*4 = 16384 B */
    uint8_t *zout_buf;     /* compressBound scratch */
    size_t zout_cap;
    uint8_t *pkt_tmp;      /* single-packet build scratch */
    size_t pkt_tmp_cap;

    /* RGB565 motion settle state */
    uint64_t lossy_tainted_mask[TR_TILE_MASK_WORDS];
    int has_lossy_tainted;
    uint64_t last_lossy_us;
} tr_tile_encoder_t;

typedef struct tr_tile_encode_opts_s {
    int force_keyframe;
    int use_rgb565;
    uint32_t pkt_cap;        /* 0 => TR_TILE_DEFAULT_PKT_CAP (65536) */
    uint64_t now_us;         /* monotonic microseconds for 150ms settle */
    const uint64_t *dirty_mask; /* NULL => inspect all tiles */
} tr_tile_encode_opts_t;

typedef struct tr_tile_encode_result_s {
    uint32_t frame_seq;
    uint16_t pkts_total;
    uint16_t pkts_sent;
    uint32_t tiles_changed;
    uint32_t tiles_solid;
    uint32_t bytes_sent;
    int is_keyframe;
    int used_rgb565;
} tr_tile_encode_result_t;

void tr_tile_encoder_init(tr_tile_encoder_t *enc, int zlib_level);
void tr_tile_encoder_reset(tr_tile_encoder_t *enc, int free_buffers);

/* Returns:
 *   >0: number of packets emitted (all succeeded)
 *    0: no changed tiles (0 packets emitted)
 *   <0: emit_fn error (e.g. -3 backpressure) or internal error;
 *       if uncommitted_mask != NULL, unsent tile indices are OR'd into it. */
int tr_tile_encoder_encode(tr_tile_encoder_t *enc,
                           const uint8_t *bgra,
                           int w,
                           int h,
                           int bgra_stride,
                           const tr_tile_encode_opts_t *opts,
                           tr_tile_emit_fn emit_fn,
                           void *emit_user,
                           uint64_t *uncommitted_mask,
                           tr_tile_encode_result_t *out_res);

/* Returns 1 if lossy_tainted_mask has pending tiles ready for 150ms lossless settle. */
int tr_tile_encoder_needs_settle(const tr_tile_encoder_t *enc, uint64_t now_us);

/* Parse and validate a TRTF v1 packet header (strict bounds & flag checks). Returns 0 ok, <0 invalid. */
int tr_tile_parse_header(const uint8_t *pkt, size_t pkt_len, tr_tile_hdr_t *out_hdr);

/* Decode and apply a TRTF v1 packet onto an RGBA8888 canvas buffer (w*h*4).
 * Returns 0 on success, <0 on any wire/bounds/zlib integrity violation. */
int tr_tile_decode_packet(const uint8_t *pkt,
                          size_t pkt_len,
                          uint8_t *dst_rgba,
                          int dst_w,
                          int dst_h,
                          tr_tile_hdr_t *out_hdr);

/* Parse 8-byte TACK v1 message. Returns 0 on valid TACK and sets *out_seq, -1 otherwise. */
int tr_tile_parse_tack(const uint8_t *data, size_t len, uint32_t *out_seq);

#ifdef __cplusplus
}
#endif

#endif /* TR_TILE_H */
