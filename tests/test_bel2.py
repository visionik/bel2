"""Conformance tests for BEL2 (Terminal Audio Protocol, Python + C99 reference codec)."""
import os
import subprocess
import sys
import tempfile
import unittest

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(REPO_ROOT, "reference"))

import bel2  # noqa: E402


class Bel2ProtoTests(unittest.TestCase):
    def test_probe_and_reply_roundtrip(self) -> None:
        probe = bel2.encode_message({"a": "q", "i": 1})
        self.assertEqual(probe, b"\x1b_Aa=q,i=1\x1b\\")
        msg = bel2.decode_message(probe)
        self.assertEqual(msg.action, "q")
        self.assertEqual(msg.stream_id, 1)
        self.assertEqual(msg.payload, b"")

        reply = b"\x1b_Ai=1,v=1,d=play+capture,f=opus+s16le,r=48000,c=2,t=d+s,s=1;OK\x1b\\"
        rmsg = bel2.decode_message(reply)
        self.assertIsNone(rmsg.action)
        self.assertEqual(rmsg.stream_id, 1)
        self.assertEqual(rmsg.keys["f"], "opus+s16le")
        self.assertEqual(rmsg.payload, b"OK")

    def test_write_frame_and_chunked_reassembly(self) -> None:
        raw_pcm = bytes(range(256)) * 25  # 6400 bytes -> 8536 b64 -> 3 chunks
        chunks = bel2.encode_chunked({"a": "w", "i": 10, "n": 7, "T": 140000, "q": 2}, raw_pcm, max_b64_chunk=4096)
        self.assertEqual(len(chunks), 3)
        for ch in chunks:
            self.assertLessEqual(len(ch), 4200)

        parser = bel2.Bel2StreamParser()
        stream = b"hello\x1b[?62c" + b"".join(chunks) + b"\x1b[1;1H"
        got = []
        for off in range(0, len(stream), 19):
            got.extend(parser.feed(stream[off : off + 19]))
        self.assertEqual(len(got), 1)
        self.assertEqual(got[0].action, "w")
        self.assertEqual(got[0].stream_id, 10)
        self.assertEqual(got[0].keys["n"], "7")
        self.assertEqual(got[0].payload, raw_pcm)

    def test_duplex_capture_credit_flow_control(self) -> None:
        fc = bel2.CaptureFlowControl(credits=3)
        self.assertTrue(fc.try_emit())
        self.assertTrue(fc.try_emit())
        self.assertTrue(fc.try_emit())
        self.assertFalse(fc.try_emit())
        self.assertEqual(fc.dropped, 1)
        self.assertEqual(fc.sent, 3)
        self.assertEqual(fc.replenish(100), bel2.MAX_CAPTURE_CREDITS)
        self.assertTrue(fc.try_emit())

    def test_rejects_malformed_frames_and_injection(self) -> None:
        with self.assertRaises(ValueError):
            bel2.encode_message({"a": "o", "i": "10;evil"})
        with self.assertRaises(ValueError):
            bel2.decode_message(b"\x1b_Ga=T\x1b\\")
        with self.assertRaises(ValueError):
            bel2.decode_message(b"\x1b_A\x1b\\")

    def test_subtitles_interim_final_and_clear(self) -> None:
        interim = bel2.encode_subtitle(
            stream_id=20, text="Checking…", cue_id=5, pts_us=0, duration_ms=0,
            final=False, lang="en", speaker="assistant",
        )
        m1 = bel2.decode_message(interim)
        self.assertEqual(m1.action, "s")
        self.assertEqual(m1.keys["F"], "0")
        self.assertEqual(m1.keys["l"], "en")
        self.assertEqual(m1.keys["k"], "assistant")
        self.assertEqual(m1.payload.decode("utf-8"), "Checking…")

        final = bel2.encode_subtitle(
            stream_id=20, text="All 8 tests passed!\nReady to ship.",
            cue_id=5, pts_us=1200000, duration_ms=3500, final=True, lang="en",
        )
        m2 = bel2.decode_message(final)
        self.assertEqual(m2.keys["F"], "1")
        self.assertEqual(m2.keys["T"], "1200000")
        self.assertEqual(m2.keys["D"], "3500")
        self.assertEqual(m2.payload.decode("utf-8"), "All 8 tests passed!\nReady to ship.")

        clr = bel2.encode_subtitle(stream_id=20, text="", cue_id=5)
        m3 = bel2.decode_message(clr)
        self.assertEqual(m3.payload, b"")

    def test_optional_multichannel_layouts(self) -> None:
        msg51 = bel2.decode_message(bel2.encode_open(30, "out", "opus", 48000, 6, layout="5.1", latency_ms=60))
        self.assertEqual(msg51.keys["c"], "6")
        self.assertEqual(msg51.keys["y"], "5.1")

        msg71 = bel2.decode_message(bel2.encode_open(31, "out", "f32le", 48000, 8, layout="7.1", transport="s"))
        self.assertEqual(msg71.keys["c"], "8")
        self.assertEqual(msg71.keys["y"], "7.1")
        self.assertEqual(msg71.keys["t"], "s")

        msg_foa = bel2.decode_message(bel2.encode_open(32, "out", "opus", 48000, 4, layout="foa"))
        self.assertEqual(msg_foa.keys["y"], "foa")

        msg_disc = bel2.decode_message(bel2.encode_open(33, "in", "s16le", 48000, 16, layout="discrete", transport="s"))
        self.assertEqual(msg_disc.keys["c"], "16")
        self.assertEqual(msg_disc.keys["y"], "discrete")

        with self.assertRaises(ValueError):
            bel2.encode_open(34, "out", "opus", 48000, 2, layout="5.1")

    def test_c99_reference_header_compiles_and_matches_python(self) -> None:
        c_src = r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "bel2.h"

int main(void) {
    char buf[512];
    uint8_t opus_pkt[4] = {0xDE, 0xAD, 0xBE, 0xEF};
    assert(sizeof(bel2_shm_header_t) == 192u);
    assert(BEL2_SHM_MAGIC == 0x42454C32u);

    int n = bel2_format_open(buf, sizeof(buf), 20, BEL2_DIR_DUPLEX, BEL2_FMT_OPUS, 48000, 1, 30);
    assert(n > 0);
    assert(strcmp(buf, "\033_Aa=o,i=20,d=duplex,f=opus,r=48000,c=1,l=30\033\\") == 0);
    assert(bel2_is_apc((const uint8_t *)buf, (size_t)n));

    n = bel2_format_open_ex(buf, sizeof(buf), 30, BEL2_DIR_OUT, BEL2_FMT_OPUS, 48000, 6, BEL2_LAYOUT_5_1, 60);
    assert(n > 0);
    assert(strcmp(buf, "\033_Aa=o,i=30,d=out,f=opus,r=48000,c=6,y=5.1,l=60\033\\") == 0);

    n = bel2_format_write_frame(buf, sizeof(buf), 20, 5, 100000ULL, opus_pkt, sizeof(opus_pkt), true);
    assert(n > 0);
    assert(strcmp(buf, "\033_Aa=w,i=20,n=5,T=100000,q=2;3q2+7w==\033\\") == 0);

    n = bel2_format_credits(buf, sizeof(buf), 20, 8);
    assert(n > 0);
    assert(strcmp(buf, "\033_Aa=b,i=20,W=8,q=2\033\\") == 0);

    n = bel2_format_subtitle(buf, sizeof(buf), 10, 1, 1200000ULL, 2800, true, "en", "Hello!", true);
    assert(n > 0);
    assert(strcmp(buf, "\033_Aa=s,i=10,n=1,T=1200000,D=2800,F=1,l=en,q=2;SGVsbG8h\033\\") == 0);

    n = bel2_format_subtitle(buf, sizeof(buf), 10, 1, 0ULL, 0, true, NULL, "", true);
    assert(n > 0);
    assert(strcmp(buf, "\033_Aa=s,i=10,n=1,T=0,D=0,F=1,q=2\033\\") == 0);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            src_path = os.path.join(tmp, "test_c.c")
            bin_path = os.path.join(tmp, "test_c")
            with open(src_path, "w") as f:
                f.write(c_src)
            subprocess.run(
                ["cc", "-std=c99", "-Wall", "-Wextra", "-Werror",
                 "-I", os.path.join(REPO_ROOT, "reference"),
                 src_path, "-o", bin_path],
                check=True,
            )
            subprocess.run([bin_path], check=True)

    def test_c99_pipeline_mixer_limiter_and_downmix(self) -> None:
        c_src = r'''
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include "bel2_pipeline.h"

typedef struct {
    float val_l;
    float val_r;
} const_src_t;

static size_t pull_const(void *ud, float *out, size_t frames) {
    const_src_t *s = (const_src_t *)ud;
    for (size_t i = 0; i < frames; ++i) {
        out[i * 2u] = s->val_l;
        out[i * 2u + 1u] = s->val_r;
    }
    return frames;
}

int main(void) {
    /* 1. ITU-R BS.775 5.1 -> 2.0 downmix */
    float in_51[6] = {0.2f, 0.4f, 0.5f, 1.0f, 0.1f, 0.3f}; /* LFE ignored */
    float out_20[2] = {0.0f, 0.0f};
    bel2_downmix_to_stereo_f32(in_51, 6, BEL2_LAYOUT_5_1, out_20, 1);
    float expected_l = 0.2f + 0.70710678f * 0.5f + 0.70710678f * 0.1f;
    float expected_r = 0.4f + 0.70710678f * 0.5f + 0.70710678f * 0.3f;
    assert(fabsf(out_20[0] - expected_l) < 1e-5f);
    assert(fabsf(out_20[1] - expected_r) < 1e-5f);

    /* 2. Multi-stream mixer + pan + linear headroom below knee */
    bel2_mixer_t mix;
    bel2_mixer_init(&mix);
    const_src_t s1 = {0.4f, 0.4f};
    const_src_t s2 = {0.2f, 0.2f};
    assert(bel2_mixer_attach(&mix, 1, pull_const, &s1, 0.5f, -1.0f) >= 0); /* hard left */
    assert(bel2_mixer_attach(&mix, 2, pull_const, &s2, 1.0f,  1.0f) >= 0); /* hard right */

    float buf[8];
    bel2_mixer_render_f32(&mix, buf, 4);
    assert(fabsf(buf[0] - 0.2f) < 1e-5f);
    assert(fabsf(buf[1] - 0.2f) < 1e-5f);

    /* 3. Per-pane mute silences everything */
    mix.master_muted = true;
    bel2_mixer_render_f32(&mix, buf, 4);
    assert(buf[0] == 0.0f && buf[1] == 0.0f);
    mix.master_muted = false;

    /* 4. Ear-safety soft limiter protects against 64 full-scale streams (Threat T3) */
    bel2_mixer_init(&mix);
    const_src_t blast = {1.0f, -1.0f};
    assert(BEL2_MIXER_MAX_STREAMS == 64u);
    for (uint32_t id = 1; id <= 64u; ++id) {
        assert(bel2_mixer_attach(&mix, id, pull_const, &blast, 10.0f, 0.0f) == (int)(id - 1u));
    }
    assert(bel2_mixer_attach(&mix, 65, pull_const, &blast, 1.0f, 0.0f) == -1);
    bel2_mixer_render_f32(&mix, buf, 4);
    assert(buf[0] > 0.85f && buf[0] <= 1.0f);
    assert(buf[1] < -0.85f && buf[1] >= -1.0f);

    bel2_mixer_detach(&mix, 1);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            src_path = os.path.join(tmp, "test_pipe.c")
            bin_path = os.path.join(tmp, "test_pipe")
            with open(src_path, "w") as f:
                f.write(c_src)
            subprocess.run(
                ["cc", "-std=c99", "-Wall", "-Wextra", "-Werror",
                 "-I", os.path.join(REPO_ROOT, "reference"),
                 src_path, "-lm", "-o", bin_path],
                check=True,
            )
            subprocess.run([bin_path], check=True)


if __name__ == "__main__":
    unittest.main()
