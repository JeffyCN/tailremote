/* Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com> */
/*
 * tr_tile.c - 64x64 delta tile encoder, zlib L2 adaptive packetizer,
 *             and strict TRTF v1 / TACK v1 wire validator/decoder.
 */
#define _GNU_SOURCE
#include "tr_tile.h"

#include <stdlib.h>
#include <string.h>
#include <zlib.h>

typedef struct tile_item_s {
    int idx;
    uint16_t x;
    uint16_t y;
    uint16_t w;
    uint16_t h;
    uint8_t tflags;
    uint8_t r;
    uint8_t g;
    uint8_t b;
} tile_item_t;

typedef struct staged_pkt_s {
    size_t offset;
    size_t len;
    int tile_start;
    int tile_count;
} staged_pkt_t;

void tr_tile_encoder_init(tr_tile_encoder_t *enc, int zlib_level) {
    if (!enc) return;
    memset(enc, 0, sizeof(*enc));
    enc->zlib_level = (zlib_level >= 1 && zlib_level <= 9) ? zlib_level : 2;
    enc->next_seq = 1u;
}

void tr_tile_encoder_reset(tr_tile_encoder_t *enc, int free_buffers) {
    if (!enc) return;
    enc->prev_w = 0;
    enc->prev_h = 0;
    enc->has_prev = 0;
    enc->need_resync_keyframe = 0;
    enc->next_seq = 1u;
    tr_tile_mask_zero(enc->lossy_tainted_mask);
    enc->has_lossy_tainted = 0;
    enc->last_lossy_us = 0;
    if (free_buffers) {
        free(enc->prev_bgra); enc->prev_bgra = NULL; enc->prev_cap = 0;
        free(enc->stage_buf); enc->stage_buf = NULL; enc->stage_cap = 0;
        free(enc->tile_pix_buf); enc->tile_pix_buf = NULL;
        free(enc->zout_buf); enc->zout_buf = NULL; enc->zout_cap = 0;
        free(enc->pkt_tmp); enc->pkt_tmp = NULL; enc->pkt_tmp_cap = 0;
    }
}

int tr_tile_encoder_needs_settle(const tr_tile_encoder_t *enc, uint64_t now_us) {
    if (!enc || !enc->has_lossy_tainted || !enc->has_prev) return 0;
    if (now_us >= enc->last_lossy_us && (now_us - enc->last_lossy_us) >= TR_TILE_SETTLE_US) {
        return 1;
    }
    return 0;
}

static int ensure_buf(uint8_t **ptr, size_t *cap, size_t need) {
    if (*cap >= need && *ptr) return 0;
    size_t ncap = (*cap == 0) ? need : *cap;
    while (ncap < need) {
        if (ncap > (size_t)1 << 28) { ncap = need; break; }
        ncap *= 2u;
    }
    uint8_t *nb = (uint8_t *)realloc(*ptr, ncap);
    if (!nb) return -1;
    *ptr = nb;
    *cap = ncap;
    return 0;
}

/* Compare tile RGB24 (ignoring X11 4th filler byte) and detect solid fill in one pass. */
static int scan_tile_bgra(const uint8_t *bgra, int bgra_stride,
                          const uint8_t *prev_bgra, int prev_stride,
                          int compare_prev,
                          int x, int y, int tw, int th,
                          int *out_is_solid,
                          uint8_t *out_r, uint8_t *out_g, uint8_t *out_b) {
    const uint8_t *first_row = bgra + (size_t)y * (size_t)bgra_stride + (size_t)x * 4u;
    uint32_t first_rgb = 0;
    memcpy(&first_rgb, first_row, 4u);
    first_rgb &= 0x00FFFFFFu;

    int changed = compare_prev ? 0 : 1;
    int solid = 1;

    for (int row = 0; row < th; row++) {
        const uint8_t *s = bgra + (size_t)(y + row) * (size_t)bgra_stride + (size_t)x * 4u;
        const uint8_t *p = compare_prev
                               ? (prev_bgra + (size_t)(y + row) * (size_t)prev_stride + (size_t)x * 4u)
                               : NULL;
        for (int col = 0; col < tw; col++) {
            uint32_t cur = 0;
            memcpy(&cur, s + (size_t)col * 4u, 4u);
            uint32_t rgb = cur & 0x00FFFFFFu;
            if (solid && rgb != first_rgb) {
                solid = 0;
            }
            if (!changed) {
                uint32_t prev = 0;
                memcpy(&prev, p + (size_t)col * 4u, 4u);
                if (((cur ^ prev) & 0x00FFFFFFu) != 0u) {
                    changed = 1;
                }
            }
            if (changed && !solid) {
                /* Once we know tile changed AND is non-solid, short-circuit immediately */
                *out_is_solid = 0;
                *out_r = 0; *out_g = 0; *out_b = 0;
                return 1;
            }
        }
    }
    *out_is_solid = solid;
    if (solid) {
        *out_b = (uint8_t)(first_rgb & 0xFFu);
        *out_g = (uint8_t)((first_rgb >> 8) & 0xFFu);
        *out_r = (uint8_t)((first_rgb >> 16) & 0xFFu);
    } else {
        *out_r = 0; *out_g = 0; *out_b = 0;
    }
    return changed;
}

/* Pack one tile from BGRA into tightly packed RGBA8888 (A=0xFF) or RGB565LE. */
static size_t pack_tile_pixels(const uint8_t *bgra, int bgra_stride,
                               const tile_item_t *t, int use_rgb565,
                               uint8_t *out) {
    size_t pos = 0;
    if (!use_rgb565) {
        for (int row = 0; row < (int)t->h; row++) {
            const uint8_t *s = bgra + (size_t)(t->y + row) * (size_t)bgra_stride + (size_t)t->x * 4u;
            for (int col = 0; col < (int)t->w; col++) {
                out[pos + 0u] = s[col * 4 + 2]; /* R */
                out[pos + 1u] = s[col * 4 + 1]; /* G */
                out[pos + 2u] = s[col * 4 + 0]; /* B */
                out[pos + 3u] = 0xFFu;          /* Opaque alpha */
                pos += 4u;
            }
        }
    } else {
        for (int row = 0; row < (int)t->h; row++) {
            const uint8_t *s = bgra + (size_t)(t->y + row) * (size_t)bgra_stride + (size_t)t->x * 4u;
            for (int col = 0; col < (int)t->w; col++) {
                uint16_t b = s[col * 4 + 0];
                uint16_t g = s[col * 4 + 1];
                uint16_t r = s[col * 4 + 2];
                uint16_t v = (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
                out[pos + 0u] = (uint8_t)(v & 0xFFu);
                out[pos + 1u] = (uint8_t)((v >> 8) & 0xFFu);
                pos += 2u;
            }
        }
    }
    return pos;
}

static void copy_tile_to_prev(uint8_t *prev_bgra, int prev_stride,
                              const uint8_t *src_bgra, int src_stride,
                              int frame_w, int frame_h,
                              const tile_item_t *t) {
    if (!prev_bgra || !src_bgra || !t || frame_w <= 0 || frame_h <= 0) return;
    if (t->w == 0 || t->h == 0) return;
    if ((int)t->x + (int)t->w > frame_w || (int)t->y + (int)t->h > frame_h) return;
    if (prev_stride < frame_w * 4 || src_stride < frame_w * 4) return;
    size_t row_bytes = (size_t)t->w * 4u;
    for (int row = 0; row < (int)t->h; row++) {
        uint8_t *d = prev_bgra + (size_t)(t->y + row) * (size_t)prev_stride + (size_t)t->x * 4u;
        const uint8_t *s = src_bgra + (size_t)(t->y + row) * (size_t)src_stride + (size_t)t->x * 4u;
        memcpy(d, s, row_bytes);
    }
}

static int should_seal_before(const z_stream *zs, int batch_tiles, size_t next_raw, uint32_t pkt_cap) {
    if (batch_tiles >= (int)TR_TILE_MAX_PER_PKT) return 1;
    uint32_t out_thresh = (pkt_cap >= TR_TILE_DEFAULT_PKT_CAP) ? 24576u : (pkt_cap / 3u);
    if (zs->total_out >= out_thresh) return 1;
    if (zs->total_in >= zs->total_out) {
        unsigned long saved = zs->total_in - zs->total_out;
        if (saved < 32768ul && (zs->total_in + (unsigned long)next_raw) > 49152ul) {
            return 1;
        }
    } else {
        if ((zs->total_in + (unsigned long)next_raw) > 49152ul) {
            return 1;
        }
    }
    return 0;
}

/* Compress and serialize a specific contiguous slice of tiles[start..start+count)
 * into enc->pkt_tmp. Returns packet byte length (>0), or 0 if it exceeds pkt_cap,
 * or <0 on fatal zlib/alloc error. */
static int build_one_packet(tr_tile_encoder_t *enc,
                            const uint8_t *bgra, int bgra_stride,
                            int frame_w, int frame_h,
                            int is_keyframe, int use_rgb565,
                            const tile_item_t *tiles, int start, int count,
                            uint32_t pkt_cap,
                            size_t *out_len) {
    size_t dir_bytes = (size_t)count * TR_TILE_DESC_BYTES;
    size_t hdr_and_dir = TR_TILE_HDR_BYTES + dir_bytes;
    if (hdr_and_dir > pkt_cap) return 0;

    int has_raw = 0;
    for (int i = 0; i < count; i++) {
        if (tiles[start + i].tflags == TR_TILE_RAW) {
            has_raw = 1;
            break;
        }
    }

    size_t zlib_len = 0;
    if (has_raw) {
        size_t max_zout = (size_t)pkt_cap + 65536u;
        if (ensure_buf(&enc->zout_buf, &enc->zout_cap, max_zout) != 0) return -1;

        z_stream zs;
        memset(&zs, 0, sizeof(zs));
        if (deflateInit2(&zs, enc->zlib_level, Z_DEFLATED, 15, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
            return -1;
        }
        zs.next_out = enc->zout_buf;
        zs.avail_out = (uInt)enc->zout_cap;

        int zrc = Z_OK;
        for (int i = 0; i < count; i++) {
            const tile_item_t *t = &tiles[start + i];
            if (t->tflags != TR_TILE_RAW) continue;
            size_t plen = pack_tile_pixels(bgra, bgra_stride, t, use_rgb565, enc->tile_pix_buf);
            zs.next_in = enc->tile_pix_buf;
            zs.avail_in = (uInt)plen;
            while (zs.avail_in > 0u) {
                if (zs.avail_out == 0u) {
                    deflateEnd(&zs);
                    return 0; /* exceeded buffer -> caller splits */
                }
                zrc = deflate(&zs, Z_NO_FLUSH);
                if (zrc != Z_OK) {
                    deflateEnd(&zs);
                    return -1;
                }
            }
        }
        for (;;) {
            if (zs.avail_out == 0u) {
                deflateEnd(&zs);
                return 0;
            }
            zrc = deflate(&zs, Z_FINISH);
            if (zrc == Z_STREAM_END) break;
            if (zrc != Z_OK && zrc != Z_BUF_ERROR) {
                deflateEnd(&zs);
                return -1;
            }
        }
        zlib_len = (size_t)zs.total_out;
        deflateEnd(&zs);
    }

    size_t total = hdr_and_dir + zlib_len;
    if (total > (size_t)pkt_cap) {
        return 0; /* caller splits */
    }
    if (ensure_buf(&enc->pkt_tmp, &enc->pkt_tmp_cap, total) != 0) return -1;

    uint8_t *p = enc->pkt_tmp;
    p[0] = 'T'; p[1] = 'R'; p[2] = 'T'; p[3] = 'F';
    p[4] = TR_TRTF_VERSION;
    uint8_t flags = 0u;
    if (is_keyframe) flags |= TR_TF_KEYFRAME;
    if (use_rgb565) flags |= TR_TF_PIXFMT_RGB565;
    p[5] = flags;
    tr_put_le16(p + 6u, (uint16_t)frame_w);
    tr_put_le16(p + 8u, (uint16_t)frame_h);
    tr_put_le16(p + 10u, (uint16_t)count);
    tr_put_le32(p + 12u, 0u); /* patched once pkt_cnt known */
    tr_put_le16(p + 16u, 0u);
    tr_put_le16(p + 18u, 0u);
    tr_put_le32(p + 20u, (uint32_t)zlib_len);

    size_t off = TR_TILE_HDR_BYTES;
    for (int i = 0; i < count; i++) {
        const tile_item_t *t = &tiles[start + i];
        tr_put_le16(p + off + 0u, t->x);
        tr_put_le16(p + off + 2u, t->y);
        tr_put_le16(p + off + 4u, t->w);
        tr_put_le16(p + off + 6u, t->h);
        p[off + 8u] = t->tflags;
        p[off + 9u] = t->r;
        p[off + 10u] = t->g;
        p[off + 11u] = t->b;
        off += TR_TILE_DESC_BYTES;
    }
    if (zlib_len > 0u) {
        memcpy(p + off, enc->zout_buf, zlib_len);
    }
    *out_len = total;
    return 1;
}

static int append_staged_pkt(tr_tile_encoder_t *enc,
                             const uint8_t *pkt, size_t pkt_len,
                             int tile_start, int tile_count,
                             staged_pkt_t *pkts, int *pkt_cnt, int max_pkts,
                             size_t *stage_used) {
    if (*pkt_cnt >= max_pkts) return -1;
    if (ensure_buf(&enc->stage_buf, &enc->stage_cap, *stage_used + pkt_len) != 0) return -1;
    memcpy(enc->stage_buf + *stage_used, pkt, pkt_len);
    pkts[*pkt_cnt].offset = *stage_used;
    pkts[*pkt_cnt].len = pkt_len;
    pkts[*pkt_cnt].tile_start = tile_start;
    pkts[*pkt_cnt].tile_count = tile_count;
    *stage_used += pkt_len;
    (*pkt_cnt)++;
    return 0;
}

/* Recursively split a batch that exceeded pkt_cap (100% deterministic termination). */
static int emit_split_range(tr_tile_encoder_t *enc,
                            const uint8_t *bgra, int bgra_stride,
                            int frame_w, int frame_h,
                            int is_keyframe, int use_rgb565,
                            const tile_item_t *tiles, int start, int count,
                            uint32_t pkt_cap,
                            staged_pkt_t *pkts, int *pkt_cnt, int max_pkts,
                            size_t *stage_used) {
    if (count <= 0) return 0;
    size_t plen = 0;
    int rc = build_one_packet(enc, bgra, bgra_stride, frame_w, frame_h,
                              is_keyframe, use_rgb565, tiles, start, count, pkt_cap, &plen);
    if (rc < 0) return -1;
    if (rc == 1) {
        return append_staged_pkt(enc, enc->pkt_tmp, plen, start, count,
                                 pkts, pkt_cnt, max_pkts, stage_used);
    }
    if (count == 1) {
        return -1; /* even 1 tile exceeded pkt_cap (impossible for pkt_cap >= 16500) */
    }
    int left = count / 2;
    if (left < 1) left = 1;
    int right = count - left;
    if (emit_split_range(enc, bgra, bgra_stride, frame_w, frame_h,
                         is_keyframe, use_rgb565, tiles, start, left, pkt_cap,
                         pkts, pkt_cnt, max_pkts, stage_used) != 0) return -1;
    return emit_split_range(enc, bgra, bgra_stride, frame_w, frame_h,
                            is_keyframe, use_rgb565, tiles, start + left, right, pkt_cap,
                            pkts, pkt_cnt, max_pkts, stage_used);
}

int tr_tile_encoder_encode(tr_tile_encoder_t *enc,
                           const uint8_t *bgra,
                           int w,
                           int h,
                           int bgra_stride,
                           const tr_tile_encode_opts_t *opts,
                           tr_tile_emit_fn emit_fn,
                           void *emit_user,
                           uint64_t *uncommitted_mask,
                           tr_tile_encode_result_t *out_res) {
    if (out_res) memset(out_res, 0, sizeof(*out_res));
    if (!enc || !bgra || !emit_fn || w <= 0 || h <= 0 ||
        w > TR_TILE_MAX_DIM || h > TR_TILE_MAX_DIM || bgra_stride < w * 4) {
        return -1;
    }

    int force_kf = (opts && opts->force_keyframe) ? 1 : 0;
    int want_565 = (opts && opts->use_rgb565) ? 1 : 0;
    uint32_t pkt_cap = (opts && opts->pkt_cap > 0u) ? opts->pkt_cap : TR_TILE_DEFAULT_PKT_CAP;
    if (pkt_cap > TR_TILE_DEFAULT_PKT_CAP) pkt_cap = TR_TILE_DEFAULT_PKT_CAP;
    if (pkt_cap < 17000u) pkt_cap = 17000u;
    uint64_t now_us = opts ? opts->now_us : 0ull;

    int dim_changed = (!enc->has_prev || enc->prev_w != w || enc->prev_h != h);
    int is_keyframe = (dim_changed || force_kf || enc->need_resync_keyframe) ? 1 : 0;

    size_t prev_need = (size_t)w * (size_t)h * 4u;
    if (dim_changed) {
        if (ensure_buf(&enc->prev_bgra, &enc->prev_cap, prev_need) != 0) return -1;
        memset(enc->prev_bgra, 0, prev_need);
        enc->prev_w = w;
        enc->prev_h = h;
        enc->has_prev = 0;
        tr_tile_mask_zero(enc->lossy_tainted_mask);
        enc->has_lossy_tainted = 0;
    }
    if (!enc->tile_pix_buf) {
        enc->tile_pix_buf = (uint8_t *)malloc(TR_TILE_SIZE * TR_TILE_SIZE * 4u);
        if (!enc->tile_pix_buf) return -1;
    }

    int settle_due = (!is_keyframe && !want_565 && tr_tile_encoder_needs_settle(enc, now_us)) ? 1 : 0;
    int use_rgb565 = (!is_keyframe && want_565) ? 1 : 0;

    int grid_w = (w + TR_TILE_SIZE - 1) / TR_TILE_SIZE;
    int grid_h = (h + TR_TILE_SIZE - 1) / TR_TILE_SIZE;
    int total_grid = grid_w * grid_h;
    if (total_grid <= 0 || total_grid > TR_TILE_MAX_TILES) return -1;

    tile_item_t *tiles = (tile_item_t *)malloc((size_t)total_grid * sizeof(tile_item_t));
    if (!tiles) return -1;

    int changed_n = 0;
    uint32_t solid_n = 0;
    const uint64_t *dirty_mask = opts ? opts->dirty_mask : NULL;

    for (int gy = 0; gy < grid_h; gy++) {
        int ty = gy * TR_TILE_SIZE;
        int th = (ty + TR_TILE_SIZE <= h) ? TR_TILE_SIZE : (h - ty);
        for (int gx = 0; gx < grid_w; gx++) {
            int idx = gy * grid_w + gx;
            int tainted_settle = (settle_due && tr_tile_mask_test(enc->lossy_tainted_mask, idx)) ? 1 : 0;
            if (!is_keyframe && dirty_mask && !tainted_settle && !tr_tile_mask_test(dirty_mask, idx)) {
                continue;
            }
            int tx = gx * TR_TILE_SIZE;
            int tw = (tx + TR_TILE_SIZE <= w) ? TR_TILE_SIZE : (w - tx);
            int is_solid = 0;
            uint8_t sr = 0, sg = 0, sb = 0;
            int cmp_prev = (is_keyframe || tainted_settle) ? 0 : 1;
            int changed = scan_tile_bgra(bgra, bgra_stride, enc->prev_bgra, w * 4,
                                         cmp_prev, tx, ty, tw, th,
                                         &is_solid, &sr, &sg, &sb);
            if (!changed) continue;
            tile_item_t *it = &tiles[changed_n++];
            it->idx = idx;
            it->x = (uint16_t)tx;
            it->y = (uint16_t)ty;
            it->w = (uint16_t)tw;
            it->h = (uint16_t)th;
            it->tflags = is_solid ? TR_TILE_SOLID : TR_TILE_RAW;
            it->r = sr;
            it->g = sg;
            it->b = sb;
            if (is_solid) solid_n++;
        }
    }

    if (changed_n == 0) {
        free(tiles);
        return 0;
    }

    /* Stage packets with streaming heuristic + deterministic split guarantee */
    staged_pkt_t *pkts = (staged_pkt_t *)malloc(TR_TILE_MAX_PKTS_PER_FRM * sizeof(staged_pkt_t));
    if (!pkts) {
        free(tiles);
        return -1;
    }
    int pkt_cnt = 0;
    size_t stage_used = 0;
    size_t max_zout = (size_t)pkt_cap + 65536u;
    if (ensure_buf(&enc->zout_buf, &enc->zout_cap, max_zout) != 0) {
        free(pkts);
        free(tiles);
        return -1;
    }

    int cur = 0;
    int stage_err = 0;
    while (cur < changed_n && !stage_err) {
        int batch_start = cur;
        int batch_n = 0;
        int has_raw = 0;
        int z_inited = 0;
        z_stream zs;
        memset(&zs, 0, sizeof(zs));

        while (cur < changed_n) {
            const tile_item_t *t = &tiles[cur];
            size_t next_raw = (t->tflags == TR_TILE_RAW)
                                  ? ((size_t)t->w * (size_t)t->h * (use_rgb565 ? 2u : 4u))
                                  : 0u;
            if (batch_n > 0) {
                if (batch_n >= (int)TR_TILE_MAX_PER_PKT) break;
                if (t->tflags == TR_TILE_RAW && z_inited &&
                    should_seal_before(&zs, batch_n, next_raw, pkt_cap)) {
                    break;
                }
            }

            if (t->tflags == TR_TILE_RAW) {
                if (!z_inited) {
                    if (deflateInit2(&zs, enc->zlib_level, Z_DEFLATED, 15, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
                        stage_err = -1;
                        break;
                    }
                    zs.next_out = enc->zout_buf;
                    zs.avail_out = (uInt)enc->zout_cap;
                    z_inited = 1;
                }
                size_t plen = pack_tile_pixels(bgra, bgra_stride, t, use_rgb565, enc->tile_pix_buf);
                zs.next_in = enc->tile_pix_buf;
                zs.avail_in = (uInt)plen;
                while (zs.avail_in > 0u) {
                    if (zs.avail_out == 0u) {
                        /* Overflowed scratch; seal via deterministic split */
                        break;
                    }
                    if (deflate(&zs, Z_NO_FLUSH) != Z_OK) {
                        stage_err = -1;
                        break;
                    }
                }
                if (stage_err) break;
                has_raw = 1;
            }
            batch_n++;
            cur++;
        }

        size_t zlib_len = 0;
        int oversized = 0;
        if (!stage_err && z_inited) {
            if (zs.avail_in > 0u || zs.avail_out == 0u) {
                oversized = 1;
            } else {
                for (;;) {
                    if (zs.avail_out == 0u) {
                        oversized = 1;
                        break;
                    }
                    int zrc = deflate(&zs, Z_FINISH);
                    if (zrc == Z_STREAM_END) break;
                    if (zrc != Z_OK && zrc != Z_BUF_ERROR) {
                        stage_err = -1;
                        break;
                    }
                }
                zlib_len = (size_t)zs.total_out;
            }
            deflateEnd(&zs);
            z_inited = 0;
        } else if (z_inited) {
            deflateEnd(&zs);
            z_inited = 0;
        }
        if (stage_err) break;

        size_t hdr_and_dir = TR_TILE_HDR_BYTES + (size_t)batch_n * TR_TILE_DESC_BYTES;
        size_t pkt_len = hdr_and_dir + (has_raw ? zlib_len : 0u);
        if (oversized || pkt_len > (size_t)pkt_cap) {
            if (emit_split_range(enc, bgra, bgra_stride, w, h,
                                 is_keyframe, use_rgb565, tiles, batch_start, batch_n,
                                 pkt_cap, pkts, &pkt_cnt, (int)TR_TILE_MAX_PKTS_PER_FRM,
                                 &stage_used) != 0) {
                stage_err = -1;
                break;
            }
        } else {
            if (ensure_buf(&enc->pkt_tmp, &enc->pkt_tmp_cap, pkt_len) != 0) {
                stage_err = -1;
                break;
            }
            uint8_t *p = enc->pkt_tmp;
            p[0] = 'T'; p[1] = 'R'; p[2] = 'T'; p[3] = 'F';
            p[4] = TR_TRTF_VERSION;
            uint8_t flags = 0u;
            if (is_keyframe) flags |= TR_TF_KEYFRAME;
            if (use_rgb565) flags |= TR_TF_PIXFMT_RGB565;
            p[5] = flags;
            tr_put_le16(p + 6u, (uint16_t)w);
            tr_put_le16(p + 8u, (uint16_t)h);
            tr_put_le16(p + 10u, (uint16_t)batch_n);
            tr_put_le32(p + 12u, 0u);
            tr_put_le16(p + 16u, 0u);
            tr_put_le16(p + 18u, 0u);
            tr_put_le32(p + 20u, (uint32_t)(has_raw ? zlib_len : 0u));

            size_t off = TR_TILE_HDR_BYTES;
            for (int i = 0; i < batch_n; i++) {
                const tile_item_t *t = &tiles[batch_start + i];
                tr_put_le16(p + off + 0u, t->x);
                tr_put_le16(p + off + 2u, t->y);
                tr_put_le16(p + off + 4u, t->w);
                tr_put_le16(p + off + 6u, t->h);
                p[off + 8u] = t->tflags;
                p[off + 9u] = t->r;
                p[off + 10u] = t->g;
                p[off + 11u] = t->b;
                off += TR_TILE_DESC_BYTES;
            }
            if (has_raw && zlib_len > 0u) {
                memcpy(p + off, enc->zout_buf, zlib_len);
            }
            if (append_staged_pkt(enc, p, pkt_len, batch_start, batch_n,
                                  pkts, &pkt_cnt, (int)TR_TILE_MAX_PKTS_PER_FRM,
                                  &stage_used) != 0) {
                stage_err = -1;
                break;
            }
        }
    }

    if (stage_err || pkt_cnt <= 0) {
        free(pkts);
        free(tiles);
        return -1;
    }

    /* Assign monotonic frame_seq and patch packet indices + TR_TF_LAST_PKT */
    uint32_t frame_seq = enc->next_seq++;
    if (enc->next_seq == 0u) enc->next_seq = 1u;

    for (int p = 0; p < pkt_cnt; p++) {
        uint8_t *hdr = enc->stage_buf + pkts[p].offset;
        if (p == pkt_cnt - 1) {
            hdr[5] |= TR_TF_LAST_PKT;
        }
        tr_put_le32(hdr + 12u, frame_seq);
        tr_put_le16(hdr + 16u, (uint16_t)p);
        tr_put_le16(hdr + 18u, (uint16_t)pkt_cnt);
    }

    /* Emit packets and commit prev_bgra ONLY for tiles whose packet succeeded */
    uint16_t sent_n = 0;
    uint32_t sent_bytes = 0;
    int emit_rc = 0;
    for (int p = 0; p < pkt_cnt; p++) {
        const uint8_t *pkt_ptr = enc->stage_buf + pkts[p].offset;
        size_t pkt_len = pkts[p].len;
        emit_rc = emit_fn(emit_user, pkt_ptr, pkt_len, is_keyframe,
                          frame_seq, (uint16_t)p, (uint16_t)pkt_cnt);
        if (emit_rc != 0) {
            /* Return all uncommitted tile indices to caller mask */
            if (uncommitted_mask) {
                for (int q = p; q < pkt_cnt; q++) {
                    int ts = pkts[q].tile_start;
                    int tc = pkts[q].tile_count;
                    for (int k = 0; k < tc; k++) {
                        tr_tile_mask_set(uncommitted_mask, tiles[ts + k].idx);
                    }
                }
            }
            if (p == 0) {
                /* Zero bytes hit the wire: rollback frame_seq, no keyframe amplification */
                enc->next_seq = frame_seq;
            } else {
                /* Mid-frame abort: force keyframe resync so receiver cannot tear */
                enc->need_resync_keyframe = 1;
            }
            break;
        }
        /* Packet accepted by SCTP queue: commit those tiles to prev_bgra */
        int ts = pkts[p].tile_start;
        int tc = pkts[p].tile_count;
        for (int k = 0; k < tc; k++) {
            const tile_item_t *t = &tiles[ts + k];
            copy_tile_to_prev(enc->prev_bgra, w * 4, bgra, bgra_stride, w, h, t);
            if (use_rgb565 && t->tflags == TR_TILE_RAW) {
                tr_tile_mask_set(enc->lossy_tainted_mask, t->idx);
                enc->has_lossy_tainted = 1;
            } else {
                tr_tile_mask_clear(enc->lossy_tainted_mask, t->idx);
            }
        }
        sent_n++;
        sent_bytes += (uint32_t)pkt_len;
    }

    if (emit_rc == 0) {
        enc->has_prev = 1;
        enc->need_resync_keyframe = 0;
        if (use_rgb565) {
            enc->last_lossy_us = now_us;
        } else {
            enc->has_lossy_tainted = tr_tile_mask_any(enc->lossy_tainted_mask);
        }
    }

    if (out_res) {
        out_res->frame_seq = frame_seq;
        out_res->pkts_total = (uint16_t)pkt_cnt;
        out_res->pkts_sent = sent_n;
        out_res->tiles_changed = (uint32_t)changed_n;
        out_res->tiles_solid = solid_n;
        out_res->bytes_sent = sent_bytes;
        out_res->is_keyframe = is_keyframe;
        out_res->used_rgb565 = use_rgb565;
    }

    free(pkts);
    free(tiles);
    return (emit_rc == 0) ? (int)sent_n : emit_rc;
}

int tr_tile_parse_header(const uint8_t *pkt, size_t pkt_len, tr_tile_hdr_t *out_hdr) {
    if (!pkt || pkt_len < TR_TILE_HDR_BYTES) return -1;
    if (pkt[0] != 'T' || pkt[1] != 'R' || pkt[2] != 'T' || pkt[3] != 'F') return -2;
    uint8_t ver = pkt[4];
    uint8_t flags = pkt[5];
    if (ver != TR_TRTF_VERSION) return -3;
    if ((flags & (uint8_t)(~TR_TF_FLAGS_MASK)) != 0u) return -4;

    uint16_t fw = tr_get_le16(pkt + 6u);
    uint16_t fh = tr_get_le16(pkt + 8u);
    uint16_t tcnt = tr_get_le16(pkt + 10u);
    uint32_t fseq = tr_get_le32(pkt + 12u);
    uint16_t pidx = tr_get_le16(pkt + 16u);
    uint16_t pcnt = tr_get_le16(pkt + 18u);
    uint32_t zlen = tr_get_le32(pkt + 20u);

    if (fw == 0u || fw > TR_TILE_MAX_DIM || fh == 0u || fh > TR_TILE_MAX_DIM) return -5;
    if (tcnt == 0u || tcnt > TR_TILE_MAX_PER_PKT) return -6;
    if (pcnt == 0u || pcnt > TR_TILE_MAX_PKTS_PER_FRM || pidx >= pcnt) return -7;
    int last_flag = (flags & TR_TF_LAST_PKT) != 0u;
    if (last_flag != (pidx + 1u == pcnt)) return -8;

    size_t expected = TR_TILE_HDR_BYTES + (size_t)tcnt * TR_TILE_DESC_BYTES + (size_t)zlen;
    if (expected != pkt_len) return -9;

    if (out_hdr) {
        out_hdr->version = ver;
        out_hdr->flags = flags;
        out_hdr->frame_w = fw;
        out_hdr->frame_h = fh;
        out_hdr->tile_count = tcnt;
        out_hdr->frame_seq = fseq;
        out_hdr->pkt_idx = pidx;
        out_hdr->pkt_cnt = pcnt;
        out_hdr->zlib_len = zlen;
    }
    return 0;
}

int tr_tile_decode_packet(const uint8_t *pkt,
                          size_t pkt_len,
                          uint8_t *dst_rgba,
                          int dst_w,
                          int dst_h,
                          tr_tile_hdr_t *out_hdr) {
    tr_tile_hdr_t hdr;
    int rc = tr_tile_parse_header(pkt, pkt_len, &hdr);
    if (rc != 0) return rc;
    if (out_hdr) *out_hdr = hdr;
    if (!dst_rgba || dst_w != (int)hdr.frame_w || dst_h != (int)hdr.frame_h) return -10;

    int is_565 = (hdr.flags & TR_TF_PIXFMT_RGB565) != 0u;
    size_t bpp = is_565 ? 2u : 4u;

    tr_tile_desc_t descs[TR_TILE_MAX_PER_PKT];
    size_t expected_raw = 0u;
    int has_raw = 0;

    size_t off = TR_TILE_HDR_BYTES;
    for (uint16_t i = 0; i < hdr.tile_count; i++) {
        descs[i].x = tr_get_le16(pkt + off + 0u);
        descs[i].y = tr_get_le16(pkt + off + 2u);
        descs[i].w = tr_get_le16(pkt + off + 4u);
        descs[i].h = tr_get_le16(pkt + off + 6u);
        descs[i].tflags = pkt[off + 8u];
        descs[i].r = pkt[off + 9u];
        descs[i].g = pkt[off + 10u];
        descs[i].b = pkt[off + 11u];
        off += TR_TILE_DESC_BYTES;

        if (descs[i].w == 0u || descs[i].w > TR_TILE_SIZE ||
            descs[i].h == 0u || descs[i].h > TR_TILE_SIZE) {
            return -11;
        }
        if ((uint32_t)descs[i].x + (uint32_t)descs[i].w > (uint32_t)hdr.frame_w ||
            (uint32_t)descs[i].y + (uint32_t)descs[i].h > (uint32_t)hdr.frame_h) {
            return -12;
        }
        if (descs[i].tflags != TR_TILE_RAW && descs[i].tflags != TR_TILE_SOLID) {
            return -13;
        }
        if (descs[i].tflags == TR_TILE_RAW) {
            has_raw = 1;
            expected_raw += (size_t)descs[i].w * (size_t)descs[i].h * bpp;
        }
    }

    if (!has_raw && hdr.zlib_len != 0u) return -14;
    if (has_raw && hdr.zlib_len == 0u) return -15;

    uint8_t *raw_buf = NULL;
    if (has_raw) {
        raw_buf = (uint8_t *)malloc(expected_raw + 1u);
        if (!raw_buf) return -16;
        z_stream zs;
        memset(&zs, 0, sizeof(zs));
        if (inflateInit(&zs) != Z_OK) {
            free(raw_buf);
            return -17;
        }
        zs.next_in = (Bytef *)(pkt + off);
        zs.avail_in = (uInt)hdr.zlib_len;
        zs.next_out = raw_buf;
        zs.avail_out = (uInt)(expected_raw + 1u);
        int zrc = inflate(&zs, Z_FINISH);
        size_t got = (size_t)zs.total_out;
        int leftover = (zs.avail_in != 0u);
        inflateEnd(&zs);
        if (zrc != Z_STREAM_END || got != expected_raw || leftover) {
            free(raw_buf);
            return -18;
        }
    }

    size_t rpos = 0u;
    for (uint16_t i = 0; i < hdr.tile_count; i++) {
        const tr_tile_desc_t *d = &descs[i];
        if (d->tflags == TR_TILE_SOLID) {
            for (int row = 0; row < (int)d->h; row++) {
                uint8_t *dst = dst_rgba + ((size_t)(d->y + row) * (size_t)dst_w + (size_t)d->x) * 4u;
                for (int col = 0; col < (int)d->w; col++) {
                    dst[col * 4 + 0] = d->r;
                    dst[col * 4 + 1] = d->g;
                    dst[col * 4 + 2] = d->b;
                    dst[col * 4 + 3] = 0xFFu;
                }
            }
        } else if (!is_565) {
            size_t row_bytes = (size_t)d->w * 4u;
            for (int row = 0; row < (int)d->h; row++) {
                uint8_t *dst = dst_rgba + ((size_t)(d->y + row) * (size_t)dst_w + (size_t)d->x) * 4u;
                memcpy(dst, raw_buf + rpos, row_bytes);
                rpos += row_bytes;
            }
        } else {
            for (int row = 0; row < (int)d->h; row++) {
                uint8_t *dst = dst_rgba + ((size_t)(d->y + row) * (size_t)dst_w + (size_t)d->x) * 4u;
                for (int col = 0; col < (int)d->w; col++) {
                    uint16_t v = tr_get_le16(raw_buf + rpos);
                    rpos += 2u;
                    uint8_t r5 = (uint8_t)((v >> 11) & 0x1Fu);
                    uint8_t g6 = (uint8_t)((v >> 5) & 0x3Fu);
                    uint8_t b5 = (uint8_t)(v & 0x1Fu);
                    dst[col * 4 + 0] = (uint8_t)((r5 << 3) | (r5 >> 2));
                    dst[col * 4 + 1] = (uint8_t)((g6 << 2) | (g6 >> 4));
                    dst[col * 4 + 2] = (uint8_t)((b5 << 3) | (b5 >> 2));
                    dst[col * 4 + 3] = 0xFFu;
                }
            }
        }
    }

    free(raw_buf);
    return 0;
}

int tr_tile_parse_tack(const uint8_t *data, size_t len, uint32_t *out_seq) {
    if (!data || len != 8u) return -1;
    if (data[0] != 'T' || data[1] != 'A' || data[2] != 'C' || data[3] != 'K') return -1;
    if (out_seq) *out_seq = tr_get_le32(data + 4u);
    return 0;
}
