/*
 * bel2-play — Native BEL2 (ESC _ A) streaming audio player & PCM pipe sink.
 * Statically links libopus for 20ms 48kHz stereo Opus streaming (~12 KB/s over SSH),
 * plus inline s16le (t=d) and local zero-copy POSIX SHM SPSC ring (t=s).
 *
 * Works with:
 *   - Any local file or radio URL via ffmpeg:  bel2-play --radio
 *   - Piped 48kHz stereo s16le stdin:          mpv --ao=pcm ... | bel2-play
 *   - mpd audio_output { type "pipe" command "bel2-play --opus --no-captions" }
 */
#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <opus/opus.h>
#include <opus/opus_multistream.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "bel2.h"

#define SAMPLE_RATE   48000
#define CHANNELS      2
#define FRAME_SAMPLES 960   /* 20ms @ 48kHz */
#define FRAME_BYTES   (FRAME_SAMPLES * CHANNELS * 2) /* s16le stereo */
#define SHM_RING_SIZE (65536 * 4) /* 256 KB ring (~1.36s @ 48kHz stereo s16le) */

static volatile sig_atomic_t g_stop = 0;

static void on_sig(int sig) {
    (void)sig;
    g_stop = 1;
}

static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)(ts.tv_nsec / 1000ULL);
}

/* 512-point radix-2 Hann-windowed FFT -> 16 logarithmic EQ bands (0..99). */
#define EQ_FFT_N 512
#define EQ_BANDS 16

static void compute_eq16(const float *mono512, int out_bands[EQ_BANDS]) {
    static bool init = false;
    static float hann[EQ_FFT_N];
    static float cos_tbl[EQ_FFT_N / 2];
    static float sin_tbl[EQ_FFT_N / 2];
    if (!init) {
        for (int i = 0; i < EQ_FFT_N; i++) {
            hann[i] = 0.5f * (1.0f - cosf((2.0f * (float)M_PI * (float)i) / (float)(EQ_FFT_N - 1)));
        }
        for (int i = 0; i < EQ_FFT_N / 2; i++) {
            float a = -2.0f * (float)M_PI * (float)i / (float)EQ_FFT_N;
            cos_tbl[i] = cosf(a);
            sin_tbl[i] = sinf(a);
        }
        init = true;
    }

    float re[EQ_FFT_N];
    float im[EQ_FFT_N];
    for (int i = 0; i < EQ_FFT_N; i++) {
        int j = 0, x = i;
        for (int b = 0; b < 9; b++) {
            j = (j << 1) | (x & 1);
            x >>= 1;
        }
        re[j] = mono512[i] * hann[i];
        im[j] = 0.0f;
    }

    for (int len = 2; len <= EQ_FFT_N; len <<= 1) {
        int half = len >> 1;
        int step = EQ_FFT_N / len;
        for (int i = 0; i < EQ_FFT_N; i += len) {
            for (int k = 0; k < half; k++) {
                float wr = cos_tbl[k * step];
                float wi = sin_tbl[k * step];
                int u = i + k;
                int v = u + half;
                float tr = wr * re[v] - wi * im[v];
                float ti = wr * im[v] + wi * re[v];
                re[v] = re[u] - tr;
                im[v] = im[u] - ti;
                re[u] += tr;
                im[u] += ti;
            }
        }
    }

    static const int edges[EQ_BANDS + 1] = {
        1, 2, 3, 4, 6, 9, 13, 19, 27, 38, 53, 73, 98, 130, 170, 210, 250
    };
    for (int b = 0; b < EQ_BANDS; b++) {
        int lo = edges[b];
        int hi = edges[b + 1];
        float sum = 0.0f;
        int cnt = 0;
        for (int k = lo; k < hi && k < EQ_FFT_N / 2; k++) {
            float mag = sqrtf(re[k] * re[k] + im[k] * im[k]) / (float)(EQ_FFT_N / 2);
            sum += mag * mag;
            cnt++;
        }
        float rms = (cnt > 0) ? sqrtf(sum / (float)cnt) : 0.0f;
        float tilt = 1.0f + 0.18f * (float)b;
        float db = (rms > 1e-6f) ? (20.0f * log10f(rms * tilt)) : -60.0f;
        float norm = (db + 56.0f) / 52.0f;
        if (norm < 0.0f) norm = 0.0f;
        if (norm > 1.0f) norm = 1.0f;
        out_bands[b] = (int)lroundf(norm * 99.0f);
    }
}

static void write_all_stdout(const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(STDOUT_FILENO, p + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        off += (size_t)n;
    }
}

static bool read_exact(FILE *fp, uint8_t *buf, size_t len) {
    size_t got = 0;
    while (got < len && !g_stop) {
        size_t n = fread(buf + got, 1, len - got, fp);
        if (n == 0) {
            if (feof(fp) || ferror(fp)) return false;
        }
        got += n;
    }
    return got == len;
}

static void send_caption(uint32_t stream_id, const char *text, uint32_t dur_ms) {
    char out[1024];
    int n = bel2_format_subtitle(out, sizeof(out), stream_id, 1, 0, dur_ms, true, "en", text, true);
    if (n > 0) write_all_stdout(out, (size_t)n);
}

static void usage(void) {
    fprintf(stderr,
        "Usage: bel2-play [options] [file-or-url ...]\n"
        "Options:\n"
        "  --opus             Stream 20ms Opus over BEL2 t=d (default, ~12 KB/s over SSH)\n"
        "  --pcm              Stream raw s16le over BEL2 t=d\n"
        "  --shm              Stream zero-copy PCM over local POSIX SHM t=s\n"
        "  --hires[=rate]     Zero-compression hi-res SHM t=s (88200|96000|176400|192000|352800|384000, default 192000)\n"
        "  --rate <Hz>        Output sample rate (48000|88200|96000|176400|192000|352800|384000)\n"
        "  --fmt <fmt>        Sample format: opus | s16le | s24le | f32le (default f32le for --hires)\n"
        "  --dsd-out <mode>   DSD output mode: pcm (DSD->PCM conversion) | dop (native DoP v1.1 176.4kHz)\n"
        "  --radio[=station]  Play live SomaFM radio (groovesalad|defcon|drone|lush)\n"
        "  --radio-all        Queue all 4 SomaFM stations as a skippable playlist\n"
        "  --playlist <file>  Load .m3u8/.m3u/.txt playlist (also auto-detected by extension)\n"
        "  --shuffle          Shuffle playlist order on start\n"
        "  --loop             Repeat current track (toggle live with 'l')\n"
        "  --51               Stream 5.1 surround via 6ch Opus Multistream (256 kbps)\n"
        "  --71               Stream 7.1 surround via 8ch Opus Multistream (320 kbps)\n"
        "  --51-test          Play rotating 6-channel 5.1 Spatial Audio speaker test (AirPods Max)\n"
        "  --orbit-test       Play 3D spatial audio object orbiting 360 deg around your head\n"
        "  --pos X,Y,Z        Position mono/stereo stream at 3D coordinates (meters, e.g. -1.5,0,-1)\n"
        "  --yt <url>         Add YouTube URL (YouTube URLs are also auto-detected)\n"
        "  --mic-loopback     Interactive BEL2 Phase 2 full-duplex mic test (Opus + AEC + VU meter)\n"
        "  --bitrate <bps>    Opus bitrate in bps (default: 96000)\n"
        "  --gain <0.0..1.0>  Initial stream gain (default: 0.9)\n"
        "  --title <text>     Caption title override\n"
        "  --no-captions      Disable live BEL2 a=s captions\n"
        "  -v, --debug        Print stream metadata on start and per-channel RMS/rate stats every 5s\n"
        "  --meter-ms <ms>    Emit compact [bel2-meter] RMS lines every N ms (20..5000, e.g. 20 = 50 Hz)\n"
        "  --eq <B,M,T>       3-band EQ in dB (-12..+12) via ffmpeg (e.g. --eq 4,0,3)\n"
        "  --dsd-mode fast|hq SACD/DSD converter mode: fast (8-bit LUT+CIC) or hq (64-tap linear FIR)\n"
        "  --sacd-area st|mc  SACD .iso area: stereo (st) or multichannel 5.1 (mc)\n"
        "  --sacd-track <N>   Play specific 1-indexed track from SACD .iso (0 = whole disc)\n"
        "  --ch-mask <hex>    Initial channel enable bitmask (default: 3ff = ch 1..10 all on)\n"
        "  --ctrl-stdin       Read live 1..9,0 channel-toggle keys from piped stdin\n"
        "  --seconds <N>      Stop automatically after N seconds per track\n"
        "  --id <N>           BEL2 stream ID (default: 77)\n"
        "  -h, --help         Show this help\n"
        "\n"
        "Interactive keys (when stdin is a TTY):\n"
        "  Space/p: pause/resume | n/Right: next | b/Left: prev | r: restart | 1-0: toggle ch 1-10\n"
        "  s: shuffle | l: repeat-one | +/-: vol | m: mute | v: debug | q: quit\n"
    );
}

static int run_mic_loopback(uint32_t stream_id, float gain, bool captions) {
    struct termios orig_tio, raw_tio;
    bool has_tio = (tcgetattr(STDIN_FILENO, &orig_tio) == 0);
    if (has_tio) {
        raw_tio = orig_tio;
        raw_tio.c_lflag &= (tcflag_t)~(ICANON | ECHO);
        raw_tio.c_cc[VMIN] = 1;
        raw_tio.c_cc[VTIME] = 0;
        tcsetattr(STDIN_FILENO, TCSANOW, &raw_tio);
    }

    char open_seq[256];
    int olen = snprintf(open_seq, sizeof(open_seq),
        "\033_Aa=o,i=%u,d=duplex,f=opus,r=48000,c=1,l=30,g=%.2f,E=aec+ns+vad,W=16,F=20\033\\",
        (unsigned)stream_id, gain);
    write_all_stdout(open_seq, (size_t)olen);
    if (captions) {
        send_caption(stream_id, "BEL2 Mic Loopback: approve mic prompt (Ctrl+C to stop)", 5000);
    }

    char apc[8192];
    size_t apc_len = 0;
    int state = 0; /* 0=idle, 1=saw ESC, 2=in APC, 3=saw ESC in APC */
    uint32_t frames = 0;
    uint32_t credits_used = 0;
    uint64_t last_cap_t = 0;

    while (!g_stop) {
        uint8_t b = 0;
        ssize_t n = read(STDIN_FILENO, &b, 1);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            break;
        }
        if (b == 0x03) { /* Ctrl+C in raw mode */
            g_stop = 1;
            break;
        }
        if (state == 0) {
            if (b == 0x1B) state = 1;
        } else if (state == 1) {
            if (b == '_') { state = 2; apc_len = 0; }
            else state = 0;
        } else if (state == 2) {
            if (b == 0x1B) {
                state = 3;
            } else if (apc_len + 1 < sizeof(apc)) {
                apc[apc_len++] = (char)b;
            }
        } else if (state == 3) {
            if (b == '\\') {
                apc[apc_len] = '\0';
                state = 0;
                if (apc[0] == 'A') {
                    char *semi = strchr(apc + 1, ';');
                    if (semi && strstr(apc + 1, "a=r") != NULL) {
                        const char *b64 = semi + 1;
                        frames++;
                        credits_used++;
                        char wbuf[8192];
                        int wl = snprintf(wbuf, sizeof(wbuf),
                            "\033_Aa=w,i=%u,n=%u,T=%llu,q=2;%s\033\\",
                            (unsigned)stream_id, (unsigned)frames,
                            (unsigned long long)frames * 20000ULL, b64);
                        if (wl > 0 && (size_t)wl < sizeof(wbuf)) {
                            write_all_stdout(wbuf, (size_t)wl);
                        }
                        if (credits_used >= 8) {
                            char cbuf[64];
                            int cl = bel2_format_credits(cbuf, sizeof(cbuf), stream_id, credits_used);
                            if (cl > 0) write_all_stdout(cbuf, (size_t)cl);
                            credits_used = 0;
                        }
                        uint64_t tnow = now_us();
                        if (captions && (tnow - last_cap_t >= 150000ULL)) {
                            last_cap_t = tnow;
                            int level = 0, vad = 0;
                            char *lp = strstr(apc + 1, "L=");
                            if (lp) level = atoi(lp + 2);
                            char *vp = strstr(apc + 1, "V=");
                            if (vp) vad = atoi(vp + 2);
                            int bars = level / 10;
                            if (bars < 0) bars = 0;
                            if (bars > 10) bars = 10;
                            char vu[16];
                            for (int bi = 0; bi < 10; bi++) vu[bi] = (bi < bars) ? '#' : '.';
                            vu[10] = '\0';
                            char cap[160];
                            snprintf(cap, sizeof(cap), "MIC [%s] %s | Opus 48kHz AEC | frames=%u",
                                vu, vad ? "SPEECH" : "quiet ", (unsigned)frames);
                            send_caption(stream_id, cap, 2000);
                        }
                    } else if (semi && strstr(semi + 1, "EPERM") != NULL) {
                        if (captions) send_caption(stream_id, "BEL2 Mic denied or disabled", 3000);
                        break;
                    }
                }
            } else {
                state = 0;
            }
        }
    }

    write_all_stdout("\033\\", 2);
    char end_seq[128];
    int fl = bel2_format_flush(end_seq, sizeof(end_seq), stream_id);
    if (fl > 0) write_all_stdout(end_seq, (size_t)fl);
    int cl = bel2_format_close(end_seq, sizeof(end_seq), stream_id);
    if (cl > 0) write_all_stdout(end_seq, (size_t)cl);
    if (has_tio) tcsetattr(STDIN_FILENO, TCSANOW, &orig_tio);
    return 0;
}

static int run_51_spatial_test(uint32_t stream_id, float gain, bool captions) {
    int err = 0;
    unsigned char mapping[6] = {0, 4, 1, 2, 3, 5}; /* RFC 7845 5.1: FL, FC, FR, BL, BR, LFE */
    OpusMSEncoder *enc = opus_multistream_encoder_create(SAMPLE_RATE, 6, 4, 2, mapping, OPUS_APPLICATION_AUDIO, &err);
    if (err != OPUS_OK || !enc) {
        fprintf(stderr, "opus_multistream_encoder_create failed: %d\n", err);
        return 1;
    }
    opus_multistream_encoder_ctl(enc, OPUS_SET_BITRATE(256000));

    char open_seq[256];
    int olen = snprintf(open_seq, sizeof(open_seq),
        "\033_Aa=o,i=%u,d=out,f=opus,r=48000,c=6,y=5.1,l=60,g=%.2f,t=d,q=2\033\\",
        (unsigned)stream_id, gain);
    write_all_stdout(open_seq, (size_t)olen);

    const char *names[6] = {
        "Front Left (FL)", "Front Center (FC)", "Front Right (FR)",
        "Back Right (BR)", "Back Left (BL)", "Subwoofer (LFE)"
    };
    const int chan_order[6] = {0, 1, 2, 4, 3, 5};
    const double freqs[6] = {329.63, 392.00, 440.00, 523.25, 493.88, 75.0};

    float pcm[FRAME_SAMPLES * 6];
    uint8_t pkt[4000];
    char wire[16384];
    uint32_t seq = 0;
    uint64_t start_t = now_us();

    for (int step = 0; step < 6 && !g_stop; step++) {
        int ch = chan_order[step];
        double f0 = freqs[step];
        if (captions) {
            char cap[160];
            snprintf(cap, sizeof(cap), "5.1 Spatial Audio Test (%d/6): %s", step + 1, names[step]);
            send_caption(stream_id, cap, 2200);
        }
        /* 1.8 seconds per speaker (90 x 20ms frames) */
        for (int fr = 0; fr < 90 && !g_stop; fr++) {
            memset(pcm, 0, sizeof(pcm));
            for (int s = 0; s < FRAME_SAMPLES; s++) {
                double t = (double)(fr * FRAME_SAMPLES + s) / (double)SAMPLE_RATE;
                double env = 1.0;
                if (fr < 3) env = (double)(fr * FRAME_SAMPLES + s) / (3.0 * FRAME_SAMPLES);
                if (fr > 85) env = (double)((90 - fr) * FRAME_SAMPLES - s) / (5.0 * FRAME_SAMPLES);
                if (env < 0.0) env = 0.0;
                double sig = (sin(2.0 * M_PI * f0 * t) + 0.35 * sin(2.0 * M_PI * f0 * 1.5 * t)) * 0.38 * env;
                pcm[s * 6 + ch] = (float)sig;
            }
            seq++;
            int nb = opus_multistream_encode_float(enc, pcm, FRAME_SAMPLES, pkt, (opus_int32)sizeof(pkt));
            if (nb > 0) {
                int wl = bel2_format_write_frame(wire, sizeof(wire), stream_id, seq, (uint64_t)(seq - 1) * 20000ULL, pkt, (size_t)nb, true);
                if (wl > 0) write_all_stdout(wire, (size_t)wl);
            }
            uint64_t target_t = start_t + (seq > 3 ? (uint64_t)(seq - 3) * 20000ULL : 0ULL);
            uint64_t cur_t = now_us();
            if (target_t > cur_t) usleep((useconds_t)(target_t - cur_t));
        }
    }

    write_all_stdout("\033\\", 2);
    char end_seq[128];
    int fl = bel2_format_flush(end_seq, sizeof(end_seq), stream_id);
    if (fl > 0) write_all_stdout(end_seq, (size_t)fl);
    int cl = bel2_format_close(end_seq, sizeof(end_seq), stream_id);
    if (cl > 0) write_all_stdout(end_seq, (size_t)cl);
    opus_multistream_encoder_destroy(enc);
    return 0;
}

static int run_orbit_3d_test(uint32_t stream_id, float gain, bool captions) {
    int err = 0;
    OpusEncoder *enc = opus_encoder_create(SAMPLE_RATE, 1, OPUS_APPLICATION_AUDIO, &err);
    if (err != OPUS_OK || !enc) return 1;
    opus_encoder_ctl(enc, OPUS_SET_BITRATE(64000));

    char open_seq[256];
    int olen = snprintf(open_seq, sizeof(open_seq),
        "\033_Aa=o,i=%u,d=out,f=opus,r=48000,c=1,l=40,g=%.2f,X=0.00,Y=0.00,Z=-2.00,t=d,q=2\033\\",
        (unsigned)stream_id, gain);
    write_all_stdout(open_seq, (size_t)olen);

    float pcm[FRAME_SAMPLES];
    uint8_t pkt[2000];
    char wire[8192];
    uint32_t seq = 0;
    uint64_t start_t = now_us();
    uint64_t last_cap_t = 0;

    /* 12 seconds = 2 full 360-degree orbits around the listener's head (600 x 20ms frames) */
    for (int fr = 0; fr < 600 && !g_stop; fr++) {
        double t_sec = (double)fr * 0.02;
        double ang = (t_sec / 6.0) * 2.0 * M_PI; /* 6s per revolution */
        double px = sin(ang) * 2.0;
        double pz = -cos(ang) * 2.0;
        double py = sin(ang * 2.0) * 0.5;

        /* Update 3D position via a=p every 2 frames (25 Hz) */
        if ((fr % 2) == 0) {
            char pos_seq[160];
            int pl = snprintf(pos_seq, sizeof(pos_seq),
                "\033_Aa=p,i=%u,X=%.2f,Y=%.2f,Z=%.2f,q=2\033\\",
                (unsigned)stream_id, px, py, pz);
            write_all_stdout(pos_seq, (size_t)pl);
        }

        /* Warm bluesy A7 chord (A3 + C#4 + E4 + G4) */
        for (int s = 0; s < FRAME_SAMPLES; s++) {
            double t = (double)(fr * FRAME_SAMPLES + s) / (double)SAMPLE_RATE;
            double v = 0.25 * sin(2.0 * M_PI * 220.0 * t)
                     + 0.18 * sin(2.0 * M_PI * 277.18 * t)
                     + 0.18 * sin(2.0 * M_PI * 329.63 * t)
                     + 0.14 * sin(2.0 * M_PI * 392.00 * t);
            pcm[s] = (float)(v * (0.75 + 0.25 * sin(2.0 * M_PI * 3.0 * t)));
        }
        seq++;
        int nb = opus_encode_float(enc, pcm, FRAME_SAMPLES, pkt, (opus_int32)sizeof(pkt));
        if (nb > 0) {
            int wl = bel2_format_write_frame(wire, sizeof(wire), stream_id, seq, (uint64_t)(seq - 1) * 20000ULL, pkt, (size_t)nb, true);
            if (wl > 0) write_all_stdout(wire, (size_t)wl);
        }
        uint64_t cur_t = now_us();
        if (captions && (cur_t - last_cap_t >= 200000ULL)) {
            last_cap_t = cur_t;
            int deg = ((int)round(ang * 180.0 / M_PI)) % 360;
            char cap[160];
            snprintf(cap, sizeof(cap), "3D Orbit Spatial Test | angle=%3d deg | pos=(%.1f, %.1f, %.1f)", deg, px, py, pz);
            send_caption(stream_id, cap, 1200);
        }
        uint64_t target_t = start_t + (seq > 3 ? (uint64_t)(seq - 3) * 20000ULL : 0ULL);
        if (target_t > cur_t) usleep((useconds_t)(target_t - cur_t));
    }

    write_all_stdout("\033\\", 2);
    char end_seq[128];
    int fl = bel2_format_flush(end_seq, sizeof(end_seq), stream_id);
    if (fl > 0) write_all_stdout(end_seq, (size_t)fl);
    int cl = bel2_format_close(end_seq, sizeof(end_seq), stream_id);
    if (cl > 0) write_all_stdout(end_seq, (size_t)cl);
    opus_encoder_destroy(enc);
    return 0;
}

enum {
    PLAY_EOF = 0,
    PLAY_NEXT = 1,
    PLAY_PREV = 2,
    PLAY_RESTART = 3,
    PLAY_QUIT = 4,
    PLAY_SHUFFLE = 5
};

static bool is_youtube_url(const char *s) {
    if (!s) return false;
    return strstr(s, "youtube.com/") != NULL || strstr(s, "youtu.be/") != NULL;
}

static bool is_youtube_playlist_url(const char *s) {
    if (!s) return false;
    return strstr(s, "youtube.com/playlist") != NULL && strstr(s, "list=") != NULL;
}

static bool has_m3u_ext(const char *s) {
    if (!s) return false;
    size_t n = strlen(s);
    if (n >= 5 && strcasecmp(s + n - 5, ".m3u8") == 0) return true;
    if (n >= 4 && strcasecmp(s + n - 4, ".m3u") == 0) return true;
    return false;
}

static bool has_iso_ext(const char *s) {
    if (!s) return false;
    size_t n = strlen(s);
    return (n >= 4 && strcasecmp(s + n - 4, ".iso") == 0);
}

static uint32_t sacd_u32be(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

/* Optional runtime dlopen bridge to pure-Verin libvest_audio.dylib (256-tap f64 Kaiser byte-LUT FIR) */
typedef uint64_t verin_val_t;
typedef struct {
    uint32_t rc, len, cap, flags;
    uint8_t elem_kind, elem_size;
    uint16_t _pad;
    uint8_t *data;
} verin_tbuf_t;

typedef struct {
    void *dl;
    void *(*machine_new)(int64_t, uint8_t);
    void (*machine_start)(void *);
    void (*machine_free)(void *);
    verin_val_t (*tbuf_wrap_ro)(void *, const void *, int32_t, int32_t);
    verin_val_t (*dsd64_to_s24)(void *, verin_val_t, double, double, bool);
    double (*stream_reset)(void *, double, bool);
    verin_val_t (*stream_push_s24)(void *, verin_val_t, double, double, bool);
} vest_audio_api_t;

static bool vest_audio_load(vest_audio_api_t *api) {
    memset(api, 0, sizeof(*api));
    char home_lib[512] = {0};
    const char *home = getenv("HOME");
    if (home) snprintf(home_lib, sizeof(home_lib), "%s/.local/lib/libvest_audio.dylib", home);
    const char *cands[4] = {
        home_lib[0] ? home_lib : NULL,
        "/Users/visionik/Projects/deftco/vest-audio/build/libvest_audio.dylib",
        "./libvest_audio.dylib",
        "libvest_audio.dylib"
    };
    for (int i = 0; i < 4; i++) {
        if (!cands[i]) continue;
        api->dl = dlopen(cands[i], RTLD_LAZY);
        if (api->dl) break;
    }
    if (!api->dl) return false;
    api->machine_new     = (void *(*)(int64_t, uint8_t))dlsym(api->dl, "vest_audio_machine_new");
    api->machine_start   = (void (*)(void *))dlsym(api->dl, "vest_audio_machine_start");
    api->machine_free    = (void (*)(void *))dlsym(api->dl, "vest_audio_machine_free");
    api->tbuf_wrap_ro    = (verin_val_t (*)(void *, const void *, int32_t, int32_t))dlsym(api->dl, "verin_tbuf_wrap_readonly");
    api->dsd64_to_s24    = (verin_val_t (*)(void *, verin_val_t, double, double, bool))dlsym(api->dl, "vest_audio_dsd64ToS24LeBlock");
    api->stream_reset    = (double (*)(void *, double, bool))dlsym(api->dl, "vest_audio_dsd64StreamReset");
    api->stream_push_s24 = (verin_val_t (*)(void *, verin_val_t, double, double, bool))dlsym(api->dl, "vest_audio_dsd64StreamPushS24Le");
    if (!api->machine_new || !api->machine_start || !api->machine_free || !api->tbuf_wrap_ro ||
        (!api->stream_push_s24 && !api->dsd64_to_s24)) {
        dlclose(api->dl);
        api->dl = NULL;
        return false;
    }
    return true;
}

static int run_dsd_benchmark(int target_sr, bool hq_mode, int channels) {
    vest_audio_api_t api;
    if (!vest_audio_load(&api)) {
        fprintf(stderr, "[bench-dsd] ERROR: could not dlopen libvest_audio.dylib\n");
        return 1;
    }
    /* 1.0 second of DSD64 (2.8224 MHz * ch / 8 bytes/sec) in 20ms chunks */
    const int ch = (channels == 6) ? 6 : 2;
    const size_t chunk_bytes = (size_t)(7056 * ch); /* 20 ms DSD64 @ ch channels */
    const int n_chunks = 50;                        /* 1.000 s total */
    uint8_t *dsd = (uint8_t *)malloc(chunk_bytes);
    if (!dsd) return 1;
    for (size_t i = 0; i < chunk_bytes; i++) dsd[i] = (uint8_t)((i & 1) ? 0x69 : 0x96);

    /* Create ONE persistent VerinMachine and precompute cached byte-LUT + 64-phase polyphase table */
    void *m = api.machine_new(0, 1);
    api.machine_start(m);
    if (api.stream_reset) api.stream_reset(m, (double)target_sr, hq_mode);

    uint64_t t0 = now_us();
    size_t total_out = 0;
    for (int ci = 0; ci < n_chunks; ci++) {
        verin_val_t in_v = api.tbuf_wrap_ro(m, dsd, (int32_t)chunk_bytes, 0);
        verin_val_t out_v = api.stream_push_s24
            ? api.stream_push_s24(m, in_v, (double)ch, (double)target_sr, hq_mode)
            : api.dsd64_to_s24(m, in_v, (double)ch, (double)target_sr, hq_mode);
        if ((out_v & 0xffff000000000000ULL) == 0xfffe000000000000ULL) {
            const verin_tbuf_t *tb = (const verin_tbuf_t *)(uintptr_t)(out_v & 0x0000ffffffffffffULL);
            if (tb && tb->data) total_out += (size_t)tb->len * (size_t)tb->elem_size;
        }
    }
    uint64_t dt_us = now_us() - t0;
    api.machine_free(m);
    double ms = (double)dt_us / 1000.0;
    double rt = (ms > 0.0) ? (1000.0 / ms) : 0.0;
    printf("[bench-dsd] Verin libvest_audio (%s, cached 256-tap byte-LUT + 64-phase polyphase -> %d Hz s24le %dch): 1.0s audio in %.1f ms (%.2fx real-time, %zu bytes out)\n",
        hq_mode ? "hq" : "fast", target_sr, ch, ms, rt, total_out);
    free(dsd);
    dlclose(api.dl);
    return 0;
}

static void poll_ctrl_pipe_mask(bool ctrl_stdin, uint16_t *ch_mask);

/* Demux a single SACD .iso track (raw DSD64 or lossless 5.1/2.0 DST) into a temporary
 * seekable DSDIFF (.dff) and stream PCM from ffmpeg, OR decode raw DSD64 directly via Verin libvest_audio.dylib. */
static FILE *open_sacd_iso_pcm_pipe(const char *iso_path, bool prefer_mc, int sacd_track,
                                    int *out_ch, int target_sr, const char *ff_fmt, bool hq_mode,
                                    bool use_verin_dsd, const char *eq_arg, bool debug) {
    FILE *fp = fopen(iso_path, "rb");
    if (!fp) {
        perror("fopen sacd iso");
        return NULL;
    }
    uint8_t sec[2064];
    int sec_size = 0, pay_off = 0;
    const int try_sizes[2] = {2048, 2064};
    const int try_offs[2]  = {0, 12};
    for (int ti = 0; ti < 2; ti++) {
        if (fseeko(fp, (off_t)510 * try_sizes[ti], SEEK_SET) == 0 &&
            fread(sec, 1, (size_t)try_sizes[ti], fp) == (size_t)try_sizes[ti] &&
            memcmp(sec + try_offs[ti], "SACDMTOC", 8) == 0) {
            sec_size = try_sizes[ti];
            pay_off = try_offs[ti];
            break;
        }
    }
    if (sec_size == 0) {
        fprintf(stderr, "[bel2-play] %s: SACDMTOC not found at LSN 510\n", iso_path);
        fclose(fp);
        return NULL;
    }
    uint32_t two_lsn = sacd_u32be(sec + pay_off + 64);
    uint32_t mc_lsn  = sacd_u32be(sec + pay_off + 72);
    uint32_t area_lsn = (prefer_mc && mc_lsn > 0) ? mc_lsn : (two_lsn > 0 ? two_lsn : mc_lsn);
    if (area_lsn == 0 || fseeko(fp, (off_t)area_lsn * sec_size, SEEK_SET) != 0 ||
        fread(sec, 1, (size_t)sec_size, fp) != (size_t)sec_size) {
        fclose(fp);
        return NULL;
    }
    bool is_mc = (memcmp(sec + pay_off, "MULCHTOC", 8) == 0);
    int ch = sec[pay_off + 32];
    if (ch < 2) ch = is_mc ? 6 : 2;
    if (ch > 6) ch = 6;
    int tr_count = sec[pay_off + 69];
    uint32_t tr_start = sacd_u32be(sec + pay_off + 72);
    uint32_t tr_end   = sacd_u32be(sec + pay_off + 76);

    /* Default to track 1 if --sacd-track not specified so demux is fast (<0.2s) */
    int target_tr = (sacd_track > 0 && sacd_track <= tr_count) ? sacd_track : 1;
    if (target_tr <= tr_count) {
        uint8_t trl[2064];
        if (fseeko(fp, (off_t)(area_lsn + 1) * sec_size, SEEK_SET) == 0 &&
            fread(trl, 1, (size_t)sec_size, fp) == (size_t)sec_size &&
            memcmp(trl + pay_off, "SACDTRL1", 8) == 0) {
            int ti = target_tr - 1;
            uint32_t ts = sacd_u32be(trl + pay_off + 8 + ti * 4);
            uint32_t tl = sacd_u32be(trl + pay_off + 8 + 255 * 4 + ti * 4);
            if (ts > 0 && tl > 0) {
                tr_start = ts;
                tr_end = ts + tl - 1;
            }
        }
    }

    bool is_dst = false;
    if (fseeko(fp, (off_t)tr_start * sec_size, SEEK_SET) == 0 &&
        fread(sec, 1, (size_t)sec_size, fp) == (size_t)sec_size) {
        is_dst = (sec[pay_off] & 0x01) != 0;
    }
    if (debug) {
        fprintf(stderr, "[bel2-play] src: SACD %s (%dch %s, engine=%s) | track %d/%d | LSN %u..%u\n",
            is_mc ? "5.1 MC" : "2.0 Stereo", ch, is_dst ? "DST lossless" : "raw DSD64",
            (use_verin_dsd && !is_dst) ? "verin-256tap-f64" : "ffmpeg",
            target_tr, tr_count, (unsigned)tr_start, (unsigned)tr_end);
        fflush(stderr);
    }
    *out_ch = (ch >= 5) ? 6 : 2;

    /* Direct pure-Verin libvest_audio.dylib streaming path for raw DSD64 (zero temp .dff, zero ffmpeg) */
    if (use_verin_dsd && !is_dst && ff_fmt && strcmp(ff_fmt, "s24le") == 0) {
        vest_audio_api_t vapi;
        if (vest_audio_load(&vapi)) {
            int pfd[2];
            if (pipe(pfd) == 0) {
                pid_t cpid = fork();
                if (cpid == 0) {
                    close(pfd[0]);
                    int sr = (target_sr > 0) ? target_sr : 88200;
                    const size_t blk_cap = (size_t)ch * 4 * 512; /* 512 base-rate frames per chunk */
                    uint8_t *blk = (uint8_t *)malloc(blk_cap);
                    size_t blk_len = 0;
                    void *vm = vapi.machine_new(0, 1);
                    vapi.machine_start(vm);
                    if (vapi.stream_reset) vapi.stream_reset(vm, (double)sr, hq_mode);
                    if (blk && fseeko(fp, (off_t)tr_start * sec_size, SEEK_SET) == 0) {
                        for (uint32_t lsn = tr_start; lsn <= tr_end; lsn++) {
                            if (fread(sec, 1, (size_t)sec_size, fp) != (size_t)sec_size) break;
                            uint8_t h = sec[pay_off];
                            int n_pkts = (h >> 5) & 0x07;
                            int n_frms = (h >> 2) & 0x07;
                            int off = pay_off + 1;
                            uint16_t pinfo[8];
                            for (int pi = 0; pi < n_pkts; pi++) {
                                pinfo[pi] = (uint16_t)(((uint16_t)sec[off] << 8) | sec[off + 1]);
                                off += 2;
                            }
                            off += n_frms * 3;
                            for (int pi = 0; pi < n_pkts; pi++) {
                                int dtype = (pinfo[pi] >> 11) & 0x07;
                                int plen = pinfo[pi] & 0x07FF;
                                if (off + plen > sec_size) plen = sec_size - off;
                                if (dtype == 2 && plen > 0) {
                                    size_t rem = (size_t)plen;
                                    const uint8_t *srcp = sec + off;
                                    while (rem > 0) {
                                        size_t room = blk_cap - blk_len;
                                        size_t take = (rem < room) ? rem : room;
                                        memcpy(blk + blk_len, srcp, take);
                                        blk_len += take;
                                        srcp += take;
                                        rem -= take;
                                        if (blk_len == blk_cap) {
                                            verin_val_t inv = vapi.tbuf_wrap_ro(vm, blk, (int32_t)blk_len, 0);
                                            verin_val_t outv = vapi.stream_push_s24
                                                ? vapi.stream_push_s24(vm, inv, (double)ch, (double)sr, hq_mode)
                                                : vapi.dsd64_to_s24(vm, inv, (double)ch, (double)sr, hq_mode);
                                            if ((outv & 0xffff000000000000ULL) == 0xfffe000000000000ULL) {
                                                const verin_tbuf_t *tb = (const verin_tbuf_t *)(uintptr_t)(outv & 0x0000ffffffffffffULL);
                                                if (tb && tb->data && tb->len > 0) {
                                                    size_t nb = (size_t)tb->len * (size_t)tb->elem_size;
                                                    if (write(pfd[1], tb->data, nb) < 0) { vapi.machine_free(vm); _exit(0); }
                                                }
                                            }
                                            blk_len = 0;
                                        }
                                    }
                                }
                                off += plen;
                            }
                        }
                    }
                    vapi.machine_free(vm);
                    free(blk);
                    close(pfd[1]);
                    fclose(fp);
                    _exit(0);
                } else if (cpid > 0) {
                    close(pfd[1]);
                    fclose(fp);
                    dlclose(vapi.dl);
                    return fdopen(pfd[0], "r");
                }
                close(pfd[0]);
                close(pfd[1]);
            }
            dlclose(vapi.dl);
        }
    }

    char dff_path[128];
    snprintf(dff_path, sizeof(dff_path), "/tmp/bel2_sacd_%d_%d.dff", (int)getpid(), target_tr);
    FILE *out = fopen(dff_path, "wb");
    if (!out) {
        perror("fopen temp dff");
        fclose(fp);
        return NULL;
    }

    const uint8_t ch_ids_2[8]  = "SLFTSRGT";
    const uint8_t ch_ids_5[20] = "MLFTMRGTC   LS  RS  ";
    const uint8_t ch_ids_6[24] = "MLFTMRGTC   LFE LS  RS  ";
    const uint8_t *ch_ids = (ch == 2) ? ch_ids_2 : ((ch == 5) ? ch_ids_5 : ch_ids_6);
    size_t ch_ids_len = (size_t)ch * 4;

    uint8_t prop[128];
    size_t po = 0;
    memcpy(prop + po, "SND ", 4); po += 4;
    memcpy(prop + po, "FS  ", 4); po += 4;
    uint8_t u64_4[8] = {0,0,0,0,0,0,0,4};
    memcpy(prop + po, u64_4, 8); po += 8;
    uint32_t fs_be = htonl(2822400);
    memcpy(prop + po, &fs_be, 4); po += 4;
    memcpy(prop + po, "CHNL", 4); po += 4;
    uint64_t chnl_sz = 2 + ch_ids_len;
    for (int b = 7; b >= 0; b--) prop[po++] = (uint8_t)((chnl_sz >> (b * 8)) & 0xFF);
    prop[po++] = 0; prop[po++] = (uint8_t)ch;
    memcpy(prop + po, ch_ids, ch_ids_len); po += ch_ids_len;
    memcpy(prop + po, "CMPR", 4); po += 4;
    uint8_t cmpr_sz[8] = {0,0,0,0,0,0,0,19};
    memcpy(prop + po, cmpr_sz, 8); po += 8;
    if (is_dst) {
        memcpy(prop + po, "DST ", 4); po += 4;
        prop[po++] = 14;
        memcpy(prop + po, "DST Encoded   ", 14); po += 14;
        prop[po++] = 0;
    } else {
        memcpy(prop + po, "DSD ", 4); po += 4;
        prop[po++] = 14;
        memcpy(prop + po, "not compressed", 14); po += 14;
        prop[po++] = 0;
    }

    uint8_t zero8[8] = {0};
    fwrite("FRM8", 1, 4, out);
    off_t frm8_sz_pos = ftello(out);
    fwrite(zero8, 1, 8, out);
    fwrite("DSD ", 1, 4, out);
    fwrite("FVER", 1, 4, out); fwrite(u64_4, 1, 8, out);
    uint8_t ver[4] = {1, 5, 0, 0}; fwrite(ver, 1, 4, out);
    fwrite("PROP", 1, 4, out);
    for (int b = 7; b >= 0; b--) fputc((int)((po >> (b * 8)) & 0xFF), out);
    fwrite(prop, 1, po, out);

    off_t data_sz_pos = 0;
    off_t frte_cnt_pos = 0;
    uint64_t data_bytes = 0;
    uint32_t dst_frames = 0;

    if (is_dst) {
        fwrite("DST ", 1, 4, out);
        data_sz_pos = ftello(out);
        fwrite(zero8, 1, 8, out);
        uint8_t frte_hdr[12] = {'F','R','T','E', 0,0,0,0,0,0,0,6};
        fwrite(frte_hdr, 1, 12, out);
        frte_cnt_pos = ftello(out);
        uint8_t frte_body[6] = {0,0,0,0, 0,75};
        fwrite(frte_body, 1, 6, out);
        data_bytes = 18;

        uint8_t *fbuf = (uint8_t *)malloc(131072);
        size_t flen = 0;
        bool seen_start = false;
        if (fbuf && fseeko(fp, (off_t)tr_start * sec_size, SEEK_SET) == 0) {
            for (uint32_t lsn = tr_start; lsn <= tr_end && !g_stop; lsn++) {
                if (fread(sec, 1, (size_t)sec_size, fp) != (size_t)sec_size) break;
                uint8_t h = sec[pay_off];
                int n_pkts = (h >> 5) & 0x07;
                int n_frms = (h >> 2) & 0x07;
                bool sec_dst = (h & 0x01) != 0;
                int off = pay_off + 1;
                uint16_t pinfo[8];
                for (int pi = 0; pi < n_pkts; pi++) {
                    pinfo[pi] = (uint16_t)(((uint16_t)sec[off] << 8) | sec[off + 1]);
                    off += 2;
                }
                off += n_frms * (sec_dst ? 4 : 3);
                for (int pi = 0; pi < n_pkts; pi++) {
                    bool fstart = (pinfo[pi] & 0x8000) != 0;
                    int dtype = (pinfo[pi] >> 11) & 0x07;
                    int plen = pinfo[pi] & 0x07FF;
                    if (off + plen > sec_size) plen = sec_size - off;
                    if (dtype == 2 && plen > 0) {
                        if (fstart) {
                            if (seen_start && flen > 0) {
                                fwrite("DSTF", 1, 4, out);
                                for (int b = 7; b >= 0; b--) fputc((int)((flen >> (b * 8)) & 0xFF), out);
                                fwrite(fbuf, 1, flen, out);
                                data_bytes += 12 + flen;
                                if (flen & 1) { fputc(0, out); data_bytes += 1; }
                                dst_frames++;
                            }
                            flen = 0;
                            seen_start = true;
                        }
                        if (seen_start && flen + (size_t)plen <= 131072) {
                            memcpy(fbuf + flen, sec + off, (size_t)plen);
                            flen += (size_t)plen;
                        }
                    }
                    off += plen;
                }
            }
            if (seen_start && flen > 0) {
                fwrite("DSTF", 1, 4, out);
                for (int b = 7; b >= 0; b--) fputc((int)((flen >> (b * 8)) & 0xFF), out);
                fwrite(fbuf, 1, flen, out);
                data_bytes += 12 + flen;
                if (flen & 1) { fputc(0, out); data_bytes += 1; }
                dst_frames++;
            }
        }
        free(fbuf);
    } else {
        fwrite("DSD ", 1, 4, out);
        data_sz_pos = ftello(out);
        fwrite(zero8, 1, 8, out);
        if (fseeko(fp, (off_t)tr_start * sec_size, SEEK_SET) == 0) {
            for (uint32_t lsn = tr_start; lsn <= tr_end && !g_stop; lsn++) {
                if (fread(sec, 1, (size_t)sec_size, fp) != (size_t)sec_size) break;
                uint8_t h = sec[pay_off];
                int n_pkts = (h >> 5) & 0x07;
                int n_frms = (h >> 2) & 0x07;
                int off = pay_off + 1;
                uint16_t pinfo[8];
                for (int pi = 0; pi < n_pkts; pi++) {
                    pinfo[pi] = (uint16_t)(((uint16_t)sec[off] << 8) | sec[off + 1]);
                    off += 2;
                }
                off += n_frms * 3;
                for (int pi = 0; pi < n_pkts; pi++) {
                    int dtype = (pinfo[pi] >> 11) & 0x07;
                    int plen = pinfo[pi] & 0x07FF;
                    if (off + plen > sec_size) plen = sec_size - off;
                    if (dtype == 2 && plen > 0) {
                        fwrite(sec + off, 1, (size_t)plen, out);
                        data_bytes += (uint64_t)plen;
                    }
                    off += plen;
                }
            }
        }
    }

    /* Patch exact 64-bit chunk sizes and FRTE frame count */
    off_t end_pos = ftello(out);
    uint64_t frm8_sz = (uint64_t)(end_pos - 12);
    fseeko(out, frm8_sz_pos, SEEK_SET);
    for (int b = 7; b >= 0; b--) fputc((int)((frm8_sz >> (b * 8)) & 0xFF), out);
    fseeko(out, data_sz_pos, SEEK_SET);
    for (int b = 7; b >= 0; b--) fputc((int)((data_bytes >> (b * 8)) & 0xFF), out);
    if (is_dst && frte_cnt_pos > 0) {
        uint32_t fc_be = htonl(dst_frames);
        fseeko(out, frte_cnt_pos, SEEK_SET);
        fwrite(&fc_be, 1, 4, out);
    }
    fclose(out);
    fclose(fp);

    const char *ac_arg = (*out_ch == 6) ? "-ac 6 -channel_layout 5.1" : "-ac 2";
    const char *vol_filter = (eq_arg && eq_arg[0]) ? eq_arg : "-af \"volume=+6dB\"";
    int sr = (target_sr > 0) ? target_sr : SAMPLE_RATE;
    const char *out_fmt = (ff_fmt && ff_fmt[0]) ? ff_fmt : "s16le";
    const char *swr_hq = hq_mode ? "-resampler swr -dither_method triangular" : "";
    char cmd[1280];
    snprintf(cmd, sizeof(cmd),
        "ffmpeg -hide_banner -loglevel fatal -i '%s' -vn %s %s -f %s -ar %d %s - 2>/dev/null; rm -f '%s'",
        dff_path, vol_filter, swr_hq, out_fmt, sr, ac_arg, dff_path);
    return popen(cmd, "r");
}

static void send_ctrl_state(uint32_t stream_id, float gain, bool muted, bool paused) {
    char buf[128];
    int n = snprintf(buf, sizeof(buf), "\033_Aa=p,i=%u,g=%.2f,m=%d,p=%d,q=2\033\\",
        (unsigned)stream_id, gain, muted ? 1 : 0, paused ? 1 : 0);
    if (n > 0) write_all_stdout(buf, (size_t)n);
}

static int shift_digit_to_idx(uint8_t c) {
    switch (c) {
        case '!': return 0;
        case '@': return 1;
        case '#': return 2;
        case '$': return 3;
        case '%': return 4;
        case '^': return 5;
        case '&': return 6;
        case '*': return 7;
        case '(': return 8;
        case ')': return 9;
        default: return -1;
    }
}

static void poll_ctrl_pipe_mask(bool ctrl_stdin, uint16_t *ch_mask) {
    if (!ctrl_stdin) return;
    struct pollfd pfd = { .fd = STDIN_FILENO, .events = POLLIN, .revents = 0 };
    while (poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN)) {
        uint8_t c = 0;
        if (read(STDIN_FILENO, &c, 1) <= 0) break;
        if (c >= '1' && c <= '9') {
            *ch_mask ^= (uint16_t)(1U << (c - '1'));
        } else if (c == '0') {
            *ch_mask ^= (uint16_t)(1U << 9);
        } else if (c == 'A') {
            *ch_mask = 0x03FF;
        } else {
            int sidx = shift_digit_to_idx(c);
            if (sidx >= 0) {
                uint16_t solo_bit = (uint16_t)(1U << sidx);
                *ch_mask = (*ch_mask == solo_bit) ? 0x03FF : solo_bit;
            }
        }
    }
}

/* Poll stdin non-blocking for interactive playback keys. Returns PLAY_* action (0 = continue). */
static int poll_interactive_key(bool tty_keys, uint32_t stream_id, const char *title,
                                bool *paused, bool *muted, float *gain, bool *debug,
                                bool *repeat_one, bool captions, uint16_t *ch_mask) {
    if (!tty_keys) return 0;
    struct pollfd pfd = { .fd = STDIN_FILENO, .events = POLLIN, .revents = 0 };
    if (poll(&pfd, 1, 0) <= 0 || !(pfd.revents & POLLIN)) return 0;

    uint8_t seq[4] = {0};
    ssize_t n = read(STDIN_FILENO, seq, 1);
    if (n <= 0) return 0;

    uint8_t c = seq[0];
    if (c == 0x1B) {
        /* Check for arrow keys (ESC [ C = Right/Next, ESC [ D = Left/Prev) */
        if (poll(&pfd, 1, 15) > 0 && read(STDIN_FILENO, &seq[1], 1) == 1 && seq[1] == '[') {
            if (poll(&pfd, 1, 15) > 0 && read(STDIN_FILENO, &seq[2], 1) == 1) {
                if (seq[2] == 'C') return PLAY_NEXT;
                if (seq[2] == 'D') return PLAY_PREV;
            }
        }
        return 0;
    }

    if (c == 0x03 || c == 'q' || c == 'Q') {
        g_stop = 1;
        return PLAY_QUIT;
    } else if (c == ' ' || c == 'p' || c == 'P') {
        *paused = !(*paused);
        send_ctrl_state(stream_id, *gain, *muted, *paused);
        fprintf(stderr, "\r[bel2-play] %s: %s (vol=%d%%)%s\n",
            *paused ? "PAUSED" : "RESUMED", title, (int)roundf(*gain * 100.0f),
            *muted ? " [MUTED]" : "");
        if (captions) {
            char cap[256];
            snprintf(cap, sizeof(cap), "%s%s", *paused ? "[PAUSED] " : "", title);
            send_caption(stream_id, cap, *paused ? 0 : 3000);
        }
    } else if (c == 'n' || c == 'N') {
        return PLAY_NEXT;
    } else if (c == 'b' || c == 'B') {
        return PLAY_PREV;
    } else if (c == 'r' || c == 'R') {
        return PLAY_RESTART;
    } else if (c == '+' || c == '=') {
        *gain = (*gain + 0.1f > 1.0f) ? 1.0f : (*gain + 0.1f);
        *muted = false;
        send_ctrl_state(stream_id, *gain, *muted, *paused);
        fprintf(stderr, "[bel2-play] volume: %d%%\n", (int)roundf(*gain * 100.0f));
    } else if (c == '-' || c == '_') {
        *gain = (*gain - 0.1f < 0.0f) ? 0.0f : (*gain - 0.1f);
        send_ctrl_state(stream_id, *gain, *muted, *paused);
        fprintf(stderr, "[bel2-play] volume: %d%%\n", (int)roundf(*gain * 100.0f));
    } else if (c == 'm' || c == 'M') {
        *muted = !(*muted);
        send_ctrl_state(stream_id, *gain, *muted, *paused);
        fprintf(stderr, "[bel2-play] %s\n", *muted ? "MUTED" : "UNMUTED");
    } else if (c == 'v' || c == 'V') {
        *debug = !(*debug);
        fprintf(stderr, "[bel2-play] debug telemetry %s\n", *debug ? "ON" : "OFF");
    } else if (c == 'l' || c == 'L') {
        *repeat_one = !(*repeat_one);
        fprintf(stderr, "[bel2-play] repeat-one %s\n", *repeat_one ? "ON" : "OFF");
    } else if (c == 's' || c == 'S') {
        return PLAY_SHUFFLE;
    } else if (c >= '1' && c <= '9') {
        int idx = (int)(c - '1');
        *ch_mask ^= (uint16_t)(1U << idx);
        fprintf(stderr, "[bel2-play] ch %d %s (mask=0x%03x)\n", idx + 1, ((*ch_mask >> idx) & 1) ? "ON" : "OFF", (unsigned)*ch_mask);
    } else if (c == '0') {
        *ch_mask ^= (uint16_t)(1U << 9);
        fprintf(stderr, "[bel2-play] ch 10 %s (mask=0x%03x)\n", ((*ch_mask >> 9) & 1) ? "ON" : "OFF", (unsigned)*ch_mask);
    } else if (c == 'A') {
        *ch_mask = 0x03FF;
        fprintf(stderr, "[bel2-play] all channels ON (mask=0x3ff)\n");
    } else {
        int sidx = shift_digit_to_idx(c);
        if (sidx >= 0) {
            uint16_t solo_bit = (uint16_t)(1U << sidx);
            *ch_mask = (*ch_mask == solo_bit) ? 0x03FF : solo_bit;
            fprintf(stderr, "[bel2-play] ch %d %s (mask=0x%03x)\n", sidx + 1, (*ch_mask == solo_bit) ? "SOLO" : "ALL ON", (unsigned)*ch_mask);
        }
    }
    return 0;
}

typedef struct {
    char *src;
    char *title;
} playlist_item_t;

static void playlist_add(playlist_item_t *pl, int *cnt, const char *src, const char *title) {
    if (*cnt >= 512 || !src || !src[0]) return;
    pl[*cnt].src = strdup(src);
    pl[*cnt].title = (title && title[0]) ? strdup(title) : NULL;
    (*cnt)++;
}

static void playlist_shuffle(playlist_item_t *pl, int cnt, int start_idx) {
    if (cnt - start_idx <= 1) return;
    srand((unsigned)(time(NULL) ^ getpid()));
    for (int i = cnt - 1; i > start_idx; i--) {
        int j = start_idx + (rand() % (i - start_idx + 1));
        playlist_item_t tmp = pl[i];
        pl[i] = pl[j];
        pl[j] = tmp;
    }
}

static bool load_m3u_file(const char *path, playlist_item_t *pl, int *cnt) {
    FILE *pf = fopen(path, "r");
    if (!pf) return false;
    char line[2048];
    char pending_title[512] = {0};
    while (fgets(line, sizeof(line), pf)) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r' || line[len - 1] == ' ')) {
            line[--len] = '\0';
        }
        if (len == 0) continue;
        if (strncmp(line, "#EXTINF:", 8) == 0) {
            char *comma = strchr(line + 8, ',');
            if (comma && comma[1]) {
                snprintf(pending_title, sizeof(pending_title), "%s", comma + 1);
            }
            continue;
        }
        if (line[0] == '#') continue;
        playlist_add(pl, cnt, line, pending_title[0] ? pending_title : NULL);
        pending_title[0] = '\0';
    }
    fclose(pf);
    return true;
}

static void expand_youtube_playlist(const char *url, playlist_item_t *pl, int *cnt) {
    char cmd[2048];
    snprintf(cmd, sizeof(cmd),
        "yt-dlp --flat-playlist --print '%%(title)s\thttps://www.youtube.com/watch?v=%%(id)s' '%s' 2>/dev/null",
        url);
    FILE *fp = popen(cmd, "r");
    if (!fp) return;
    char line[2048];
    while (fgets(line, sizeof(line), fp)) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';
        char *tab = strchr(line, '\t');
        if (tab) {
            *tab = '\0';
            playlist_add(pl, cnt, tab + 1, line);
        }
    }
    pclose(fp);
}

int main(int argc, char **argv) {
    enum { MODE_OPUS = 0, MODE_PCM = 1, MODE_SHM = 2 } mode = MODE_OPUS;
    bool mic_loopback = false;
    bool spatial_51_test = false;
    bool orbit_3d_test = false;
    int surround_ch = 0; /* 0=stereo, 6=5.1, 8=7.1 */
    int hires_rate = 0;  /* 0=48kHz default; 88200..384000 for --hires / --rate SHM */
    enum { FMT_OPUS = 0, FMT_S16LE = 1, FMT_S24LE = 2, FMT_F32LE = 3, FMT_DOP = 4 } sample_fmt = FMT_OPUS;
    bool dsd_dop = false;
    bool has_pos = false;
    float pos_x = 0.0f, pos_y = 0.0f, pos_z = -1.5f;
    int bitrate = 96000;
    float gain = 0.9f;
    bool muted = false;
    bool paused = false;
    bool repeat_one = false;
    bool do_shuffle = false;
    uint32_t stream_id = 77;
    bool captions = true;
    bool debug = false;
    int meter_ms = 0;
    float eq_bass = 0.0f, eq_mid = 0.0f, eq_treble = 0.0f;
    bool has_eq = false;
    bool dsd_hq = true;
    bool use_verin_dsd = false;
    bool do_bench_dsd = false;
    int sacd_area_override = -1; /* -1=auto (mc if --51/--71), 0=stereo, 1=mc */
    int sacd_track = 0;
    uint16_t ch_mask = 0x03FF; /* channels 1..10 all enabled */
    bool ctrl_stdin = false;
    double max_seconds = 0.0;
    const char *title_override = NULL;

    playlist_item_t playlist[512];
    int pl_count = 0;

    #define ADD_ITEM(s, t) playlist_add(playlist, &pl_count, (s), (t))

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--opus") == 0) {
            mode = MODE_OPUS;
        } else if (strcmp(argv[i], "--pcm") == 0) {
            mode = MODE_PCM;
        } else if (strcmp(argv[i], "--shm") == 0) {
            mode = MODE_SHM;
            if (sample_fmt == FMT_OPUS) sample_fmt = FMT_S16LE;
        } else if (strcmp(argv[i], "--hires") == 0 || strncmp(argv[i], "--hires=", 8) == 0) {
            mode = MODE_SHM;
            hires_rate = (argv[i][7] == '=') ? atoi(argv[i] + 8) : 192000;
            if (hires_rate != 88200 && hires_rate != 96000 && hires_rate != 176400 &&
                hires_rate != 192000 && hires_rate != 352800 && hires_rate != 384000) {
                hires_rate = 192000;
            }
            if (sample_fmt == FMT_OPUS) sample_fmt = FMT_F32LE;
        } else if (strcmp(argv[i], "--rate") == 0 && i + 1 < argc) {
            int r = atoi(argv[++i]);
            if (r == 88200 || r == 96000 || r == 176400 || r == 192000 || r == 352800 || r == 384000) {
                hires_rate = r;
                mode = MODE_SHM;
                if (sample_fmt == FMT_OPUS) sample_fmt = FMT_F32LE;
            }
        } else if (strcmp(argv[i], "--fmt") == 0 && i + 1 < argc) {
            const char *fs = argv[++i];
            if (strcmp(fs, "f32le") == 0) { sample_fmt = FMT_F32LE; mode = MODE_SHM; if (hires_rate == 0) hires_rate = 192000; }
            else if (strcmp(fs, "s24le") == 0) { sample_fmt = FMT_S24LE; mode = MODE_SHM; if (hires_rate == 0) hires_rate = 192000; }
            else if (strcmp(fs, "s16le") == 0) { sample_fmt = FMT_S16LE; }
            else if (strcmp(fs, "opus") == 0) { sample_fmt = FMT_OPUS; mode = MODE_OPUS; hires_rate = 0; }
        } else if (strcmp(argv[i], "--dsd-out") == 0 && i + 1 < argc) {
            if (strcmp(argv[++i], "dop") == 0) {
                dsd_dop = true;
                sample_fmt = FMT_DOP;
                mode = MODE_SHM;
                hires_rate = 176400; /* DoP v1.1 for DSD64 */
            } else {
                dsd_dop = false;
            }
        } else if (strcmp(argv[i], "--no-captions") == 0) {
            captions = false;
        } else if (strcmp(argv[i], "--debug") == 0 || strcmp(argv[i], "-v") == 0) {
            debug = true;
        } else if (strcmp(argv[i], "--meter-ms") == 0 && i + 1 < argc) {
            meter_ms = atoi(argv[++i]);
            if (meter_ms < 20) meter_ms = 20;
            if (meter_ms > 5000) meter_ms = 5000;
        } else if (strcmp(argv[i], "--eq") == 0 && i + 1 < argc) {
            if (sscanf(argv[++i], "%f,%f,%f", &eq_bass, &eq_mid, &eq_treble) == 3) {
                if (eq_bass < -12.0f) eq_bass = -12.0f;
                if (eq_bass > 12.0f) eq_bass = 12.0f;
                if (eq_mid < -12.0f) eq_mid = -12.0f;
                if (eq_mid > 12.0f) eq_mid = 12.0f;
                if (eq_treble < -12.0f) eq_treble = -12.0f;
                if (eq_treble > 12.0f) eq_treble = 12.0f;
                has_eq = (fabsf(eq_bass) > 0.05f || fabsf(eq_mid) > 0.05f || fabsf(eq_treble) > 0.05f);
            }
        } else if (strcmp(argv[i], "--dsd-mode") == 0 && i + 1 < argc) {
            dsd_hq = (strcmp(argv[++i], "fast") != 0);
        } else if (strcmp(argv[i], "--dsd-engine") == 0 && i + 1 < argc) {
            use_verin_dsd = (strcmp(argv[++i], "verin") == 0);
        } else if (strcmp(argv[i], "--bench-dsd") == 0) {
            do_bench_dsd = true;
        } else if (strcmp(argv[i], "--sacd-area") == 0 && i + 1 < argc) {
            sacd_area_override = (strcmp(argv[++i], "mc") == 0) ? 1 : 0;
        } else if (strcmp(argv[i], "--sacd-track") == 0 && i + 1 < argc) {
            sacd_track = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--ch-mask") == 0 && i + 1 < argc) {
            ch_mask = (uint16_t)(strtoul(argv[++i], NULL, 16) & 0x03FFU);
        } else if (strcmp(argv[i], "--ctrl-stdin") == 0) {
            ctrl_stdin = true;
        } else if (strcmp(argv[i], "--mic-loopback") == 0) {
            mic_loopback = true;
        } else if (strcmp(argv[i], "--51-test") == 0) {
            spatial_51_test = true;
        } else if (strcmp(argv[i], "--orbit-test") == 0) {
            orbit_3d_test = true;
        } else if (strcmp(argv[i], "--51") == 0) {
            surround_ch = 6;
            bitrate = 256000;
        } else if (strcmp(argv[i], "--71") == 0) {
            surround_ch = 8;
            bitrate = 320000;
        } else if (strcmp(argv[i], "--pos") == 0 && i + 1 < argc) {
            if (sscanf(argv[++i], "%f,%f,%f", &pos_x, &pos_y, &pos_z) == 3) {
                has_pos = true;
            }
        } else if (strcmp(argv[i], "--yt") == 0 && i + 1 < argc) {
            ADD_ITEM(argv[++i], NULL);
        } else if (strcmp(argv[i], "--playlist") == 0 && i + 1 < argc) {
            if (!load_m3u_file(argv[++i], playlist, &pl_count)) {
                perror("fopen playlist");
                return 1;
            }
        } else if (strcmp(argv[i], "--shuffle") == 0) {
            do_shuffle = true;
        } else if (strcmp(argv[i], "--loop") == 0) {
            repeat_one = true;
        } else if (strcmp(argv[i], "--radio-all") == 0) {
            ADD_ITEM("https://ice2.somafm.com/groovesalad-128-mp3", "SomaFM Groove Salad");
            ADD_ITEM("https://ice2.somafm.com/defcon-128-mp3", "SomaFM DEF CON Radio");
            ADD_ITEM("https://ice2.somafm.com/dronezone-128-mp3", "SomaFM Drone Zone");
            ADD_ITEM("https://ice2.somafm.com/lush-128-mp3", "SomaFM Lush");
        } else if (strcmp(argv[i], "--radio") == 0 || strncmp(argv[i], "--radio=", 8) == 0) {
            const char *st = (argv[i][7] == '=') ? (argv[i] + 8) : "groovesalad";
            if (strcmp(st, "defcon") == 0) {
                ADD_ITEM("https://ice2.somafm.com/defcon-128-mp3", "SomaFM DEF CON Radio");
            } else if (strcmp(st, "drone") == 0) {
                ADD_ITEM("https://ice2.somafm.com/dronezone-128-mp3", "SomaFM Drone Zone");
            } else if (strcmp(st, "lush") == 0) {
                ADD_ITEM("https://ice2.somafm.com/lush-128-mp3", "SomaFM Lush");
            } else {
                ADD_ITEM("https://ice2.somafm.com/groovesalad-128-mp3", "SomaFM Groove Salad");
            }
        } else if (strcmp(argv[i], "--bitrate") == 0 && i + 1 < argc) {
            bitrate = atoi(argv[++i]);
            if (bitrate < 16000) bitrate = 16000;
            if (bitrate > 384000) bitrate = 384000;
        } else if (strcmp(argv[i], "--gain") == 0 && i + 1 < argc) {
            gain = strtof(argv[++i], NULL);
            if (gain < 0.0f) gain = 0.0f;
            if (gain > 1.0f) gain = 1.0f;
        } else if (strcmp(argv[i], "--title") == 0 && i + 1 < argc) {
            title_override = argv[++i];
        } else if (strcmp(argv[i], "--seconds") == 0 && i + 1 < argc) {
            max_seconds = strtod(argv[++i], NULL);
        } else if (strcmp(argv[i], "--id") == 0 && i + 1 < argc) {
            stream_id = (uint32_t)strtoul(argv[++i], NULL, 10);
            if (stream_id == 0) stream_id = 77;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage();
            return 0;
        } else if (argv[i][0] != '-') {
            if (has_m3u_ext(argv[i])) {
                if (!load_m3u_file(argv[i], playlist, &pl_count)) {
                    perror("fopen m3u8");
                    return 1;
                }
            } else if (is_youtube_playlist_url(argv[i])) {
                expand_youtube_playlist(argv[i], playlist, &pl_count);
            } else {
                ADD_ITEM(argv[i], NULL);
            }
        } else {
            fprintf(stderr, "Unknown option: %s\n", argv[i]);
            usage();
            return 2;
        }
    }

    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    signal(SIGPIPE, SIG_IGN);

    if (do_bench_dsd) {
        return run_dsd_benchmark(hires_rate > 0 ? hires_rate : 88200, dsd_hq, surround_ch == 6 ? 6 : 2);
    }
    if (mic_loopback) {
        return run_mic_loopback(stream_id, gain, captions);
    }
    if (spatial_51_test) {
        return run_51_spatial_test(stream_id, gain, captions);
    }
    if (orbit_3d_test) {
        return run_orbit_3d_test(stream_id, gain, captions);
    }

    bool tty_keys = (pl_count > 0) && isatty(STDIN_FILENO);
    struct termios orig_tio, raw_tio;
    bool has_tio = false;
    if (tty_keys && tcgetattr(STDIN_FILENO, &orig_tio) == 0) {
        raw_tio = orig_tio;
        raw_tio.c_lflag &= (tcflag_t)~(ICANON | ECHO);
        raw_tio.c_cc[VMIN] = 0;
        raw_tio.c_cc[VTIME] = 0;
        tcsetattr(STDIN_FILENO, TCSANOW, &raw_tio);
        has_tio = true;
    }

    if (do_shuffle && pl_count > 1) {
        playlist_shuffle(playlist, pl_count, 0);
    }

    int total_tracks = (pl_count > 0) ? pl_count : 1;
    int track_idx = 0;
    while (!g_stop && track_idx < total_tracks) {
        const char *input_src = (pl_count > 0) ? playlist[track_idx].src : NULL;
        const char *yt_url = is_youtube_url(input_src) ? input_src : NULL;
        const char *title = title_override ? title_override
            : ((pl_count > 0 && playlist[track_idx].title) ? playlist[track_idx].title
            : (input_src ? input_src : "BEL2 Pipe Stream"));
        paused = false;

        if (tty_keys) {
            fprintf(stderr, "[%d/%d] %s%s  |  Space:pause n:next b:prev r:restart s:shuffle l:loop +/-:vol m:mute v:dbg q:quit\n",
                track_idx + 1, total_tracks, title, repeat_one ? " [LOOP]" : "");
        }

        int play_res = PLAY_EOF;
        FILE *in_fp = stdin;
        bool using_popen = false;
        bool using_fclose = false;
        int eff_surround_ch = surround_ch;
        if (has_iso_ext(input_src)) {
            char sacd_eq[256] = {0};
            if (has_eq) {
                snprintf(sacd_eq, sizeof(sacd_eq),
                    "-af \"volume=+6dB,bass=g=%.1f:f=110:w=0.6,equalizer=f=1000:width_type=o:width=1.4:g=%.1f,treble=g=%.1f:f=6000:w=0.6\"",
                    eq_bass, eq_mid, eq_treble);
            }
            int sacd_ch = 2;
            const char *ff_out_fmt = (sample_fmt == FMT_F32LE) ? "f32le"
                                   : ((sample_fmt == FMT_S24LE || sample_fmt == FMT_DOP) ? "s24le" : "s16le");
            bool want_mc = (sacd_area_override >= 0) ? (sacd_area_override == 1) : (surround_ch >= 6);
            in_fp = open_sacd_iso_pcm_pipe(input_src, want_mc,
                sacd_track, &sacd_ch, hires_rate > 0 ? hires_rate : SAMPLE_RATE,
                ff_out_fmt, dsd_hq, use_verin_dsd, dsd_dop ? "-af \"volume=0dB\"" : sacd_eq, debug);
            if (!in_fp) goto track_advance;
            using_popen = true;
            eff_surround_ch = (sacd_ch == 6) ? 6 : 0;
        } else if (yt_url) {
        const char *ac_arg = (surround_ch == 8) ? "-ac 8 -channel_layout 7.1"
                           : ((surround_ch == 6) ? "-ac 6 -channel_layout 5.1" : "-ac 2");
        const char *yt_fmt = (surround_ch >= 6) ? "bestaudio[audio_channels>=6]/bestaudio" : "bestaudio";
        if (debug) {
            fprintf(stderr, "[bel2-play] probing YouTube metadata (%s)...\n", yt_url);
            char probe_cmd[2048];
            snprintf(probe_cmd, sizeof(probe_cmd),
                "yt-dlp --no-playlist -f '%s' --print '[bel2-play] yt: title=\"%%(title)s\" | fmt=%%(format_id)s (%%(acodec)s) | src_ch=%%(audio_channels)s | abr=%%(abr)sk' '%s' 2>&1 | head -n 3 >&2",
                yt_fmt, yt_url);
            (void)system(probe_cmd);
        }
        char eq_arg[256] = {0};
        if (has_eq) {
            snprintf(eq_arg, sizeof(eq_arg),
                "-af \"bass=g=%.1f:f=110:w=0.6,equalizer=f=1000:width_type=o:width=1.4:g=%.1f,treble=g=%.1f:f=6000:w=0.6\"",
                eq_bass, eq_mid, eq_treble);
        }
        char cmd[2304];
        snprintf(cmd, sizeof(cmd),
            "yt-dlp --no-playlist -q -f '%s' -o - '%s' 2>/dev/null | "
            "ffmpeg -hide_banner -loglevel fatal -i pipe:0 -vn %s -f s16le -ar 48000 %s - 2>/dev/null",
            yt_fmt, yt_url, eq_arg, ac_arg);
        in_fp = popen(cmd, "r");
        if (!in_fp) {
            perror("popen yt-dlp/ffmpeg");
            return 1;
        }
        using_popen = true;
    } else if (input_src) {
        if (debug) {
            char probe_cmd[2048];
            snprintf(probe_cmd, sizeof(probe_cmd),
                "ffprobe -v error -select_streams a:0 -show_entries stream=codec_name,channels,channel_layout,sample_rate,bit_rate -of default=nw=1 '%s' 2>/dev/null | tr '\\n' ' ' | sed 's/^/[bel2-play] src: /; s/$/\\n/' >&2",
                input_src);
            (void)system(probe_cmd);
        }
        /* Launch ffmpeg to decode file or live radio stream into 48kHz s16le (stereo, 5.1, or 7.1) */
        const char *ac_arg = (surround_ch == 8) ? "-ac 8 -channel_layout 7.1"
                           : ((surround_ch == 6) ? "-ac 6 -channel_layout 5.1" : "-ac 2");
        char eq_arg[256] = {0};
        if (has_eq) {
            snprintf(eq_arg, sizeof(eq_arg),
                "-af \"bass=g=%.1f:f=110:w=0.6,equalizer=f=1000:width_type=o:width=1.4:g=%.1f,treble=g=%.1f:f=6000:w=0.6\"",
                eq_bass, eq_mid, eq_treble);
        }
        char cmd[2304];
        int dec_sr = (hires_rate > 0) ? hires_rate : SAMPLE_RATE;
        const char *ff_out_fmt = (sample_fmt == FMT_F32LE) ? "f32le"
                               : ((sample_fmt == FMT_S24LE || sample_fmt == FMT_DOP) ? "s24le" : "s16le");
        if (strncmp(input_src, "http://", 7) != 0 && strncmp(input_src, "https://", 8) != 0) {
            snprintf(cmd, sizeof(cmd),
                "ffmpeg -hide_banner -loglevel fatal -i '%s' -vn %s -f %s -ar %d %s - 2>/dev/null",
                input_src, eq_arg, ff_out_fmt, dec_sr, ac_arg);
        } else {
            snprintf(cmd, sizeof(cmd),
                "ffmpeg -hide_banner -loglevel fatal -reconnect 1 -reconnect_streamed 1 "
                "-reconnect_delay_max 5 -i '%s' -vn %s -f %s -ar %d %s - 2>/dev/null",
                input_src, eq_arg, ff_out_fmt, dec_sr, ac_arg);
        }
        in_fp = popen(cmd, "r");
        if (!in_fp) {
            perror("popen ffmpeg");
            return 1;
        }
        using_popen = true;
    }

    /* Hi-res zero-compression multichannel/stereo SHM path (f32le / s24le / s16le / DoP) */
    if (hires_rate > 0 && mode == MODE_SHM) {
        int hr_ch = (eff_surround_ch == 8) ? 8 : ((eff_surround_ch == 6) ? 6 : 2);
        const char *y_str = (hr_ch == 8) ? "7.1" : ((hr_ch == 6) ? "5.1" : "stereo");
        int bps = (sample_fmt == FMT_F32LE) ? 4 : ((sample_fmt == FMT_S24LE || sample_fmt == FMT_DOP) ? 3 : 2);
        const char *bel2_fmt_str = (sample_fmt == FMT_F32LE) ? "f32le"
                                 : ((sample_fmt == FMT_DOP) ? "dop"
                                 : ((sample_fmt == FMT_S24LE) ? "s24le" : "s16le"));
        int hr_frame_samples = (hires_rate * 20) / 1000;
        size_t hr_frame_bytes = (size_t)hr_frame_samples * (size_t)hr_ch * (size_t)bps;
        size_t hr_ring_size = 4194304; /* 4 MB SPSC ring for up to 8ch @ 384 kHz f32le */
        size_t hr_total = sizeof(bel2_shm_header_t) + hr_ring_size;
        char hr_shm_name[32];
        snprintf(hr_shm_name, sizeof(hr_shm_name), "/b2h%d", (int)getpid());
        int hr_fd = shm_open(hr_shm_name, O_CREAT | O_RDWR, 0600);
        if (hr_fd < 0 || ftruncate(hr_fd, (off_t)hr_total) != 0) {
            perror("hires shm_open");
            if (hr_fd >= 0) { close(hr_fd); shm_unlink(hr_shm_name); }
            if (using_popen) pclose(in_fp);
            goto track_advance;
        }
        void *hr_map = mmap(NULL, hr_total, PROT_READ | PROT_WRITE, MAP_SHARED, hr_fd, 0);
        if (hr_map == MAP_FAILED) {
            close(hr_fd); shm_unlink(hr_shm_name);
            if (using_popen) pclose(in_fp);
            goto track_advance;
        }
        memset(hr_map, 0, hr_total);
        bel2_shm_header_t *hdr = (bel2_shm_header_t *)hr_map;
        uint8_t *ring = (uint8_t *)hr_map + sizeof(bel2_shm_header_t);
        hdr->magic = BEL2_SHM_MAGIC;
        hdr->version = BEL2_PROTO_VERSION;
        hdr->format = (sample_fmt == FMT_F32LE) ? BEL2_FMT_F32LE : BEL2_FMT_S16LE;
        hdr->sample_rate = (uint32_t)hires_rate;
        hdr->channels = (uint32_t)hr_ch;
        hdr->ring_bytes = (uint32_t)hr_ring_size;
        hdr->channel_layout = (hr_ch == 8) ? BEL2_LAYOUT_7_1 : ((hr_ch == 6) ? BEL2_LAYOUT_5_1 : BEL2_LAYOUT_STEREO);

        char b64_name[128];
        bel2_b64_encode((const uint8_t *)hr_shm_name, strlen(hr_shm_name), b64_name, sizeof(b64_name));
        char open_seq[512];
        int olen = snprintf(open_seq, sizeof(open_seq),
            "\033_Aa=o,i=%u,d=out,f=%s,r=%d,c=%d,y=%s,g=%.2f,t=s,S=%zu,q=2;%s\033\\",
            (unsigned)stream_id, bel2_fmt_str, hires_rate, hr_ch, y_str, dsd_dop ? 1.0f : gain, hr_total, b64_name);
        write_all_stdout(open_seq, (size_t)olen);
        if (debug) {
            fprintf(stderr, "[bel2-play] start: %s | out=Hi-Res SHM (%dch %s, %d Hz %s, 0-copy) | id=%u\n",
                title, hr_ch, y_str, hires_rate, bel2_fmt_str, (unsigned)stream_id);
            fflush(stderr);
        }

        uint8_t *fbuf = (uint8_t *)malloc(hr_frame_bytes);
        uint32_t seq = 0;
        uint64_t start_t = now_us();
        uint64_t last_meter_t = start_t;
        double m_sq[8] = {0};
        uint64_t m_samps = 0;
        float eq_mono[EQ_FFT_N] = {0};
        int eq_bands[EQ_BANDS] = {0};
        while (fbuf && !g_stop) {
            poll_ctrl_pipe_mask(ctrl_stdin, &ch_mask);
            int kact = poll_interactive_key(tty_keys, stream_id, title, &paused, &muted, &gain, &debug, &repeat_one, captions, &ch_mask);
            if (kact != 0 && kact != PLAY_SHUFFLE) { play_res = kact; break; }
            if (paused) { start_t += 20000ULL; usleep(20000); continue; }
            if (!read_exact(in_fp, fbuf, hr_frame_bytes)) break;
            for (int s = 0; s < hr_frame_samples; s++) {
                float mix = 0.0f;
                for (int c = 0; c < hr_ch; c++) {
                    bool ch_on = ((ch_mask >> c) & 1) != 0;
                    float v = 0.0f;
                    if (bps == 4) {
                        float *fp32 = (float *)fbuf;
                        if (!ch_on && !dsd_dop) fp32[s * hr_ch + c] = 0.0f;
                        v = fp32[s * hr_ch + c];
                    } else if (bps == 3) {
                        size_t bo = ((size_t)s * (size_t)hr_ch + (size_t)c) * 3;
                        if (!ch_on && !dsd_dop) { fbuf[bo] = 0; fbuf[bo+1] = 0; fbuf[bo+2] = 0; }
                        int32_t s24 = (int32_t)fbuf[bo] | ((int32_t)fbuf[bo+1] << 8) | ((int32_t)fbuf[bo+2] << 16);
                        if (s24 & 0x800000) s24 |= (int32_t)0xFF000000;
                        v = (float)s24 / 8388608.0f;
                    } else {
                        int16_t *s16 = (int16_t *)fbuf;
                        if (!ch_on) s16[s * hr_ch + c] = 0;
                        v = (float)s16[s * hr_ch + c] / 32768.0f;
                    }
                    if (meter_ms > 0) m_sq[c] += (double)v * (double)v;
                    mix += v;
                }
                if (meter_ms > 0 && s < EQ_FFT_N) eq_mono[s] = mix / (float)hr_ch;
            }
            if (meter_ms > 0) m_samps += (uint64_t)hr_frame_samples;
            seq++;
            uint64_t wait_start = now_us();
            bool shm_timeout = false;
            while (!g_stop && (hdr->write_pos - hdr->read_pos) + hr_frame_bytes > hr_ring_size) {
                if (now_us() - wait_start > 2500000ULL) {
                    fprintf(stderr, "[bel2-play] ERROR: SHM ring full >2.5s (terminal did not consume %s %dHz)\n",
                        bel2_fmt_str, hires_rate);
                    fflush(stderr);
                    shm_timeout = true;
                    break;
                }
                usleep(2000);
            }
            if (shm_timeout) break;
            size_t off = (size_t)(hdr->write_pos % hr_ring_size);
            size_t first = hr_ring_size - off;
            if (first >= hr_frame_bytes) {
                memcpy(ring + off, fbuf, hr_frame_bytes);
            } else {
                memcpy(ring + off, fbuf, first);
                memcpy(ring, fbuf + first, hr_frame_bytes - first);
            }
            __sync_synchronize();
            hdr->write_pos += hr_frame_bytes;
            hdr->write_pts_us = (uint64_t)(seq - 1) * 20000ULL;

            uint64_t target_t = start_t + (seq > 3 ? (uint64_t)(seq - 3) * 20000ULL : 0ULL);
            uint64_t cur_t = now_us();
            if (target_t > cur_t) usleep((useconds_t)(target_t - cur_t));
            cur_t = now_us();
            double elapsed = (double)(cur_t - start_t) / 1000000.0;
            if (meter_ms > 0 && (meter_ms <= 20 || (cur_t - last_meter_t >= (uint64_t)meter_ms * 1000ULL))) {
                last_meter_t = cur_t;
                double inv = 1.0 / (double)(m_samps > 0 ? m_samps : 1);
                compute_eq16(eq_mono, eq_bands);
                double kbps = (double)(hires_rate * hr_ch * bps) / 1024.0;
                if (hr_ch == 6) {
                    fprintf(stderr, "[bel2-meter] %.1f %.3f %.3f %.3f %.3f %.3f %.3f | %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d\n",
                        kbps, sqrt(m_sq[0]*inv), sqrt(m_sq[1]*inv), sqrt(m_sq[2]*inv),
                        sqrt(m_sq[3]*inv), sqrt(m_sq[4]*inv), sqrt(m_sq[5]*inv),
                        eq_bands[0], eq_bands[1], eq_bands[2], eq_bands[3], eq_bands[4], eq_bands[5], eq_bands[6], eq_bands[7],
                        eq_bands[8], eq_bands[9], eq_bands[10], eq_bands[11], eq_bands[12], eq_bands[13], eq_bands[14], eq_bands[15]);
                } else {
                    fprintf(stderr, "[bel2-meter] %.1f %.3f %.3f | %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d\n",
                        kbps, sqrt(m_sq[0]*inv), sqrt(m_sq[1]*inv),
                        eq_bands[0], eq_bands[1], eq_bands[2], eq_bands[3], eq_bands[4], eq_bands[5], eq_bands[6], eq_bands[7],
                        eq_bands[8], eq_bands[9], eq_bands[10], eq_bands[11], eq_bands[12], eq_bands[13], eq_bands[14], eq_bands[15]);
                }
                fflush(stderr);
                memset(m_sq, 0, sizeof(m_sq));
                m_samps = 0;
            }
            if (max_seconds > 0.0 && elapsed >= max_seconds) break;
        }
        free(fbuf);
        write_all_stdout("\033\\", 2);
        char end_seq[128];
        int fl = bel2_format_flush(end_seq, sizeof(end_seq), stream_id);
        if (fl > 0) write_all_stdout(end_seq, (size_t)fl);
        int cl = bel2_format_close(end_seq, sizeof(end_seq), stream_id);
        if (cl > 0) write_all_stdout(end_seq, (size_t)cl);
        munmap(hr_map, hr_total);
        close(hr_fd);
        shm_unlink(hr_shm_name);
        if (using_popen) pclose(in_fp);
        goto track_advance;
    }

    if (eff_surround_ch == 6 || eff_surround_ch == 8) {
        int cur_surround_ch = eff_surround_ch;
        int err = 0;
        unsigned char map51[6] = {0, 4, 1, 2, 3, 5};
        unsigned char map71[8] = {0, 6, 1, 2, 3, 4, 5, 7};
        OpusMSEncoder *ms_enc = (cur_surround_ch == 8)
            ? opus_multistream_encoder_create(SAMPLE_RATE, 8, 5, 3, map71, OPUS_APPLICATION_AUDIO, &err)
            : opus_multistream_encoder_create(SAMPLE_RATE, 6, 4, 2, map51, OPUS_APPLICATION_AUDIO, &err);
        if (err != OPUS_OK || !ms_enc) {
            fprintf(stderr, "opus_multistream_encoder_create failed: %d\n", err);
            if (using_popen) pclose(in_fp);
            if (using_fclose) fclose(in_fp);
            return 1;
        }
        opus_multistream_encoder_ctl(ms_enc, OPUS_SET_BITRATE(bitrate));
        const char *y_str = (cur_surround_ch == 8) ? "7.1" : "5.1";
        char open_seq[256];
        int olen = snprintf(open_seq, sizeof(open_seq),
            "\033_Aa=o,i=%u,d=out,f=opus,r=48000,c=%d,y=%s,l=60,g=%.2f,t=d,q=2\033\\",
            (unsigned)stream_id, cur_surround_ch, y_str, gain);
        write_all_stdout(open_seq, (size_t)olen);
        int16_t raw_mc[FRAME_SAMPLES * 8];
        float f_mc[FRAME_SAMPLES * 8];
        uint8_t pkt[4000];
        char wire[16384];
        uint32_t seq = 0;
        uint64_t total_wire = 0;
        uint64_t start_t = now_us();
        uint64_t last_dbg_t = start_t;
        uint64_t last_meter_t = start_t;
        double ch_sq[8] = {0};
        uint64_t ch_samples = 0;
        double meter_sq[8] = {0};
        uint64_t meter_samples = 0;
        float eq_mono[EQ_FFT_N];
        int eq_bands[EQ_BANDS];
        bool pl2_auto_engaged = false;
        bool discrete_mc_seen = false;
        int silent_mc_frames = 0;
        float pl2_lfe_lp = 0.0f;
        float pl2_prev_diff = 0.0f;
        size_t need_bytes = (size_t)(FRAME_SAMPLES * cur_surround_ch * 2);
        if (debug) {
            fprintf(stderr, "[bel2-play] start: %s | out=%s Opus Multistream (%dch, 48kHz, %dkbps) | t=d | id=%u | gain=%.2f\n",
                title, y_str, cur_surround_ch, bitrate / 1000, (unsigned)stream_id, gain);
            fflush(stderr);
        }
        if (captions) {
            char cap[256];
            snprintf(cap, sizeof(cap), "%s Spatial Audio: %s (Opus %dkbps)", y_str, title, bitrate / 1000);
            send_caption(stream_id, cap, 3000);
        }
        while (!g_stop) {
            poll_ctrl_pipe_mask(ctrl_stdin, &ch_mask);
            int kact = poll_interactive_key(tty_keys, stream_id, title, &paused, &muted, &gain, &debug, &repeat_one, captions, &ch_mask);
            if (kact == PLAY_SHUFFLE) {
                playlist_shuffle(playlist, pl_count, track_idx + 1);
                fprintf(stderr, "[bel2-play] shuffled remaining %d track(s)\n", (pl_count > track_idx + 1) ? (pl_count - track_idx - 1) : 0);
            } else if (kact != 0) { play_res = kact; break; }
            if (paused) {
                start_t += 20000ULL;
                usleep(20000);
                continue;
            }
            if (!read_exact(in_fp, (uint8_t *)raw_mc, need_bytes)) break;
            if (surround_ch == 6) {
                /* Detect if source is 2.0 stereo zero-padded to 5.1 by ffmpeg; if so, auto-engage Pro Logic II matrix */
                if (!discrete_mc_seen) {
                    int mc_nonzero = 0;
                    int lr_nonzero = 0;
                    for (int s = 0; s < FRAME_SAMPLES; s += 8) {
                        int o = s * 6;
                        if (raw_mc[o + 0] != 0 || raw_mc[o + 1] != 0) lr_nonzero = 1;
                        if (raw_mc[o + 2] != 0 || raw_mc[o + 3] != 0 || raw_mc[o + 4] != 0 || raw_mc[o + 5] != 0) {
                            mc_nonzero = 1;
                            break;
                        }
                    }
                    if (mc_nonzero) {
                        discrete_mc_seen = true;
                        pl2_auto_engaged = false;
                    } else if (lr_nonzero) {
                        silent_mc_frames++;
                        if (!pl2_auto_engaged && silent_mc_frames >= 3) {
                            pl2_auto_engaged = true;
                            fprintf(stderr, "[bel2-play] src: Pro Logic II 2.0->5.1 matrix (YouTube served 2ch)\n");
                            fflush(stderr);
                        }
                    }
                }
                for (int s = 0; s < FRAME_SAMPLES; s++) {
                    int o = s * 6;
                    float fl = (float)raw_mc[o + 0] / 32768.0f;
                    float fr = (float)raw_mc[o + 1] / 32768.0f;
                    float fc = (float)raw_mc[o + 2] / 32768.0f;
                    float lfe = (float)raw_mc[o + 3] / 32768.0f;
                    float bl = (float)raw_mc[o + 4] / 32768.0f;
                    float br = (float)raw_mc[o + 5] / 32768.0f;
                    if (pl2_auto_engaged) {
                        float sum = 0.5f * (fl + fr);
                        float diff = 0.5f * (fl - fr);
                        float aSum = fabsf(sum), aDiff = fabsf(diff);
                        float denom = aSum + aDiff + 1e-4f;
                        float cW = aSum / denom;
                        float sW = aDiff / denom;
                        fc = sum * (0.65f + 0.35f * cW);
                        fl = fl - 0.45f * cW * fc;
                        fr = fr - 0.45f * cW * fc;
                        pl2_lfe_lp += 0.015f * (sum - pl2_lfe_lp);
                        lfe = pl2_lfe_lp * 0.90f;
                        bl = (0.70f * diff + 0.30f * pl2_prev_diff) * (0.55f + 0.45f * sW);
                        br = (-0.70f * diff + 0.30f * pl2_prev_diff) * (0.55f + 0.45f * sW);
                        pl2_prev_diff = diff;
                        if (fl > 1.0f) fl = 1.0f; else if (fl < -1.0f) fl = -1.0f;
                        if (fr > 1.0f) fr = 1.0f; else if (fr < -1.0f) fr = -1.0f;
                        if (fc > 1.0f) fc = 1.0f; else if (fc < -1.0f) fc = -1.0f;
                        if (lfe > 1.0f) lfe = 1.0f; else if (lfe < -1.0f) lfe = -1.0f;
                        if (bl > 1.0f) bl = 1.0f; else if (bl < -1.0f) bl = -1.0f;
                        if (br > 1.0f) br = 1.0f; else if (br < -1.0f) br = -1.0f;
                    }
                    if (!((ch_mask >> 0) & 1)) fl = 0.0f;
                    if (!((ch_mask >> 1) & 1)) fr = 0.0f;
                    if (!((ch_mask >> 2) & 1)) fc = 0.0f;
                    if (!((ch_mask >> 3) & 1)) lfe = 0.0f;
                    if (!((ch_mask >> 4) & 1)) bl = 0.0f;
                    if (!((ch_mask >> 5) & 1)) br = 0.0f;
                    f_mc[o + 0] = fl; f_mc[o + 1] = fc; f_mc[o + 2] = fr;
                    f_mc[o + 3] = bl; f_mc[o + 4] = br; f_mc[o + 5] = lfe;
                    if (debug) {
                        ch_sq[0] += fl * fl; ch_sq[1] += fr * fr; ch_sq[2] += fc * fc;
                        ch_sq[3] += lfe * lfe; ch_sq[4] += bl * bl; ch_sq[5] += br * br;
                    }
                    if (meter_ms > 0) {
                        meter_sq[0] += fl * fl; meter_sq[1] += fr * fr; meter_sq[2] += fc * fc;
                        meter_sq[3] += lfe * lfe; meter_sq[4] += bl * bl; meter_sq[5] += br * br;
                        if (s < EQ_FFT_N) eq_mono[s] = (fl + fr + fc + lfe + bl + br) * 0.28f;
                    }
                }
            } else {
                /* Swizzle ffmpeg 7.1 (FL,FR,FC,LFE,BL,BR,SL,SR) -> RFC 7845 7.1 (FL,FC,FR,SL,SR,BL,BR,LFE) */
                for (int s = 0; s < FRAME_SAMPLES; s++) {
                    int o = s * 8;
                    float fl = (float)raw_mc[o + 0] / 32768.0f;
                    float fr = (float)raw_mc[o + 1] / 32768.0f;
                    float fc = (float)raw_mc[o + 2] / 32768.0f;
                    float lfe = (float)raw_mc[o + 3] / 32768.0f;
                    float bl = (float)raw_mc[o + 4] / 32768.0f;
                    float br = (float)raw_mc[o + 5] / 32768.0f;
                    float sl = (float)raw_mc[o + 6] / 32768.0f;
                    float sr_s = (float)raw_mc[o + 7] / 32768.0f;
                    if (!((ch_mask >> 0) & 1)) fl = 0.0f;
                    if (!((ch_mask >> 1) & 1)) fr = 0.0f;
                    if (!((ch_mask >> 2) & 1)) fc = 0.0f;
                    if (!((ch_mask >> 3) & 1)) lfe = 0.0f;
                    if (!((ch_mask >> 4) & 1)) bl = 0.0f;
                    if (!((ch_mask >> 5) & 1)) br = 0.0f;
                    if (!((ch_mask >> 6) & 1)) sl = 0.0f;
                    if (!((ch_mask >> 7) & 1)) sr_s = 0.0f;
                    f_mc[o + 0] = fl; f_mc[o + 1] = fc; f_mc[o + 2] = fr;
                    f_mc[o + 3] = sl; f_mc[o + 4] = sr_s; f_mc[o + 5] = bl;
                    f_mc[o + 6] = br; f_mc[o + 7] = lfe;
                    if (debug) {
                        ch_sq[0] += fl * fl; ch_sq[1] += fr * fr; ch_sq[2] += fc * fc;
                        ch_sq[3] += lfe * lfe; ch_sq[4] += bl * bl; ch_sq[5] += br * br;
                        ch_sq[6] += sl * sl; ch_sq[7] += sr_s * sr_s;
                    }
                    if (meter_ms > 0) {
                        meter_sq[0] += fl * fl; meter_sq[1] += fr * fr; meter_sq[2] += fc * fc;
                        meter_sq[3] += lfe * lfe; meter_sq[4] += bl * bl; meter_sq[5] += br * br;
                        meter_sq[6] += sl * sl; meter_sq[7] += sr_s * sr_s;
                        if (s < EQ_FFT_N) eq_mono[s] = (fl + fr + fc + lfe + bl + br + sl + sr_s) * 0.22f;
                    }
                }
            }
            ch_samples += FRAME_SAMPLES;
            if (meter_ms > 0) meter_samples += FRAME_SAMPLES;
            seq++;
            int nb = opus_multistream_encode_float(ms_enc, f_mc, FRAME_SAMPLES, pkt, (opus_int32)sizeof(pkt));
            if (nb > 0) {
                int wl = bel2_format_write_frame(wire, sizeof(wire), stream_id, seq, (uint64_t)(seq - 1) * 20000ULL, pkt, (size_t)nb, true);
                if (wl > 0) {
                    write_all_stdout(wire, (size_t)wl);
                    total_wire += (uint64_t)wl;
                }
            }
            uint64_t target_t = start_t + (seq > 3 ? (uint64_t)(seq - 3) * 20000ULL : 0ULL);
            uint64_t cur_t = now_us();
            if (target_t > cur_t) usleep((useconds_t)(target_t - cur_t));
            cur_t = now_us();
            double elapsed = (double)(cur_t - start_t) / 1000000.0;
            if (meter_ms > 0 && (meter_ms <= 20 || (cur_t - last_meter_t >= (uint64_t)meter_ms * 1000ULL))) {
                last_meter_t = cur_t;
                double kbps = (elapsed > 0.1) ? ((double)total_wire / 1024.0 / elapsed) : 0.0;
                double inv = 1.0 / (double)(meter_samples > 0 ? meter_samples : 1);
                compute_eq16(eq_mono, eq_bands);
                if (surround_ch == 6) {
                    fprintf(stderr, "[bel2-meter] %.1f %.3f %.3f %.3f %.3f %.3f %.3f | %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d\n",
                        kbps,
                        sqrt(meter_sq[0] * inv), sqrt(meter_sq[1] * inv), sqrt(meter_sq[2] * inv),
                        sqrt(meter_sq[3] * inv), sqrt(meter_sq[4] * inv), sqrt(meter_sq[5] * inv),
                        eq_bands[0], eq_bands[1], eq_bands[2], eq_bands[3], eq_bands[4], eq_bands[5], eq_bands[6], eq_bands[7],
                        eq_bands[8], eq_bands[9], eq_bands[10], eq_bands[11], eq_bands[12], eq_bands[13], eq_bands[14], eq_bands[15]);
                } else {
                    fprintf(stderr, "[bel2-meter] %.1f %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f | %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d\n",
                        kbps,
                        sqrt(meter_sq[0] * inv), sqrt(meter_sq[1] * inv), sqrt(meter_sq[2] * inv),
                        sqrt(meter_sq[3] * inv), sqrt(meter_sq[4] * inv), sqrt(meter_sq[5] * inv),
                        sqrt(meter_sq[6] * inv), sqrt(meter_sq[7] * inv),
                        eq_bands[0], eq_bands[1], eq_bands[2], eq_bands[3], eq_bands[4], eq_bands[5], eq_bands[6], eq_bands[7],
                        eq_bands[8], eq_bands[9], eq_bands[10], eq_bands[11], eq_bands[12], eq_bands[13], eq_bands[14], eq_bands[15]);
                }
                fflush(stderr);
                memset(meter_sq, 0, sizeof(meter_sq));
                meter_samples = 0;
            }
            if (debug && (cur_t - last_dbg_t >= 5000000ULL)) {
                last_dbg_t = cur_t;
                double kbps = (elapsed > 0.1) ? ((double)total_wire / 1024.0 / elapsed) : 0.0;
                double inv = 1.0 / (double)(ch_samples > 0 ? ch_samples : 1);
                if (surround_ch == 6) {
                    fprintf(stderr, "[bel2-play] t=%02d:%02d | frames=%u | wire=%.1f KB/s | rms FL=%.2f FR=%.2f FC=%.2f LFE=%.2f BL=%.2f BR=%.2f\n",
                        (int)elapsed / 60, (int)elapsed % 60, (unsigned)seq, kbps,
                        sqrt(ch_sq[0] * inv), sqrt(ch_sq[1] * inv), sqrt(ch_sq[2] * inv),
                        sqrt(ch_sq[3] * inv), sqrt(ch_sq[4] * inv), sqrt(ch_sq[5] * inv));
                } else {
                    fprintf(stderr, "[bel2-play] t=%02d:%02d | frames=%u | wire=%.1f KB/s | rms FL=%.2f FR=%.2f FC=%.2f LFE=%.2f BL=%.2f BR=%.2f SL=%.2f SR=%.2f\n",
                        (int)elapsed / 60, (int)elapsed % 60, (unsigned)seq, kbps,
                        sqrt(ch_sq[0] * inv), sqrt(ch_sq[1] * inv), sqrt(ch_sq[2] * inv),
                        sqrt(ch_sq[3] * inv), sqrt(ch_sq[4] * inv), sqrt(ch_sq[5] * inv),
                        sqrt(ch_sq[6] * inv), sqrt(ch_sq[7] * inv));
                }
                memset(ch_sq, 0, sizeof(ch_sq));
                ch_samples = 0;
            }
            if (max_seconds > 0.0 && elapsed >= max_seconds) break;
        }
        if (debug) {
            fprintf(stderr, "[bel2-play] done: total_frames=%u | total_wire=%.1f KB\n",
                (unsigned)seq, (double)total_wire / 1024.0);
        }
        write_all_stdout("\033\\", 2);
        char end_seq[128];
        int fl = bel2_format_flush(end_seq, sizeof(end_seq), stream_id);
        if (fl > 0) write_all_stdout(end_seq, (size_t)fl);
        int cl = bel2_format_close(end_seq, sizeof(end_seq), stream_id);
        if (cl > 0) write_all_stdout(end_seq, (size_t)cl);
        opus_multistream_encoder_destroy(ms_enc);
        if (using_popen) pclose(in_fp);
        if (using_fclose) fclose(in_fp);
        goto track_advance;
    }

    OpusEncoder *enc = NULL;
    if (mode == MODE_OPUS) {
        int err = 0;
        enc = opus_encoder_create(SAMPLE_RATE, CHANNELS, OPUS_APPLICATION_AUDIO, &err);
        if (err != OPUS_OK || !enc) {
            fprintf(stderr, "opus_encoder_create failed: %d\n", err);
            if (using_popen) pclose(in_fp);
            return 1;
        }
        opus_encoder_ctl(enc, OPUS_SET_BITRATE(bitrate));
    }

    /* Optional POSIX SHM ring setup (t=s) */
    char shm_name[32] = {0};
    int shm_fd = -1;
    void *shm_map = NULL;
    size_t shm_total = sizeof(bel2_shm_header_t) + SHM_RING_SIZE;
    bel2_shm_header_t *shm_hdr = NULL;
    uint8_t *shm_ring = NULL;

    if (mode == MODE_SHM) {
        snprintf(shm_name, sizeof(shm_name), "/b2p%d", (int)getpid());
        shm_fd = shm_open(shm_name, O_CREAT | O_RDWR, 0600);
        if (shm_fd < 0) {
            perror("shm_open");
            if (using_popen) pclose(in_fp);
            return 1;
        }
        if (ftruncate(shm_fd, (off_t)shm_total) != 0) {
            perror("ftruncate");
            close(shm_fd);
            shm_unlink(shm_name);
            if (using_popen) pclose(in_fp);
            return 1;
        }
        shm_map = mmap(NULL, shm_total, PROT_READ | PROT_WRITE, MAP_SHARED, shm_fd, 0);
        if (shm_map == MAP_FAILED) {
            perror("mmap");
            close(shm_fd);
            shm_unlink(shm_name);
            if (using_popen) pclose(in_fp);
            return 1;
        }
        memset(shm_map, 0, shm_total);
        shm_hdr = (bel2_shm_header_t *)shm_map;
        shm_ring = (uint8_t *)shm_map + sizeof(bel2_shm_header_t);
        shm_hdr->magic = BEL2_SHM_MAGIC;
        shm_hdr->version = BEL2_PROTO_VERSION;
        shm_hdr->format = BEL2_FMT_S16LE;
        shm_hdr->sample_rate = SAMPLE_RATE;
        shm_hdr->channels = CHANNELS;
        shm_hdr->ring_bytes = SHM_RING_SIZE;
        shm_hdr->channel_layout = BEL2_LAYOUT_STEREO;

        char b64_name[128];
        bel2_b64_encode((const uint8_t *)shm_name, strlen(shm_name), b64_name, sizeof(b64_name));
        char open_seq[512];
        int olen = snprintf(open_seq, sizeof(open_seq),
            "\033_Aa=o,i=%u,d=out,f=s16le,r=48000,c=2,g=%.2f,t=s,S=%zu,q=2;%s\033\\",
            (unsigned)stream_id, gain, shm_total, b64_name);
        write_all_stdout(open_seq, (size_t)olen);
    } else {
        char open_seq[256];
        const char *fmt_s = (mode == MODE_OPUS) ? "opus" : "s16le";
        int olen = has_pos
            ? snprintf(open_seq, sizeof(open_seq),
                "\033_Aa=o,i=%u,d=out,f=%s,r=48000,c=2,l=60,g=%.2f,X=%.2f,Y=%.2f,Z=%.2f,t=d,q=2\033\\",
                (unsigned)stream_id, fmt_s, gain, pos_x, pos_y, pos_z)
            : snprintf(open_seq, sizeof(open_seq),
                "\033_Aa=o,i=%u,d=out,f=%s,r=48000,c=2,l=60,g=%.2f,t=d,q=2\033\\",
                (unsigned)stream_id, fmt_s, gain);
        write_all_stdout(open_seq, (size_t)olen);
    }

    uint8_t pcm_buf[FRAME_BYTES];
    uint8_t opus_pkt[4000];
    char wire_buf[16384];
    uint32_t seq = 0;
    uint64_t total_wire_bytes = 0;
    uint64_t start_t = now_us();
    uint64_t last_cap_t = 0;
    uint64_t last_dbg_t = start_t;
    uint64_t last_meter_t = start_t;
    double st_sq_l = 0.0, st_sq_r = 0.0;
    uint64_t st_samples = 0;
    double m_sq_l = 0.0, m_sq_r = 0.0;
    uint64_t m_samples = 0;
    float st_eq_mono[EQ_FFT_N];
    int st_eq_bands[EQ_BANDS];

    if (debug) {
        fprintf(stderr, "[bel2-play] start: %s | out=%s (2ch, 48kHz, %dkbps) | t=%s | id=%u | gain=%.2f\n",
            title, mode == MODE_OPUS ? "Opus" : "s16le", bitrate / 1000,
            mode == MODE_SHM ? "s" : "d", (unsigned)stream_id, gain);
        fflush(stderr);
    }

    if (captions) {
        char cap[256];
        snprintf(cap, sizeof(cap), "Playing: %s (%s)", title,
            mode == MODE_OPUS ? "Opus 48kHz" : (mode == MODE_SHM ? "SHM zero-copy" : "s16le PCM"));
        send_caption(stream_id, cap, 3000);
    }

    while (!g_stop) {
        poll_ctrl_pipe_mask(ctrl_stdin, &ch_mask);
        int kact = poll_interactive_key(tty_keys, stream_id, title, &paused, &muted, &gain, &debug, &repeat_one, captions, &ch_mask);
        if (kact == PLAY_SHUFFLE) {
            playlist_shuffle(playlist, pl_count, track_idx + 1);
            fprintf(stderr, "[bel2-play] shuffled remaining %d track(s)\n", (pl_count > track_idx + 1) ? (pl_count - track_idx - 1) : 0);
        } else if (kact != 0) { play_res = kact; break; }
        if (paused) {
            start_t += 20000ULL;
            usleep(20000);
            continue;
        }
        if (!read_exact(in_fp, pcm_buf, FRAME_BYTES)) {
            break;
        }
        if ((ch_mask & 0x03) != 0x03) {
            int16_t *s16w = (int16_t *)pcm_buf;
            bool on_l = (ch_mask & 1) != 0;
            bool on_r = (ch_mask & 2) != 0;
            for (int s = 0; s < FRAME_SAMPLES; s++) {
                if (!on_l) s16w[s * 2] = 0;
                if (!on_r) s16w[s * 2 + 1] = 0;
            }
        }
        if (debug || meter_ms > 0) {
            const int16_t *s16 = (const int16_t *)pcm_buf;
            double fl_sum = 0.0, fr_sum = 0.0;
            for (int s = 0; s < FRAME_SAMPLES; s++) {
                double l = (double)s16[s * 2] / 32768.0;
                double r = (double)s16[s * 2 + 1] / 32768.0;
                fl_sum += l * l;
                fr_sum += r * r;
                if (meter_ms > 0 && s < EQ_FFT_N) st_eq_mono[s] = (float)((l + r) * 0.5);
            }
            if (debug) {
                st_sq_l += fl_sum;
                st_sq_r += fr_sum;
                st_samples += FRAME_SAMPLES;
            }
            if (meter_ms > 0) {
                m_sq_l += fl_sum;
                m_sq_r += fr_sum;
                m_samples += FRAME_SAMPLES;
            }
        }
        seq++;
        uint64_t pts_us = (uint64_t)(seq - 1) * 20000ULL;

        if (mode == MODE_OPUS) {
            int nbytes = opus_encode(enc, (const opus_int16 *)pcm_buf, FRAME_SAMPLES, opus_pkt, (opus_int32)sizeof(opus_pkt));
            if (nbytes > 0) {
                int wlen = bel2_format_write_frame(wire_buf, sizeof(wire_buf), stream_id, seq, pts_us, opus_pkt, (size_t)nbytes, true);
                if (wlen > 0) {
                    write_all_stdout(wire_buf, (size_t)wlen);
                    total_wire_bytes += (uint64_t)wlen;
                }
            }
        } else if (mode == MODE_PCM) {
            int wlen = bel2_format_write_frame(wire_buf, sizeof(wire_buf), stream_id, seq, pts_us, pcm_buf, FRAME_BYTES, true);
            if (wlen > 0) {
                write_all_stdout(wire_buf, (size_t)wlen);
                total_wire_bytes += (uint64_t)wlen;
            }
        } else if (mode == MODE_SHM && shm_hdr) {
            /* Wait briefly if ring is nearly full */
            while (!g_stop && (shm_hdr->write_pos - shm_hdr->read_pos) + FRAME_BYTES > SHM_RING_SIZE) {
                usleep(2000);
            }
            size_t off = (size_t)(shm_hdr->write_pos % SHM_RING_SIZE);
            size_t first = SHM_RING_SIZE - off;
            if (first >= FRAME_BYTES) {
                memcpy(shm_ring + off, pcm_buf, FRAME_BYTES);
            } else {
                memcpy(shm_ring + off, pcm_buf, first);
                memcpy(shm_ring, pcm_buf + first, FRAME_BYTES - first);
            }
            __sync_synchronize();
            shm_hdr->write_pos += FRAME_BYTES;
            shm_hdr->write_pts_us = pts_us;
        }

        /* 20ms real-time pacing with 60ms initial pre-roll (3 frames) */
        uint64_t target_t = start_t + (seq > 3 ? (uint64_t)(seq - 3) * 20000ULL : 0ULL);
        uint64_t cur_t = now_us();
        if (target_t > cur_t) {
            usleep((useconds_t)(target_t - cur_t));
        }

        /* Update live BEL2 caption every 1 second */
        cur_t = now_us();
        double elapsed = (double)(cur_t - start_t) / 1000000.0;
        if (meter_ms > 0 && (meter_ms <= 20 || (cur_t - last_meter_t >= (uint64_t)meter_ms * 1000ULL))) {
            last_meter_t = cur_t;
            double kbps = (elapsed > 0.1) ? ((double)total_wire_bytes / 1024.0 / elapsed) : 0.0;
            double inv = 1.0 / (double)(m_samples > 0 ? m_samples : 1);
            compute_eq16(st_eq_mono, st_eq_bands);
            fprintf(stderr, "[bel2-meter] %.1f %.3f %.3f | %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d\n",
                kbps, sqrt(m_sq_l * inv), sqrt(m_sq_r * inv),
                st_eq_bands[0], st_eq_bands[1], st_eq_bands[2], st_eq_bands[3],
                st_eq_bands[4], st_eq_bands[5], st_eq_bands[6], st_eq_bands[7],
                st_eq_bands[8], st_eq_bands[9], st_eq_bands[10], st_eq_bands[11],
                st_eq_bands[12], st_eq_bands[13], st_eq_bands[14], st_eq_bands[15]);
            fflush(stderr);
            m_sq_l = 0.0; m_sq_r = 0.0; m_samples = 0;
        }
        if (captions && (cur_t - last_cap_t >= 1000000ULL)) {
            last_cap_t = cur_t;
            int mm = (int)elapsed / 60;
            int ss = (int)elapsed % 60;
            char cap[256];
            if (mode == MODE_SHM && shm_hdr) {
                snprintf(cap, sizeof(cap), "%s | %02d:%02d | SHM 0-copy | underruns=%u",
                    title, mm, ss, (unsigned)shm_hdr->underruns);
            } else {
                double kbps = (elapsed > 0.1) ? ((double)total_wire_bytes / 1024.0 / elapsed) : 0.0;
                snprintf(cap, sizeof(cap), "%s | %02d:%02d | %s %.1f KB/s",
                    title, mm, ss, mode == MODE_OPUS ? "Opus" : "PCM", kbps);
            }
            send_caption(stream_id, cap, 2500);
        }

        if (debug && (cur_t - last_dbg_t >= 5000000ULL)) {
            last_dbg_t = cur_t;
            double inv = 1.0 / (double)(st_samples > 0 ? st_samples : 1);
            if (mode == MODE_SHM && shm_hdr) {
                fprintf(stderr, "[bel2-play] t=%02d:%02d | frames=%u | SHM underruns=%u | rms L=%.2f R=%.2f\n",
                    (int)elapsed / 60, (int)elapsed % 60, (unsigned)seq, (unsigned)shm_hdr->underruns,
                    sqrt(st_sq_l * inv), sqrt(st_sq_r * inv));
            } else {
                double kbps = (elapsed > 0.1) ? ((double)total_wire_bytes / 1024.0 / elapsed) : 0.0;
                fprintf(stderr, "[bel2-play] t=%02d:%02d | frames=%u | wire=%.1f KB/s | rms L=%.2f R=%.2f\n",
                    (int)elapsed / 60, (int)elapsed % 60, (unsigned)seq, kbps,
                    sqrt(st_sq_l * inv), sqrt(st_sq_r * inv));
            }
            st_sq_l = 0.0; st_sq_r = 0.0; st_samples = 0;
        }

        if (max_seconds > 0.0 && elapsed >= max_seconds) {
            break;
        }
    }

    /* Clean teardown: terminate any in-flight APC, then flush + close */
    write_all_stdout("\033\\", 2);
    char end_seq[128];
    int fl = bel2_format_flush(end_seq, sizeof(end_seq), stream_id);
    if (fl > 0) write_all_stdout(end_seq, (size_t)fl);
    int cl = bel2_format_close(end_seq, sizeof(end_seq), stream_id);
    if (cl > 0) write_all_stdout(end_seq, (size_t)cl);

    if (shm_map) munmap(shm_map, shm_total);
    if (shm_fd >= 0) {
        close(shm_fd);
        shm_unlink(shm_name);
    }
    if (enc) opus_encoder_destroy(enc);
    if (using_popen) pclose(in_fp);
    if (using_fclose) fclose(in_fp);

track_advance:
    if (g_stop || play_res == PLAY_QUIT || pl_count == 0) {
        break;
    } else if (play_res == PLAY_PREV) {
        track_idx = (track_idx > 0) ? (track_idx - 1) : (total_tracks - 1);
    } else if (play_res == PLAY_RESTART || (play_res == PLAY_EOF && repeat_one)) {
        /* keep track_idx unchanged */
    } else {
        track_idx++;
    }
    } /* end playlist loop */

    if (has_tio) tcsetattr(STDIN_FILENO, TCSANOW, &orig_tio);
    for (int i = 0; i < pl_count; i++) {
        free(playlist[i].src);
        free(playlist[i].title);
    }
    return 0;
}
