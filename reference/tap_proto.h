/*
 * tap_proto.h — Single-header C99 reference encoder/decoder & SHM ring header
 * for Terminal Audio Protocol (ESC _ A ... ESC \), v0.1-draft.
 *
 * Zlib License (c) 2026 Jonathan Taylor
 */
#ifndef TAP_PROTO_H_
#define TAP_PROTO_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define TAP_PROTO_VERSION 1u
#define TAP_SHM_MAGIC     0x54415031u /* "TAP1" */
#define TAP_MAX_B64_CHUNK 4096u

typedef enum {
    TAP_FMT_S16LE = 1,
    TAP_FMT_F32LE = 2,
    TAP_FMT_OPUS  = 3
} tap_format_t;

typedef enum {
    TAP_DIR_OUT    = 1,
    TAP_DIR_IN     = 2,
    TAP_DIR_DUPLEX = 3
} tap_direction_t;

typedef enum {
    TAP_LAYOUT_DEFAULT  = 0,
    TAP_LAYOUT_MONO     = 1,
    TAP_LAYOUT_STEREO   = 2,
    TAP_LAYOUT_QUAD     = 3,
    TAP_LAYOUT_5_1      = 4,
    TAP_LAYOUT_7_1      = 5,
    TAP_LAYOUT_FOA      = 6,
    TAP_LAYOUT_DISCRETE = 7
} tap_layout_t;

/* 3 x 64-byte cache-line-aligned lock-free SPSC SHM ring header (Section 8.1) */
typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t format;
    uint32_t sample_rate;
    uint32_t channels;
    uint32_t ring_bytes;
    uint32_t flags;
    uint32_t channel_layout;
    uint64_t pad0[4];

    uint64_t write_pos;
    uint64_t write_pts_us;
    uint64_t pad1[6];

    uint64_t read_pos;
    uint64_t played_pts_us;
    uint32_t underruns;
    uint32_t overruns;
    uint64_t pad2[5];
} tap_shm_header_t;

static inline size_t tap_b64_encoded_len(size_t raw_len)
{
    return ((raw_len + 2u) / 3u) * 4u;
}

static inline size_t tap_b64_encode(const uint8_t *src, size_t len, char *dst, size_t cap)
{
    static const char tbl[65] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    const size_t need = tap_b64_encoded_len(len);
    size_t i = 0, o = 0;
    if (!dst || cap < need + 1u) {
        return 0;
    }
    while (i + 3u <= len) {
        const uint32_t v = ((uint32_t)src[i] << 16) | ((uint32_t)src[i + 1u] << 8) | src[i + 2u];
        dst[o++] = tbl[(v >> 18) & 0x3Fu];
        dst[o++] = tbl[(v >> 12) & 0x3Fu];
        dst[o++] = tbl[(v >> 6) & 0x3Fu];
        dst[o++] = tbl[v & 0x3Fu];
        i += 3u;
    }
    if (i < len) {
        uint32_t v = (uint32_t)src[i] << 16;
        if (i + 1u < len) {
            v |= (uint32_t)src[i + 1u] << 8;
        }
        dst[o++] = tbl[(v >> 18) & 0x3Fu];
        dst[o++] = tbl[(v >> 12) & 0x3Fu];
        dst[o++] = (i + 1u < len) ? tbl[(v >> 6) & 0x3Fu] : '=';
        dst[o++] = '=';
    }
    dst[o] = '\0';
    return o;
}

static inline int tap_format_probe(char *out, size_t cap, uint32_t id)
{
    return snprintf(out, cap, "\033_Aa=q,i=%u\033\\\033[c", (unsigned)id);
}

static inline const char *tap_layout_name(tap_layout_t layout)
{
    switch (layout) {
    case TAP_LAYOUT_MONO:     return "mono";
    case TAP_LAYOUT_STEREO:   return "stereo";
    case TAP_LAYOUT_QUAD:     return "quad";
    case TAP_LAYOUT_5_1:      return "5.1";
    case TAP_LAYOUT_7_1:      return "7.1";
    case TAP_LAYOUT_FOA:      return "foa";
    case TAP_LAYOUT_DISCRETE: return "discrete";
    default:                  return NULL;
    }
}

static inline int tap_format_open_ex(char *out, size_t cap,
                                     uint32_t id, tap_direction_t dir, tap_format_t fmt,
                                     uint32_t sample_rate, uint32_t channels,
                                     tap_layout_t layout, uint32_t latency_ms)
{
    const char *ds = (dir == TAP_DIR_IN) ? "in" : (dir == TAP_DIR_DUPLEX ? "duplex" : "out");
    const char *fs = (fmt == TAP_FMT_OPUS) ? "opus" : (fmt == TAP_FMT_F32LE ? "f32le" : "s16le");
    const char *ys = tap_layout_name(layout);
    if (ys) {
        return snprintf(out, cap, "\033_Aa=o,i=%u,d=%s,f=%s,r=%u,c=%u,y=%s,l=%u\033\\",
                        (unsigned)id, ds, fs, (unsigned)sample_rate,
                        (unsigned)channels, ys, (unsigned)latency_ms);
    }
    return snprintf(out, cap, "\033_Aa=o,i=%u,d=%s,f=%s,r=%u,c=%u,l=%u\033\\",
                    (unsigned)id, ds, fs, (unsigned)sample_rate,
                    (unsigned)channels, (unsigned)latency_ms);
}

static inline int tap_format_open(char *out, size_t cap,
                                  uint32_t id, tap_direction_t dir, tap_format_t fmt,
                                  uint32_t sample_rate, uint32_t channels, uint32_t latency_ms)
{
    return tap_format_open_ex(out, cap, id, dir, fmt, sample_rate, channels, TAP_LAYOUT_DEFAULT, latency_ms);
}

static inline int tap_format_write_frame(char *out, size_t cap,
                                         uint32_t id, uint32_t seq, uint64_t pts_us,
                                         const uint8_t *payload, size_t payload_len,
                                         bool quiet)
{
    int hlen = snprintf(out, cap, "\033_Aa=w,i=%u,n=%u,T=%llu%s;",
                        (unsigned)id, (unsigned)seq, (unsigned long long)pts_us,
                        quiet ? ",q=2" : "");
    if (hlen <= 0 || (size_t)hlen >= cap) {
        return -1;
    }
    const size_t b64_need = tap_b64_encoded_len(payload_len);
    if ((size_t)hlen + b64_need + 3u > cap) {
        return -1;
    }
    const size_t enc = tap_b64_encode(payload, payload_len, out + hlen, cap - (size_t)hlen);
    if (enc != b64_need) {
        return -1;
    }
    out[(size_t)hlen + enc] = '\033';
    out[(size_t)hlen + enc + 1u] = '\\';
    out[(size_t)hlen + enc + 2u] = '\0';
    return (int)((size_t)hlen + enc + 2u);
}

static inline int tap_format_flush(char *out, size_t cap, uint32_t id)
{
    return snprintf(out, cap, "\033_Aa=x,i=%u,q=2\033\\", (unsigned)id);
}

static inline int tap_format_close(char *out, size_t cap, uint32_t id)
{
    return snprintf(out, cap, "\033_Aa=c,i=%u,q=2\033\\", (unsigned)id);
}

static inline int tap_format_credits(char *out, size_t cap, uint32_t id, uint32_t add_frames)
{
    return snprintf(out, cap, "\033_Aa=b,i=%u,W=%u,q=2\033\\", (unsigned)id, (unsigned)add_frames);
}

static inline int tap_format_subtitle(char *out, size_t cap,
                                      uint32_t id, uint32_t cue_id,
                                      uint64_t pts_us, uint32_t dur_ms,
                                      bool is_final, const char *lang,
                                      const char *utf8_text, bool quiet)
{
    int hlen;
    if (lang && lang[0]) {
        hlen = snprintf(out, cap, "\033_Aa=s,i=%u,n=%u,T=%llu,D=%u,F=%d,l=%s%s",
                        (unsigned)id, (unsigned)cue_id, (unsigned long long)pts_us,
                        (unsigned)dur_ms, is_final ? 1 : 0, lang,
                        quiet ? ",q=2" : "");
    } else {
        hlen = snprintf(out, cap, "\033_Aa=s,i=%u,n=%u,T=%llu,D=%u,F=%d%s",
                        (unsigned)id, (unsigned)cue_id, (unsigned long long)pts_us,
                        (unsigned)dur_ms, is_final ? 1 : 0,
                        quiet ? ",q=2" : "");
    }
    if (hlen <= 0 || (size_t)hlen >= cap) {
        return -1;
    }
    const size_t tlen = (utf8_text && utf8_text[0]) ? strlen(utf8_text) : 0u;
    if (tlen == 0u) {
        if ((size_t)hlen + 3u > cap) {
            return -1;
        }
        out[hlen] = '\033';
        out[hlen + 1] = '\\';
        out[hlen + 2] = '\0';
        return hlen + 2;
    }
    const size_t b64_need = tap_b64_encoded_len(tlen);
    if ((size_t)hlen + 1u + b64_need + 3u > cap) {
        return -1;
    }
    out[hlen] = ';';
    const size_t enc = tap_b64_encode((const uint8_t *)utf8_text, tlen,
                                      out + hlen + 1, cap - (size_t)(hlen + 1));
    if (enc != b64_need) {
        return -1;
    }
    out[(size_t)hlen + 1u + enc] = '\033';
    out[(size_t)hlen + 1u + enc + 1u] = '\\';
    out[(size_t)hlen + 1u + enc + 2u] = '\0';
    return (int)((size_t)hlen + 1u + enc + 2u);
}

static inline bool tap_is_tap_apc(const uint8_t *buf, size_t len)
{
    return len >= 5u && buf[0] == 0x1Bu && buf[1] == '_' && buf[2] == 'A' &&
           buf[len - 2u] == 0x1Bu && buf[len - 1u] == '\\';
}

#endif /* TAP_PROTO_H_ */
