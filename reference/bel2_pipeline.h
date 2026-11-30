/*
 * BEL2 — Layer 2 (Codecs / Optional Bus Mixer) & Layer 3 (Audio Channel Backend)
 * Reference C99 single-header interface and RT-safe mixer/downmix primitives.
 *
 * Copyright (c) 2026 Jonathan Taylor
 * License: Zlib (see LICENSE)
 *
 * Layering:
 *   Layer 1 (bel2.h / libghostty-vt): Pure protocol framing & validation.
 *   Layer 2 (this header):            Codec vtable, ITU downmix, RT-safe bus mixer.
 *   Layer 3 (host / OS backend):      Thin speaker / mic / voice-duplex channels.
 */

#ifndef BEL2_PIPELINE_H_
#define BEL2_PIPELINE_H_

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "bel2.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifndef BEL2_MIXER_MAX_STREAMS
#define BEL2_MIXER_MAX_STREAMS 16u
#endif

#ifndef BEL2_MIXER_SCRATCH_FRAMES
#define BEL2_MIXER_SCRATCH_FRAMES 1024u
#endif

/* -------------------------------------------------------------------------
 * Layer 2: Codec vtable (implemented by s16le/f32le built-ins or libopus)
 * ------------------------------------------------------------------------- */

typedef struct {
    bel2_format_t format;
    uint32_t sample_rate;
    uint8_t channels;
    bel2_layout_t layout;
    uint32_t bitrate_bps; /* Optional hint for encoders (e.g., 24000 voice, 96000 stereo) */
} bel2_codec_config_t;

typedef struct bel2_codec_ops_s {
    const char *name;
    /* Decode encoded packet (or NULL/0 for PLC) into interleaved f32le PCM.
     * Returns number of decoded frames per channel, or < 0 on error. */
    int (*decode_f32)(void *ctx,
                      const uint8_t *in_bytes,
                      size_t in_len,
                      float *out_f32,
                      size_t max_frames);
    /* Encode interleaved f32le PCM into wire payload bytes.
     * Returns encoded byte count, or < 0 on error. */
    int (*encode_f32)(void *ctx,
                      const float *in_f32,
                      size_t frames,
                      uint8_t *out_bytes,
                      size_t max_bytes);
    void (*destroy)(void *ctx);
} bel2_codec_ops_t;

/* -------------------------------------------------------------------------
 * Layer 2: Channel downmix & ear-safety limiter (RT-safe, zero allocations)
 * ------------------------------------------------------------------------- */

static inline float bel2_clamp_f32(float v, float lo, float hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

/*
 * Soft knee brick-wall limiter (Threat T3 protection).
 * Linear for |x| <= 0.85; smoothly compresses peaks above 0.85 so output
 * strictly stays within (-1.0, +1.0) even under severe multi-stream clipping.
 */
static inline float bel2_soft_limit_f32(float x) {
    const float knee = 0.85f;
    const float head = 0.15f; /* 1.0 - knee */
    float ax = x < 0.0f ? -x : x;
    if (ax <= knee) {
        return x;
    }
    float excess = (ax - knee) / head;
    float compressed = knee + head * tanhf(excess);
    return x < 0.0f ? -compressed : compressed;
}

/*
 * ITU-R BS.775 downmix to stereo interleaved f32le.
 * Supports 1ch (mono), 2ch (stereo), 6ch (5.1: FL,FR,FC,LFE,BL,BR),
 * and 8ch (7.1: FL,FR,FC,LFE,BL,BR,SL,SR). Other layouts fall back to first 2ch.
 */
static inline void bel2_downmix_to_stereo_f32(const float *in_pcm,
                                              uint8_t in_channels,
                                              bel2_layout_t layout,
                                              float *out_stereo,
                                              size_t frames) {
    const float c_gain = 0.70710678f; /* -3 dB center / surround fold-down */
    const float s_gain = 0.70710678f;
    size_t i;

    if (in_channels == 0 || !in_pcm || !out_stereo) {
        return;
    }
    if (in_channels == 1) {
        for (i = 0; i < frames; ++i) {
            float m = in_pcm[i];
            out_stereo[i * 2u]     = m;
            out_stereo[i * 2u + 1u] = m;
        }
        return;
    }
    if (in_channels == 2) {
        memcpy(out_stereo, in_pcm, frames * 2u * sizeof(float));
        return;
    }
    if (in_channels == 6 && layout == BEL2_LAYOUT_5_1) {
        for (i = 0; i < frames; ++i) {
            const float *f = &in_pcm[i * 6u];
            float fl = f[0], fr = f[1], fc = f[2], bl = f[4], br = f[5];
            out_stereo[i * 2u]      = fl + c_gain * fc + s_gain * bl;
            out_stereo[i * 2u + 1u] = fr + c_gain * fc + s_gain * br;
        }
        return;
    }
    if (in_channels == 8 && layout == BEL2_LAYOUT_7_1) {
        for (i = 0; i < frames; ++i) {
            const float *f = &in_pcm[i * 8u];
            float fl = f[0], fr = f[1], fc = f[2];
            float bl = f[4], br = f[5], sl = f[6], sr = f[7];
            out_stereo[i * 2u]      = fl + c_gain * fc + s_gain * (bl + sl);
            out_stereo[i * 2u + 1u] = fr + c_gain * fc + s_gain * (br + sr);
        }
        return;
    }
    for (i = 0; i < frames; ++i) {
        const float *f = &in_pcm[i * (size_t)in_channels];
        out_stereo[i * 2u]      = f[0];
        out_stereo[i * 2u + 1u] = f[1];
    }
}

/* -------------------------------------------------------------------------
 * Layer 2 (Optional): Lock-free RT-safe stereo bus mixer (~80 LOC)
 * Hosts with native mixer graphs (AVAudioEngine, WebAudio) may bypass this.
 * ------------------------------------------------------------------------- */

/* Pull callback supplied by each Layer 2 stream (Opus jitter buf, SHM, or SFX).
 * Must write up to `frames` stereo interleaved f32 samples and return frames written. */
typedef size_t (*bel2_stream_pull_f32_fn)(void *userdata,
                                          float *out_stereo_f32,
                                          size_t frames);

typedef struct {
    bool active;
    bool muted;
    uint32_t stream_id;
    float gain; /* Clamped [0.0, 1.0] */
    float pan;  /* Clamped [-1.0, 1.0] */
    bel2_stream_pull_f32_fn pull;
    void *userdata;
} bel2_mixer_slot_t;

typedef struct {
    bel2_mixer_slot_t slots[BEL2_MIXER_MAX_STREAMS];
    float master_gain; /* Per-pane or per-app gain [0.0, 1.0] */
    bool master_muted;
    bool enable_limiter;
} bel2_mixer_t;

static inline void bel2_mixer_init(bel2_mixer_t *m) {
    memset(m, 0, sizeof(*m));
    m->master_gain = 1.0f;
    m->master_muted = false;
    m->enable_limiter = true;
}

static inline int bel2_mixer_attach(bel2_mixer_t *m,
                                    uint32_t stream_id,
                                    bel2_stream_pull_f32_fn pull,
                                    void *userdata,
                                    float gain,
                                    float pan) {
    size_t i;
    if (!m || !pull) return -1;
    for (i = 0; i < BEL2_MIXER_MAX_STREAMS; ++i) {
        if (!m->slots[i].active) {
            m->slots[i].stream_id = stream_id;
            m->slots[i].pull = pull;
            m->slots[i].userdata = userdata;
            m->slots[i].gain = bel2_clamp_f32(gain, 0.0f, 1.0f);
            m->slots[i].pan = bel2_clamp_f32(pan, -1.0f, 1.0f);
            m->slots[i].muted = false;
            m->slots[i].active = true;
            return (int)i;
        }
    }
    return -1;
}

static inline void bel2_mixer_detach(bel2_mixer_t *m, uint32_t stream_id) {
    size_t i;
    if (!m) return;
    for (i = 0; i < BEL2_MIXER_MAX_STREAMS; ++i) {
        if (m->slots[i].active && m->slots[i].stream_id == stream_id) {
            m->slots[i].active = false;
            m->slots[i].pull = NULL;
            m->slots[i].userdata = NULL;
        }
    }
}

/*
 * Render `frames` of interleaved stereo f32le output into `out_stereo`.
 * Zero allocations; safe to call directly from CoreAudio / PipeWire / WASAPI RT callbacks.
 */
static inline void bel2_mixer_render_f32(bel2_mixer_t *m,
                                         float *out_stereo,
                                         size_t frames) {
    float scratch[BEL2_MIXER_SCRATCH_FRAMES * 2u];
    size_t offset = 0;

    if (!out_stereo || frames == 0) return;
    memset(out_stereo, 0, frames * 2u * sizeof(float));
    if (!m || m->master_muted || m->master_gain <= 0.0f) {
        return;
    }

    float master = bel2_clamp_f32(m->master_gain, 0.0f, 1.0f);

    while (offset < frames) {
        size_t chunk = frames - offset;
        if (chunk > BEL2_MIXER_SCRATCH_FRAMES) {
            chunk = BEL2_MIXER_SCRATCH_FRAMES;
        }
        float *dst = &out_stereo[offset * 2u];

        for (size_t s = 0; s < BEL2_MIXER_MAX_STREAMS; ++s) {
            bel2_mixer_slot_t *slot = &m->slots[s];
            if (!slot->active || slot->muted || !slot->pull) continue;

            float g = bel2_clamp_f32(slot->gain, 0.0f, 1.0f);
            if (g <= 0.0f) continue;

            size_t got = slot->pull(slot->userdata, scratch, chunk);
            if (got > chunk) got = chunk;

            /* Constant-power-like linear stereo balance from pan [-1, +1] */
            float pan = bel2_clamp_f32(slot->pan, -1.0f, 1.0f);
            float gl = g * (pan > 0.0f ? (1.0f - pan) : 1.0f);
            float gr = g * (pan < 0.0f ? (1.0f + pan) : 1.0f);

            for (size_t f = 0; f < got; ++f) {
                dst[f * 2u]      += scratch[f * 2u]      * gl;
                dst[f * 2u + 1u] += scratch[f * 2u + 1u] * gr;
            }
        }

        for (size_t i = 0; i < chunk * 2u; ++i) {
            float sample = dst[i] * master;
            dst[i] = m->enable_limiter ? bel2_soft_limit_f32(sample) : sample;
        }
        offset += chunk;
    }
}

/* -------------------------------------------------------------------------
 * Layer 3: Thin OS / Host Audio Channel Backend Vtable
 * ------------------------------------------------------------------------- */

typedef enum {
    BEL2_CHANNEL_OUTPUT       = 0, /* Speaker / headphones only */
    BEL2_CHANNEL_INPUT        = 1, /* Microphone capture only */
    BEL2_CHANNEL_VOICE_DUPLEX = 2  /* Full-duplex with OS VoiceProcessingIO / AEC */
} bel2_audio_channel_kind_t;

typedef struct {
    bel2_audio_channel_kind_t kind;
    uint32_t sample_rate; /* Desired device rate (e.g. 48000) */
    uint8_t out_channels; /* e.g. 2 (stereo) or 6/8 (hardware surround) */
    uint8_t in_channels;  /* e.g. 1 (mono mic) */
    bool enable_aec;
    bool enable_ns;
    bool enable_agc;
} bel2_channel_spec_t;

typedef void (*bel2_output_pull_fn)(void *userdata,
                                    float *out_f32,
                                    size_t frames,
                                    uint8_t channels);

typedef void (*bel2_input_push_fn)(void *userdata,
                                   const float *in_f32,
                                   size_t frames,
                                   uint8_t channels,
                                   uint64_t capture_pts_us);

typedef struct bel2_audio_backend_s {
    const char *name; /* e.g. "coreaudio-vpio", "pipewire", "wasapi", "webaudio" */
    /* Open a hardware channel (speaker, mic, or voice-duplex). Returns opaque handle or NULL. */
    void *(*open_channel)(void *backend_ctx,
                          const bel2_channel_spec_t *spec,
                          bel2_output_pull_fn on_output,
                          bel2_input_push_fn on_input,
                          void *cb_userdata);
    void (*close_channel)(void *backend_ctx, void *channel_handle);
    /* Query current hardware output latency in microseconds (for a=k lip-sync). */
    uint64_t (*output_latency_us)(void *backend_ctx, void *channel_handle);
} bel2_audio_backend_t;

#ifdef __cplusplus
}
#endif

#endif /* BEL2_PIPELINE_H_ */
