"""Conformance tests for Terminal Audio Protocol (Python + C99 reference codec)."""
import os
import subprocess
import sys
import tempfile
import unittest

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(REPO_ROOT, "reference"))

import tap_proto as tap  # noqa: E402


class TapProtoTests(unittest.TestCase):
    def test_probe_and_reply_roundtrip(self) -> None:
        probe = tap.encode_message({"a": "q", "i": 1})
        self.assertEqual(probe, b"\x1b_Aa=q,i=1\x1b\\")
        msg = tap.decode_message(probe)
        self.assertEqual(msg.action, "q")
        self.assertEqual(msg.stream_id, 1)
        self.assertEqual(msg.payload, b"")

        reply = b"\x1b_Ai=1,v=1,d=play+capture,f=opus+s16le,r=48000,c=2,t=d+s;OK\x1b\\"
        rmsg = tap.decode_message(reply)
        self.assertIsNone(rmsg.action)
        self.assertEqual(rmsg.stream_id, 1)
        self.assertEqual(rmsg.keys["f"], "opus+s16le")
        self.assertEqual(rmsg.payload, b"OK")

    def test_write_frame_and_chunked_reassembly(self) -> None:
        raw_pcm = bytes(range(256)) * 25  # 6400 bytes -> 8536 b64 -> 3 chunks
        chunks = tap.encode_chunked({"a": "w", "i": 10, "n": 7, "T": 140000, "q": 2}, raw_pcm, max_b64_chunk=4096)
        self.assertEqual(len(chunks), 3)
        for ch in chunks:
            self.assertLessEqual(len(ch), 4200)

        parser = tap.TapStreamParser()
        # Interleave stray terminal bytes and feed in tiny 19-byte slices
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
        fc = tap.CaptureFlowControl(credits=3)
        self.assertTrue(fc.try_emit())
        self.assertTrue(fc.try_emit())
        self.assertTrue(fc.try_emit())
        # Credits exhausted -> drop without blocking PTY!
        self.assertFalse(fc.try_emit())
        self.assertEqual(fc.dropped, 1)
        self.assertEqual(fc.sent, 3)
        # Replenish clamps at max_credits
        self.assertEqual(fc.replenish(100), tap.MAX_CAPTURE_CREDITS)
        self.assertTrue(fc.try_emit())

    def test_rejects_malformed_frames_and_injection(self) -> None:
        with self.assertRaises(ValueError):
            tap.encode_message({"a": "o", "i": "10;evil"})
        with self.assertRaises(ValueError):
            tap.decode_message(b"\x1b_Ga=T\x1b\\")
        with self.assertRaises(ValueError):
            tap.decode_message(b"\x1b_A\x1b\\")

    def test_subtitles_interim_final_and_clear(self) -> None:
        # Interim UTF-8 live caption
        interim = tap.encode_subtitle(
            stream_id=20, text="Checking…", cue_id=5, pts_us=0, duration_ms=0,
            final=False, lang="en", speaker="assistant",
        )
        m1 = tap.decode_message(interim)
        self.assertEqual(m1.action, "s")
        self.assertEqual(m1.keys["F"], "0")
        self.assertEqual(m1.keys["l"], "en")
        self.assertEqual(m1.keys["k"], "assistant")
        self.assertEqual(m1.payload.decode("utf-8"), "Checking…")

        # Final synced caption with same cue_id=5
        final = tap.encode_subtitle(
            stream_id=20, text="All 8 tests passed!\nReady to ship.",
            cue_id=5, pts_us=1200000, duration_ms=3500, final=True, lang="en",
        )
        m2 = tap.decode_message(final)
        self.assertEqual(m2.keys["F"], "1")
        self.assertEqual(m2.keys["T"], "1200000")
        self.assertEqual(m2.keys["D"], "3500")
        self.assertEqual(m2.payload.decode("utf-8"), "All 8 tests passed!\nReady to ship.")

        # Empty payload clears cue_id=5
        clr = tap.encode_subtitle(stream_id=20, text="", cue_id=5)
        m3 = tap.decode_message(clr)
        self.assertEqual(m3.payload, b"")

    def test_optional_multichannel_layouts(self) -> None:
        msg51 = tap.decode_message(tap.encode_open(30, "out", "opus", 48000, 6, layout="5.1", latency_ms=60))
        self.assertEqual(msg51.keys["c"], "6")
        self.assertEqual(msg51.keys["y"], "5.1")

        msg71 = tap.decode_message(tap.encode_open(31, "out", "f32le", 48000, 8, layout="7.1", transport="s"))
        self.assertEqual(msg71.keys["c"], "8")
        self.assertEqual(msg71.keys["y"], "7.1")
        self.assertEqual(msg71.keys["t"], "s")

        msg_foa = tap.decode_message(tap.encode_open(32, "out", "opus", 48000, 4, layout="foa"))
        self.assertEqual(msg_foa.keys["y"], "foa")

        msg_disc = tap.decode_message(tap.encode_open(33, "in", "s16le", 48000, 16, layout="discrete", transport="s"))
        self.assertEqual(msg_disc.keys["c"], "16")
        self.assertEqual(msg_disc.keys["y"], "discrete")

        with self.assertRaises(ValueError):
            tap.encode_open(34, "out", "opus", 48000, 2, layout="5.1")  # mismatched channel count

    def test_c99_reference_header_compiles_and_matches_python(self) -> None:
        c_src = r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "tap_proto.h"

int main(void) {
    char buf[512];
    uint8_t opus_pkt[4] = {0xDE, 0xAD, 0xBE, 0xEF};
    assert(sizeof(tap_shm_header_t) == 192u);

    int n = tap_format_open(buf, sizeof(buf), 20, TAP_DIR_DUPLEX, TAP_FMT_OPUS, 48000, 1, 30);
    assert(n > 0);
    assert(strcmp(buf, "\033_Aa=o,i=20,d=duplex,f=opus,r=48000,c=1,l=30\033\\") == 0);
    assert(tap_is_tap_apc((const uint8_t *)buf, (size_t)n));

    n = tap_format_write_frame(buf, sizeof(buf), 20, 5, 100000ULL, opus_pkt, sizeof(opus_pkt), true);
    assert(n > 0);
    assert(strcmp(buf, "\033_Aa=w,i=20,n=5,T=100000,q=2;3q2+7w==\033\\") == 0);

    n = tap_format_credits(buf, sizeof(buf), 20, 8);
    assert(n > 0);
    assert(strcmp(buf, "\033_Aa=b,i=20,W=8,q=2\033\\") == 0);

    n = tap_format_subtitle(buf, sizeof(buf), 10, 1, 1200000ULL, 2800, true, "en", "Hello!", true);
    assert(n > 0);
    assert(strcmp(buf, "\033_Aa=s,i=10,n=1,T=1200000,D=2800,F=1,l=en,q=2;SGVsbG8h\033\\") == 0);

    n = tap_format_open_ex(buf, sizeof(buf), 30, TAP_DIR_OUT, TAP_FMT_OPUS, 48000, 6, TAP_LAYOUT_5_1, 60);
    assert(n > 0);
    assert(strcmp(buf, "\033_Aa=o,i=30,d=out,f=opus,r=48000,c=6,y=5.1,l=60\033\\") == 0);

    n = tap_format_subtitle(buf, sizeof(buf), 10, 1, 0ULL, 0, true, NULL, "", true);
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


if __name__ == "__main__":
    unittest.main()
