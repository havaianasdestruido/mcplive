#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-or-later
"""Deterministic generator for the Fase 16 render-benchmark project.

Produces, with the Python standard library only (no network, no external
media, no third-party packages):

  benchmark.kdenlive          5 s project: 125 frames, 25 fps, 1280x720
  media/bg_*.png              synthetic full-frame backgrounds (RGB)
  media/overlay_*.png         synthetic alpha overlays (RGBA)
  media/luma_wipe.png         grayscale luma wipe map
  media/title_*.kdenlivetitle titler documents
  media/tone_*.wav            synthetic stereo audio (48 kHz, 16-bit)

Determinism contract: every byte is a pure function of the constants in
this file.  No timestamps, no randomness without a fixed seed, no dict
ordering surprises (all iteration is over explicit lists), fixed UUIDs
and document id, ``zlib.compress(..., 9)`` for PNG IDAT, LF line endings.
Running the generator twice -- on any machine with Python 3.8+ -- must
produce byte-identical files; ``--check`` proves it by regenerating into
a temporary directory and comparing SHA-256 hashes, and additionally
validates the project XML (profile, duration, dangling references,
filter/transition inventory, media hashes recorded in the project).

Usage:
    python3 gen_project.py [--out DIR]   # default: directory of this file
    python3 gen_project.py --check [--out DIR]

The generated project is meant to be rendered headlessly, e.g. from this
directory:  melt benchmark.kdenlive -consumer avformat:benchmark.mp4 ...
Resource paths inside the project are relative to the project file, so
run the renderer with this directory as working directory (or pass the
project through Kdenlive, which resolves them against the project path).
"""

import argparse
import hashlib
import math
import os
import struct
import sys
import tempfile
import wave
import xml.etree.ElementTree as ET
import zlib

# --------------------------------------------------------------------------
# Fixed project constants (the whole point: never derive these from the
# clock, the hostname or the filesystem).
# --------------------------------------------------------------------------
FPS = 25
FRAMES = 125                 # 5 seconds; last frame index is 124
WIDTH, HEIGHT = 1280, 720
SAMPLE_RATE = 48000
SEQUENCE_UUID = "{16beef16-0000-4000-8000-000000000001}"
DOCUMENT_ID = "1767225600000"          # fixed, not a real timestamp
KDENLIVE_VERSION = "27.03.70"          # matches CMakeLists.txt of the fork
MLT_VERSION = "7.42.0"                 # MLT_MIN_VERSION of the fork


def tc(frame):
    """Frame index -> MLT timecode string HH:MM:SS.mmm at 25 fps."""
    ms = frame * 1000 // FPS
    return "00:00:%02d.%03d" % (ms // 1000, ms % 1000)


def anim(points):
    """[(frame, value), ...] -> MLT animation string with timecodes."""
    return ";".join("%s=%s" % (tc(f), v) for f, v in points)


# --------------------------------------------------------------------------
# Synthetic media: PNG writer (stdlib only) + pixel functions.
# --------------------------------------------------------------------------
def write_png(path, width, height, rows, color_type):
    """rows: list of bytes, one per scanline, without filter byte.
    color_type: 2 = RGB, 6 = RGBA, 0 = grayscale."""
    def chunk(tag, data):
        c = struct.pack(">I", len(data)) + tag + data
        return c + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

    raw = b"".join(b"\x00" + r for r in rows)
    png = (b"\x89PNG\r\n\x1a\n"
           + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8,
                                        color_type, 0, 0, 0))
           + chunk(b"IDAT", zlib.compress(raw, 9))
           + chunk(b"IEND", b""))
    with open(path, "wb") as fh:
        fh.write(png)
    return png


def _clamp(v):
    return 0 if v < 0 else 255 if v > 255 else int(v)


def bg_rows(kind):
    """1280x720 RGB background.  Each kind stresses different paths:
    gradients (banding/colour conversion), hard edges (scaling, blur,
    sharpening artefacts), saturated colours (gamut), fine grid
    (aliasing) and a moving-target-like diagonal (temporal diffs are
    created by the timeline effects, the image itself is static)."""
    rows = []
    for y in range(HEIGHT):
        row = bytearray(WIDTH * 3)
        v = y / (HEIGHT - 1)
        for x in range(WIDTH):
            u = x / (WIDTH - 1)
            if kind == "a":      # diagonal gradient + grid + disc
                r, g, b = 40 + 180 * u, 60 + 140 * v, 200 - 150 * u
                if x % 80 == 0 or y % 80 == 0:
                    r, g, b = 255, 255, 255
                if (x - 320) ** 2 + (y - 220) ** 2 < 130 ** 2:
                    r, g, b = 240, 180, 30
            elif kind == "b":    # colour bars + checkerboard strip
                bars = [(192, 192, 192), (192, 192, 0), (0, 192, 192),
                        (0, 192, 0), (192, 0, 192), (192, 0, 0),
                        (0, 0, 192), (24, 24, 24)]
                r, g, b = bars[min(7, x * 8 // WIDTH)]
                if y > HEIGHT - 180:
                    c = 255 if ((x // 24) + (y // 24)) % 2 else 0
                    r, g, b = c, c, c
            elif kind == "c":    # radial rings + saturated wedges
                d = math.hypot(x - 640, y - 360)
                ring = 255 if int(d // 36) % 2 else 30
                ang = math.atan2(y - 360, x - 640)
                r = _clamp(ring * (0.5 + 0.5 * math.cos(ang)))
                g = _clamp(ring * (0.5 + 0.5 * math.cos(ang + 2.094)))
                b = _clamp(ring * (0.5 + 0.5 * math.cos(ang + 4.189)))
            else:                # "d": smooth gradient + hard rectangles
                r, g, b = 220 - 160 * v, 90 + 120 * u, 60 + 170 * v
                if 140 < x < 520 and 120 < y < 420:
                    r, g, b = 20, 160, 90
                if 760 < x < 1140 and 300 < y < 600:
                    r, g, b = 200, 40, 160
                if abs(x - y * WIDTH // HEIGHT) < 6:
                    r, g, b = 255, 255, 0
            i = x * 3
            row[i], row[i + 1], row[i + 2] = _clamp(r), _clamp(g), _clamp(b)
        rows.append(bytes(row))
    return rows


def overlay_rows(kind):
    """640x360 RGBA overlay with real alpha edges (soft disc / ring)."""
    w, h = 640, 360
    rows = []
    for y in range(h):
        row = bytearray(w * 4)
        for x in range(w):
            if kind == "disc":
                d = math.hypot(x - 320, y - 180)
                a = _clamp(255 - max(0.0, d - 120) * 4)
                r, g, b = 255, 120, 0
                if d < 60:
                    r, g, b = 255, 230, 0
            else:                # "ring": annulus + crosshair, semi alpha
                d = math.hypot(x - 320, y - 180)
                a = 200 if 90 < d < 150 else 0
                if abs(x - 320) < 4 or abs(y - 180) < 4:
                    a = 160
                r, g, b = 0, 200, 255
            i = x * 4
            row[i], row[i + 1], row[i + 2], row[i + 3] = r, g, b, a
        rows.append(bytes(row))
    return rows


def luma_rows():
    """1280x720 grayscale wipe map: left dark -> right bright, with a
    sinusoidal vertical wobble so the wipe edge is not a straight line."""
    rows = []
    for y in range(HEIGHT):
        wobble = 60 * math.sin(y / HEIGHT * math.pi * 4)
        row = bytearray(WIDTH)
        for x in range(WIDTH):
            row[x] = _clamp((x + wobble) / WIDTH * 255)
        rows.append(bytes(row))
    return rows


def write_wav(path, kind):
    """5 s stereo 48 kHz 16-bit WAV, sample-exact deterministic.

    kind "sweep": sine sweeping 110->880 Hz (L) / 880->110 Hz (R) with
    per-second amplitude steps -- exercises resampling, panning, gain
    keyframes and crossfades with an easily analysable signal.
    kind "pulse": 440/660 Hz chord gated in 0.1 s pulses + deterministic
    LCG noise bursts once per second -- exercises mixing, fades and
    peak levels.  The LCG is seeded with a fixed constant."""
    frames = SAMPLE_RATE * 5
    data = bytearray()
    state = 0x16BEF16  # fixed LCG seed
    phase_l = phase_r = 0.0
    for n in range(frames):
        t = n / SAMPLE_RATE
        sec = int(t)
        if kind == "sweep":
            fl = 110.0 * (8.0 ** (t / 5.0))
            fr = 880.0 / (8.0 ** (t / 5.0))
            phase_l += 2 * math.pi * fl / SAMPLE_RATE
            phase_r += 2 * math.pi * fr / SAMPLE_RATE
            amp = 0.25 + 0.1 * sec
            left = amp * math.sin(phase_l)
            right = amp * math.sin(phase_r)
        else:
            gate = 1.0 if (t % 0.2) < 0.1 else 0.15
            tone = 0.3 * math.sin(2 * math.pi * 440 * t) \
                + 0.2 * math.sin(2 * math.pi * 660 * t)
            state = (1103515245 * state + 12345) & 0x7FFFFFFF
            noise = (state / 0x40000000 - 1.0) * 0.35 \
                if (t % 1.0) < 0.08 else 0.0
            left = gate * tone + noise
            right = gate * tone * 0.8 - noise
        # 5 ms raised-cosine edges: no clicks at clip boundaries.
        edge = min(1.0, n / 240.0, (frames - n) / 240.0)
        for s in (left, right):
            v = int(max(-1.0, min(1.0, s * edge)) * 32767)
            data += struct.pack("<h", v)
    with wave.open(path, "wb") as wav:
        wav.setnchannels(2)
        wav.setsampwidth(2)
        wav.setframerate(SAMPLE_RATE)
        wav.writeframes(bytes(data))


def title_xml(text, sub, x, y, size, color):
    """kdenlivetitle document (same shape as data/titles/*.kdenlivetitle
    and the title XML built in tests/filetest.cpp)."""
    return (
        '<kdenlivetitle duration="%d" LC_NUMERIC="C" width="%d" '
        'height="%d" out="%d">\n'
        ' <item type="QGraphicsTextItem" z-index="0">\n'
        '  <position x="%d" y="%d">\n'
        '   <transform>1,0,0,0,1,0,0,0,1</transform>\n'
        '  </position>\n'
        '  <content shadow="0;#64000000;3;3;3" font-underline="0" '
        'font-outline-color="0,0,0,255" font="DejaVu Sans" '
        'letter-spacing="0" font-pixel-size="%d" font-italic="0" '
        'alignment="0" font-weight="75" font-outline="3" '
        'font-color="%s">%s</content>\n'
        ' </item>\n'
        ' <item type="QGraphicsTextItem" z-index="1">\n'
        '  <position x="%d" y="%d">\n'
        '   <transform>1,0,0,0,1,0,0,0,1</transform>\n'
        '  </position>\n'
        '  <content font-underline="0" font-outline-color="0,0,0,255" '
        'font="DejaVu Sans" letter-spacing="0" font-pixel-size="36" '
        'font-italic="1" alignment="0" font-weight="50" '
        'font-outline="2" font-color="255,255,255,255">%s</content>\n'
        ' </item>\n'
        ' <startviewport rect="0,0,%d,%d"/>\n'
        ' <endviewport rect="0,0,%d,%d"/>\n'
        ' <background color="0,0,0,0"/>\n'
        '</kdenlivetitle>\n'
        % (FRAMES, WIDTH, HEIGHT, FRAMES - 1, x, y, size, color, text,
           x, y + size + 24, sub, WIDTH, HEIGHT, WIDTH, HEIGHT))


MEDIA = [
    # (filename, generator) -- explicit list: order is part of the spec.
    ("bg_a.png", lambda p: write_png(p, WIDTH, HEIGHT, bg_rows("a"), 2)),
    ("bg_b.png", lambda p: write_png(p, WIDTH, HEIGHT, bg_rows("b"), 2)),
    ("bg_c.png", lambda p: write_png(p, WIDTH, HEIGHT, bg_rows("c"), 2)),
    ("bg_d.png", lambda p: write_png(p, WIDTH, HEIGHT, bg_rows("d"), 2)),
    ("overlay_disc.png",
     lambda p: write_png(p, 640, 360, overlay_rows("disc"), 6)),
    ("overlay_ring.png",
     lambda p: write_png(p, 640, 360, overlay_rows("ring"), 6)),
    ("luma_wipe.png", lambda p: write_png(p, WIDTH, HEIGHT, luma_rows(), 0)),
    ("tone_sweep.wav", lambda p: write_wav(p, "sweep")),
    ("tone_pulse.wav", lambda p: write_wav(p, "pulse")),
    ("title_main.kdenlivetitle",
     lambda p: _write_text(p, title_xml(
         "MCPLIVE BENCHMARK", "Fase 16 - golden frames", 300, 250, 84,
         "252,233,79,255"))),
    ("title_lower.kdenlivetitle",
     lambda p: _write_text(p, title_xml(
         "lower third", "blur + vignette + wipe", 70, 560, 54,
         "120,220,255,255"))),
    ("title_end.kdenlivetitle",
     lambda p: _write_text(p, title_xml(
         "END", "fade to black", 560, 290, 110, "255,255,255,255"))),
]


def _write_text(path, text):
    with open(path, "wb") as fh:
        fh.write(text.encode("utf-8"))


def generate_media(media_dir):
    os.makedirs(media_dir, exist_ok=True)
    hashes = {}
    for name, gen in MEDIA:
        path = os.path.join(media_dir, name)
        gen(path)
        with open(path, "rb") as fh:
            blob = fh.read()
        hashes[name] = (hashlib.md5(blob).hexdigest(), len(blob),
                        hashlib.sha256(blob).hexdigest())
    return hashes


# --------------------------------------------------------------------------
# Project XML.  Structure mirrors tests/dataset/test-keyframes.kdenlive
# (the newest dataset project): bin chains, timeline chain copies,
# per-track tractors with a main + mix playlist pair, one sequence
# tractor, main_bin, project tractor.
#
# Timeline (frames, 25 fps, total 0..124):
#   V3 titles : title_main 0-49 | title_lower 50-99 | title_end 100-124
#   V2 overlay: blank 0-24 | disc 25-74 | ring 75-124
#   V1 main   : bg_a 0-49, bg_b 37-74, bg_c 62-99, bg_d 87-124,
#               bg_a 112-124  (overlaps = same-track luma transitions,
#               alternating main/mix playlists)
#   A2 pulse  : 25-99 (two entries, same-track mix crossfade 62-74)
#   A1 sweep  : 0-124 (two entries, same-track mix crossfade 50-62)
# --------------------------------------------------------------------------
# bin clips: (key, file, clip_type, mlt_service, extra props)
CLIPS = [
    ("bg_a", "bg_a.png", 5, "avformat-novalidate"),
    ("bg_b", "bg_b.png", 5, "avformat-novalidate"),
    ("bg_c", "bg_c.png", 5, "avformat-novalidate"),
    ("bg_d", "bg_d.png", 5, "avformat-novalidate"),
    ("overlay_disc", "overlay_disc.png", 5, "avformat-novalidate"),
    ("overlay_ring", "overlay_ring.png", 5, "avformat-novalidate"),
    ("tone_sweep", "tone_sweep.wav", 1, "avformat-novalidate"),
    ("tone_pulse", "tone_pulse.wav", 1, "avformat-novalidate"),
    ("title_main", "title_main.kdenlivetitle", 6, "kdenlivetitle"),
    ("title_lower", "title_lower.kdenlivetitle", 6, "kdenlivetitle"),
    ("title_end", "title_end.kdenlivetitle", 6, "kdenlivetitle"),
]
CLIP_ID = {key: 10 + i for i, (key, *_rest) in enumerate(CLIPS)}


def esc(text):
    return (text.replace("&", "&amp;").replace("<", "&lt;")
            .replace(">", "&gt;"))


def props(pairs, indent):
    out = []
    for name, value in pairs:
        if value == "":
            out.append('%s<property name="%s"/>' % (indent, name))
        else:
            out.append('%s<property name="%s">%s</property>'
                       % (indent, name, esc(str(value))))
    return out


def chain_xml(chain_id, key, hashes, timeline_copy):
    fname = dict((k, f) for k, f, _t, _s in CLIPS)[key]
    ctype = dict((k, t) for k, _f, t, _s in CLIPS)[key]
    service = dict((k, s) for k, _f, _t, s in CLIPS)[key]
    md5, size, _sha = hashes[fname]
    pairs = [
        ("length", FRAMES),
        ("eof", "pause"),
        ("resource", "media/" + fname),
        ("mlt_service", service),
        ("seekable", 1),
        ("kdenlive:clipname", key),
        ("kdenlive:clip_type", ctype),
        ("kdenlive:producer_type", ctype),
        ("kdenlive:folderid", -1),
        ("kdenlive:id", CLIP_ID[key]),
        ("kdenlive:file_size", size),
        ("kdenlive:file_hash", md5),
        ("kdenlive:duration", tc(FRAMES)),
    ]
    if ctype == 5:      # image
        pairs += [("meta.media.nb_streams", 1),
                  ("meta.media.0.stream.type", "video"),
                  ("meta.media.width", 640 if "overlay" in key else WIDTH),
                  ("meta.media.height", 360 if "overlay" in key else HEIGHT),
                  ("aspect_ratio", 1)]
    elif ctype == 1:    # audio
        pairs += [("meta.media.nb_streams", 1),
                  ("meta.media.0.stream.type", "audio"),
                  ("meta.media.0.codec.sample_rate", SAMPLE_RATE),
                  ("meta.media.0.codec.channels", 2)]
    if timeline_copy:
        pairs.append(("xml", "was here"))
    lines = [' <chain id="%s" out="%s">' % (chain_id, tc(FRAMES - 1))]
    lines += props(pairs, "  ")
    lines.append(" </chain>")
    return lines


def filter_xml(fid, service, kdenlive_id, pairs, indent="   "):
    lines = ['%s<filter id="%s">' % (indent, fid)]
    lines += props(pairs + [("mlt_service", service),
                            ("kdenlive_id", kdenlive_id),
                            ("kdenlive:collapsed", 0)], indent + " ")
    lines.append("%s</filter>" % indent)
    return lines


# --- effect stacks per timeline entry -------------------------------------
# Filter ids are assigned sequentially in build order (deterministic).
class Ids:
    def __init__(self):
        self.filter = 0
        self.transition = 0

    def f(self):
        self.filter += 1
        return "filter%d" % (self.filter - 1)

    def t(self):
        self.transition += 1
        return "transition%d" % (self.transition - 1)


def entry_xml(ids, chain_id, key, start, end, filters):
    """Playlist entry; in/out are source frames (clips are 125 frames,
    entries use the slice matching their timeline position so image
    'time' and audio phase stay aligned with the timeline)."""
    lines = ['  <entry producer="%s" in="%s" out="%s">'
             % (chain_id, tc(start), tc(end))]
    lines += props([("kdenlive:id", CLIP_ID[key])], "   ")
    for service, kid, pairs in filters:
        lines += filter_xml(ids.f(), service, kid, pairs)
    lines.append("  </entry>")
    return lines


def blank(frames):
    return ['  <blank length="%s"/>' % tc(frames)]


def internal_audio_filters(ids):
    """volume/panner/audiolevel trio Kdenlive adds to audio tracks."""
    lines = []
    for service, pairs in [
            ("volume", [("window", 75), ("max_gain", "20dB"),
                        ("internal_added", 237), ("disable", 1)]),
            ("panner", [("channel", -1), ("internal_added", 237),
                        ("start", "0.5"), ("disable", 1)]),
            ("audiolevel", [("iec_scale", 0), ("dbpeak", 1),
                            ("disable", 1)])]:
        lines.append('  <filter id="%s">' % ids.f())
        lines += props(pairs[:1] + [("mlt_service", service)] + pairs[1:],
                       "   ")
        lines.append("  </filter>")
    return lines


def track_tractor(ids, tid, audio, playlists, transitions):
    lines = [' <tractor id="%s" in="00:00:00.000" out="%s">'
             % (tid, tc(FRAMES - 1))]
    pairs = ([("kdenlive:audio_track", 1)] if audio else []) + [
        ("kdenlive:trackheight", 67), ("kdenlive:timeline_active", 1),
        ("kdenlive:collapsed", 0), ("kdenlive:thumbs_format", ""),
        ("kdenlive:audio_rec", "")]
    lines += props(pairs, "  ")
    hide = "video" if audio else "audio"
    for pid in playlists:
        lines.append('  <track hide="%s" producer="%s"/>' % (hide, pid))
    for start, end, service, kid, pairs in transitions:
        lines.append('  <transition id="%s" in="%s" out="%s">'
                     % (ids.t(), tc(start), tc(end)))
        lines += props([("a_track", 0), ("b_track", 1)] + pairs
                       + [("mlt_service", service), ("kdenlive_id", kid)],
                       "   ")
        lines.append("  </transition>")
    if audio:
        lines += internal_audio_filters(ids)
    lines.append(" </tractor>")
    return lines


def luma_transition(resource, softness, reverse):
    return [("factory", "loader"), ("resource", resource),
            ("softness", softness), ("alpha_over", 1),
            ("invert", 0), ("reverse", reverse)]


def build_project(hashes):
    ids = Ids()
    L = []
    L.append("<?xml version='1.0' encoding='utf-8'?>")
    L.append('<mlt LC_NUMERIC="C" producer="main_bin" version="%s" root="">'
             % MLT_VERSION)
    L.append(' <profile frame_rate_num="25" sample_aspect_num="1" '
             'display_aspect_den="9" colorspace="709" progressive="1" '
             'description="HD 720p 25 fps" display_aspect_num="16" '
             'frame_rate_den="1" width="1280" height="720" '
             'sample_aspect_den="1"/>')

    # Bin chains.
    for key, _f, _t, _s in CLIPS:
        L += chain_xml("chain_bin_" + key, key, hashes, False)

    # Black background producer (as in every dataset project).
    L.append(' <producer id="black_track" in="00:00:00.000" out="%s">'
             % tc(FRAMES - 1))
    L += props([("length", 2147483647), ("eof", "continue"),
                ("resource", "black"), ("aspect_ratio", 1),
                ("mlt_service", "color"), ("mlt_image_format", "rgba"),
                ("set.test_audio", 0)], "  ")
    L.append(" </producer>")

    # Timeline chain copies: one per (track, entry) so entries never
    # share a producer instance.
    tl_chains = {}

    def tl_chain(track, key, n):
        cid = "chain_%s_%s_%d" % (track, key, n)
        tl_chains[cid] = key
        return cid

    # --- A1: sweep 0-124, crossfade with itself 50-62 -------------------
    a1_main = (blank(0)[:0]
               + entry_xml(ids, tl_chain("a1", "tone_sweep", 0),
                           "tone_sweep", 0, 62, [
                               ("volume", "fadein",
                                [("in", 0), ("out", 12), ("gain", 0),
                                 ("end", 1)]),
                               ("volume", "volume",
                                [("level", anim([(0, 0), (25, -6),
                                                  (50, 3), (62, 0)]))]),
                           ])
               + blank(62))
    a1_mix = (blank(50)
              + entry_xml(ids, tl_chain("a1", "tone_sweep", 1),
                          "tone_sweep", 50, 124, [
                              ("panner", "audiopan",
                               [("channel", 0),
                                ("start", anim([(0, "0.1"), (37, "0.9"),
                                                 (74, "0.5")]))]),
                              ("volume", "fadeout",
                               [("in", 112), ("out", 124), ("gain", 1),
                                ("end", 0)]),
                          ]))
    # --- A2: pulse 25-99, crossfade 62-74 --------------------------------
    a2_main = (blank(25)
               + entry_xml(ids, tl_chain("a2", "tone_pulse", 0),
                           "tone_pulse", 25, 74, [
                               ("volume", "gain", [("gain", "0.8")]),
                               ("volume", "fadein",
                                [("in", 25), ("out", 31), ("gain", 0),
                                 ("end", 1)]),
                           ])
               + blank(50))
    a2_mix = (blank(62)
              + entry_xml(ids, tl_chain("a2", "tone_pulse", 1),
                          "tone_pulse", 62, 99, [
                              ("panner", "audiopan",
                               [("channel", 0),
                                ("start", anim([(0, "0.9"), (37, "0.1")]))]),
                              ("volume", "fadeout",
                               [("in", 87), ("out", 99), ("gain", 1),
                                ("end", 0)]),
                          ])
              + blank(25))

    # --- V1: backgrounds with same-track luma transitions ---------------
    v1_main = (
        entry_xml(ids, tl_chain("v1", "bg_a", 0), "bg_a", 0, 49, [
            ("brightness", "fade_from_black",
             [("in", 0), ("out", 12),
              ("level", anim([(0, 0), (12, 1)])),
              ("alpha", anim([(0, 0), (12, 1)]))]),
            ("brightness", "brightness",
             [("level", anim([(0, 1), (12, "1.35"), (24, "0.85"),
                               (37, 1)]))]),
        ])
        + blank(12)                                   # 50-61: bg_b alone
        + entry_xml(ids, tl_chain("v1", "bg_c", 0), "bg_c", 62, 99, [
            ("box_blur", "box_blur",
             [("hradius", anim([(0, 0), (12, "1.5"), (25, 0)])),
              ("vradius", anim([(0, 0), (12, "1.5"), (25, 0)])),
              ("preserve_alpha", 0)]),
            ("vignette", "vignette",
             [("mode", 0), ("radius", "0.65"), ("smooth", "0.8"),
              ("opacity", anim([(0, 0), (18, "0.55"), (37, "0.2")]))]),
        ])
        + blank(12)                                   # 100-111: bg_d alone
        + entry_xml(ids, tl_chain("v1", "bg_a", 1), "bg_a", 112, 124, [
            ("affine", "pan_zoom",
             [("transition.rect",
               anim([(0, "0 0 1280 720"), (12, "-96 -54 1472 828")])),
              ("transition.distort", 0), ("use_normalised", 0),
              ("producer.resource", "0x00000000"),
              ("transition.repeat_off", 1), ("transition.mirror_off", 1)]),
            ("brightness", "fade_to_black",
             [("in", 112), ("out", 124),
              ("level", anim([(0, 1), (12, 0)])),
              ("alpha", anim([(0, 1), (12, 0)]))]),
        ]))
    v1_mix = (
        blank(37)
        + entry_xml(ids, tl_chain("v1", "bg_b", 0), "bg_b", 37, 74, [
            ("sepia", "sepia",
             [("u", anim([(0, 75), (18, 110), (37, 75)])),
              ("v", anim([(0, 150), (18, 120), (37, 150)]))]),
            ("gamma", "gamma",
             [("gamma", anim([(0, 1), (18, "1.6"), (37, 1)]))]),
        ])
        + blank(12)                                   # 75-86: bg_c alone
        + entry_xml(ids, tl_chain("v1", "bg_d", 0), "bg_d", 87, 124, [
            ("invert", "invert", []),
            ("brightness", "brightness",
             [("level", anim([(0, 1), (12, "0.7"), (25, "1.2"),
                               (37, 1)]))]),
        ]))

    # --- V2: alpha overlays, PiP transform + rotation --------------------
    v2_main = (
        blank(25)
        + entry_xml(ids, tl_chain("v2", "overlay_disc", 0),
                    "overlay_disc", 25, 74, [
                        ("qtblend", "qtblend",
                         [("rect", anim([
                             (0, "820 40 400 225 0"),
                             (12, "820 40 400 225 1"),
                             (37, "60 420 400 225 1"),
                             (49, "60 420 400 225 0")])),
                          ("rotation", anim([(0, 0), (49, 25)])),
                          ("compositing", 0), ("distort", 0),
                          ("rotate_center", 1)]),
                        ("dynamictext", "dynamictext",
                         [("geometry", "40 620 500 80"),
                          ("family", "DejaVu Sans"), ("size", 44),
                          ("weight", 700), ("fgcolour", "0xffffffff"),
                          ("bgcolour", "0x00000080"),
                          ("olcolour", "0x000000ff"), ("outline", 2),
                          ("halign", "left"), ("valign", "middle"),
                          ("opacity", 1),
                          ("argument", "frame #frame# / 125")]),
                    ])
        + entry_xml(ids, tl_chain("v2", "overlay_ring", 0),
                    "overlay_ring", 75, 124, [
                        ("qtblend", "qtblend",
                         [("rect", anim([
                             (0, "440 180 400 225 1"),
                             (24, "340 130 600 338 1"),
                             (49, "440 180 400 225 0.35")])),
                          ("rotation", anim([(0, -30), (24, 0),
                                              (49, 30)])),
                          ("compositing", 0), ("distort", 0),
                          ("rotate_center", 1)]),
                    ]))
    v2_mix = blank(FRAMES)

    # --- V3: titles -------------------------------------------------------
    v3_main = (
        entry_xml(ids, tl_chain("v3", "title_main", 0), "title_main",
                  0, 49, [
                      ("qtblend", "qtblend",
                       [("rect", anim([
                           (0, "0 90 1280 720 0"),
                           (12, "0 0 1280 720 1"),
                           (37, "0 0 1280 720 1"),
                           (49, "0 -60 1280 720 0")])),
                        ("rotation", 0), ("compositing", 0),
                        ("distort", 0), ("rotate_center", 1)]),
                  ])
        + entry_xml(ids, tl_chain("v3", "title_lower", 0), "title_lower",
                    50, 99, [
                        ("qtblend", "qtblend",
                         [("rect", anim([
                             (0, "-160 0 1280 720 0"),
                             (10, "0 0 1280 720 1"),
                             (49, "0 0 1280 720 1")])),
                          ("rotation", 0), ("compositing", 0),
                          ("distort", 0), ("rotate_center", 1)]),
                    ])
        + entry_xml(ids, tl_chain("v3", "title_end", 0), "title_end",
                    100, 124, [
                        ("qtblend", "qtblend",
                         [("rect", anim([
                             (0, "320 180 640 360 0"),
                             (12, "0 0 1280 720 1"),
                             (24, "0 0 1280 720 1")])),
                          ("rotation", anim([(0, -8), (12, 0)])),
                          ("compositing", 0), ("distort", 0),
                          ("rotate_center", 1)]),
                    ]))
    v3_mix = blank(FRAMES)

    # Timeline chain copies (before the playlists that reference them).
    for cid in sorted(tl_chains):
        L += chain_xml(cid, tl_chains[cid], hashes, True)

    playlists = [
        ("playlist_a1_main", True, a1_main), ("playlist_a1_mix", True, a1_mix),
        ("playlist_a2_main", True, a2_main), ("playlist_a2_mix", True, a2_mix),
        ("playlist_v1_main", False, v1_main), ("playlist_v1_mix", False, v1_mix),
        ("playlist_v2_main", False, v2_main), ("playlist_v2_mix", False, v2_mix),
        ("playlist_v3_main", False, v3_main), ("playlist_v3_mix", False, v3_mix),
    ]
    for pid, audio, body in playlists:
        L.append(' <playlist id="%s">' % pid)
        if audio:
            L += props([("kdenlive:audio_track", 1)], "  ")
        L += body
        L.append(" </playlist>")

    # Track tractors.  Same-track transitions live here (mix for audio
    # crossfades, luma for video), exactly like test-mix.kdenlive.
    L += track_tractor(ids, "tractor_a1", True,
                       ["playlist_a1_main", "playlist_a1_mix"],
                       [(50, 62, "mix", "mix",
                         [("internal_added", 237), ("always_active", 1),
                          ("accepts_blanks", 1), ("sum", 1)])])
    L += track_tractor(ids, "tractor_a2", True,
                       ["playlist_a2_main", "playlist_a2_mix"],
                       [(62, 74, "mix", "mix",
                         [("internal_added", 237), ("always_active", 1),
                          ("accepts_blanks", 1), ("sum", 1)])])
    L += track_tractor(ids, "tractor_v1", False,
                       ["playlist_v1_main", "playlist_v1_mix"],
                       [(37, 49, "luma", "dissolve",
                         luma_transition("", "0.15", 0)),
                        (62, 74, "luma", "luma",
                         luma_transition("media/luma_wipe.png", "0.25", 0)),
                        (87, 99, "luma", "dissolve",
                         luma_transition("", "0.1", 1)),
                        (112, 124, "luma", "luma",
                         luma_transition("media/luma_wipe.png", "0.6", 1))])
    L += track_tractor(ids, "tractor_v2", False,
                       ["playlist_v2_main", "playlist_v2_mix"], [])
    L += track_tractor(ids, "tractor_v3", False,
                       ["playlist_v3_main", "playlist_v3_mix"], [])

    # Sequence tractor: black + A1 + A2 + V1 + V2 + V3, mix for audio,
    # qtblend alpha compositing for video (bottom to top).
    L.append(' <tractor id="tractor_sequence" in="00:00:00.000" out="%s">'
             % tc(FRAMES - 1))
    L += props([
        ("kdenlive:duration", "00:00:05:00"),
        ("kdenlive:maxduration", FRAMES),
        ("kdenlive:clipname", "Benchmark 5s"),
        ("kdenlive:description", "Fase 16 render benchmark / golden frames"),
        ("kdenlive:uuid", SEQUENCE_UUID),
        ("kdenlive:producer_type", 17),
        ("kdenlive:id", 2),
        ("kdenlive:clip_type", 17),
        ("kdenlive:folderid", 2),
        ("kdenlive:sequenceproperties.activeTrack", 4),
        ("kdenlive:sequenceproperties.audioChannels", 2),
        ("kdenlive:sequenceproperties.audioTarget", 1),
        ("kdenlive:sequenceproperties.disablepreview", 0),
        ("kdenlive:sequenceproperties.documentuuid", SEQUENCE_UUID),
        ("kdenlive:sequenceproperties.hasAudio", 1),
        ("kdenlive:sequenceproperties.hasVideo", 1),
        ("kdenlive:sequenceproperties.position", 0),
        ("kdenlive:sequenceproperties.scrollPos", 0),
        ("kdenlive:sequenceproperties.tracks", 5),
        ("kdenlive:sequenceproperties.tracksCount", 5),
        ("kdenlive:sequenceproperties.verticalzoom", 1),
        ("kdenlive:sequenceproperties.videoTarget", 4),
        ("kdenlive:sequenceproperties.zonein", 0),
        ("kdenlive:sequenceproperties.zoneout", FRAMES - 1),
        ("kdenlive:sequenceproperties.zoom", 7),
        ("kdenlive:sequenceproperties.groups", "[\n]\n"),
        ("kdenlive:sequenceproperties.guides", "[\n]\n"),
    ], "  ")
    for pid in ["black_track", "tractor_a1", "tractor_a2", "tractor_v1",
                "tractor_v2", "tractor_v3"]:
        L.append('  <track producer="%s"/>' % pid)
    for b_track in (1, 2):      # audio mix over black
        L.append('  <transition id="%s">' % ids.t())
        L += props([("a_track", 0), ("b_track", b_track),
                    ("mlt_service", "mix"), ("kdenlive_id", "mix"),
                    ("internal_added", 237), ("always_active", 1),
                    ("accepts_blanks", 1), ("sum", 1)], "   ")
        L.append("  </transition>")
    for b_track in (3, 4, 5):   # video alpha compositing over black
        L.append('  <transition id="%s">' % ids.t())
        L += props([("a_track", 0), ("b_track", b_track),
                    ("compositing", 0), ("distort", 0),
                    ("rotate_center", 0), ("mlt_service", "qtblend"),
                    ("always_active", 1), ("internal_added", 237)], "   ")
        L.append("  </transition>")
    L += internal_audio_filters(ids)
    L.append(" </tractor>")

    # main_bin with document properties.
    L.append(' <playlist id="main_bin">')
    L += props([
        ("kdenlive:folder.-1.2", "Sequences"),
        ("kdenlive:docproperties.activetimeline", SEQUENCE_UUID),
        ("kdenlive:docproperties.audioChannels", 2),
        ("kdenlive:docproperties.browserurl", ""),
        ("kdenlive:docproperties.compositing", 1),
        ("kdenlive:docproperties.documentid", DOCUMENT_ID),
        ("kdenlive:docproperties.enableTimelineZone", 0),
        ("kdenlive:docproperties.enableexternalproxy", 0),
        ("kdenlive:docproperties.enableproxy", 0),
        ("kdenlive:docproperties.externalproxyparams", ""),
        ("kdenlive:docproperties.generateimageproxy", 0),
        ("kdenlive:docproperties.generateproxy", 0),
        ("kdenlive:docproperties.kdenliveversion", KDENLIVE_VERSION),
        ("kdenlive:docproperties.opensequences", SEQUENCE_UUID),
        ("kdenlive:docproperties.previewextension", ""),
        ("kdenlive:docproperties.previewparameters", ""),
        ("kdenlive:docproperties.profile", "atsc_720p_25"),
        ("kdenlive:docproperties.proxyextension", ""),
        ("kdenlive:docproperties.proxyimageminsize", 2000),
        ("kdenlive:docproperties.proxyimagesize", 800),
        ("kdenlive:docproperties.proxyminsize", 1000),
        ("kdenlive:docproperties.proxyparams", ""),
        ("kdenlive:docproperties.proxyresize", 640),
        ("kdenlive:docproperties.seekOffset", 30000),
        ("kdenlive:docproperties.uuid", SEQUENCE_UUID),
        ("kdenlive:docproperties.version", "1.1"),
        ("kdenlive:expandedFolders", ""),
        ("kdenlive:binZoom", 5),
        ("kdenlive:documentnotes",
         "Fase 16 benchmark: generated by gen_project.py, do not edit "
         "by hand; regenerate instead."),
        ("xml_retain", 1),
    ], "  ")
    for key, _f, _t, _s in CLIPS:
        L.append('  <entry producer="chain_bin_%s" in="00:00:00.000" '
                 'out="%s"/>' % (key, tc(FRAMES - 1)))
    L.append('  <entry producer="tractor_sequence" in="00:00:00.000" '
             'out="%s"/>' % tc(FRAMES - 1))
    L.append(" </playlist>")

    L.append(' <tractor id="tractor_project" in="00:00:00.000" out="%s">'
             % tc(FRAMES - 1))
    L += props([("kdenlive:projectTractor", 1)], "  ")
    L.append('  <track producer="tractor_sequence" in="00:00:00.000" '
             'out="%s"/>' % tc(FRAMES - 1))
    L.append(" </tractor>")
    L.append("</mlt>")
    return "\n".join(L) + "\n"


def generate(out_dir):
    hashes = generate_media(os.path.join(out_dir, "media"))
    project = build_project(hashes)
    path = os.path.join(out_dir, "benchmark.kdenlive")
    with open(path, "wb") as fh:
        fh.write(project.encode("utf-8"))
    return hashes, project


# --------------------------------------------------------------------------
# Validation (--check).  Pure stdlib; does not need melt/Kdenlive.
# --------------------------------------------------------------------------
def parse_tc(text):
    hh, mm, rest = text.split(":")
    ss, ms = rest.split(".")
    total_ms = ((int(hh) * 60 + int(mm)) * 60 + int(ss)) * 1000 + int(ms)
    assert total_ms * FPS % 1000 == 0, "timecode off frame grid: " + text
    return total_ms * FPS // 1000


def check(out_dir):
    errors = []

    def expect(cond, msg):
        if not cond:
            errors.append(msg)

    # 1. Determinism: regenerate elsewhere, compare every byte.
    with tempfile.TemporaryDirectory() as tmp:
        generate(tmp)
        for name in ["benchmark.kdenlive"] + \
                ["media/" + n for n, _g in MEDIA]:
            with open(os.path.join(out_dir, name), "rb") as fh:
                a = fh.read()
            with open(os.path.join(tmp, name), "rb") as fh:
                b = fh.read()
            expect(a == b, "non-deterministic output: " + name)

    # 2. Project structure.
    tree = ET.parse(os.path.join(out_dir, "benchmark.kdenlive"))
    root = tree.getroot()
    expect(root.tag == "mlt" and root.get("producer") == "main_bin",
           "root <mlt producer=main_bin> missing")
    prof = root.find("profile")
    expect(prof is not None and prof.get("width") == "1280"
           and prof.get("height") == "720"
           and prof.get("frame_rate_num") == "25"
           and prof.get("frame_rate_den") == "1",
           "profile is not 1280x720 @ 25 fps")

    ids = {}
    for el in root.iter():
        if el.get("id"):
            expect(el.get("id") not in ids, "duplicate id " + el.get("id"))
            ids[el.get("id")] = el
    for el in root.iter():
        for attr in ("producer",):
            ref = el.get(attr)
            if ref and el.tag in ("entry", "track"):
                expect(ref in ids, "dangling %s reference %s"
                       % (el.tag, ref))

    # 3. Every playlist covers exactly 125 frames; sequence ends at 124.
    for pl in root.iter("playlist"):
        if pl.get("id") == "main_bin":
            continue
        total = 0
        for child in pl:
            if child.tag == "blank":
                total += parse_tc(child.get("length"))
            elif child.tag == "entry":
                total += parse_tc(child.get("out")) \
                    - parse_tc(child.get("in")) + 1
        expect(total == FRAMES,
               "%s covers %d frames, expected %d"
               % (pl.get("id"), total, FRAMES))
    seq = ids["tractor_sequence"]
    expect(parse_tc(seq.get("out")) == FRAMES - 1,
           "sequence out is not frame 124")

    # 4. Coverage inventory: the benchmark must keep exercising these.
    services = {}
    for el in root.iter():
        if el.tag in ("filter", "transition"):
            for p in el.findall("property"):
                if p.get("name") == "mlt_service":
                    services[p.text] = services.get(p.text, 0) + 1
    for svc in ["brightness", "sepia", "gamma", "box_blur", "vignette",
                "invert", "affine", "qtblend", "dynamictext", "volume",
                "panner", "luma", "mix"]:
        expect(services.get(svc, 0) >= 1, "missing service " + svc)
    keyframed = sum(
        1 for p in root.iter("property")
        if p.text and ";" in p.text and "=" in p.text)
    expect(keyframed >= 20, "only %d keyframed properties" % keyframed)

    # 5. Media files exist, hashes recorded in the project match, WAV
    #    shape is exact, PNG signatures/dimensions are exact.
    for key, fname, _t, _s in CLIPS:
        path = os.path.join(out_dir, "media", fname)
        expect(os.path.isfile(path), "missing media " + fname)
        if not os.path.isfile(path):
            continue
        with open(path, "rb") as fh:
            blob = fh.read()
        chain = ids["chain_bin_" + key]
        recorded = {p.get("name"): p.text
                    for p in chain.findall("property")}
        expect(recorded.get("kdenlive:file_hash")
               == hashlib.md5(blob).hexdigest(),
               "file_hash mismatch for " + fname)
        expect(recorded.get("resource") == "media/" + fname,
               "resource path not relative for " + fname)
        if fname.endswith(".png"):
            expect(blob[:8] == b"\x89PNG\r\n\x1a\n", "bad PNG " + fname)
            w, h = struct.unpack(">II", blob[16:24])
            expect((w, h) in [(1280, 720), (640, 360)],
                   "bad PNG size %s %dx%d" % (fname, w, h))
        if fname.endswith(".wav"):
            with wave.open(path, "rb") as wav:
                expect(wav.getnchannels() == 2
                       and wav.getframerate() == SAMPLE_RATE
                       and wav.getnframes() == SAMPLE_RATE * 5,
                       "bad WAV shape " + fname)

    if errors:
        for e in errors:
            print("CHECK FAILED: " + e, file=sys.stderr)
        return 1
    print("check OK: deterministic, 125 frames @25fps 1280x720, "
          "%d filters/transitions services %s, %d keyframed properties"
          % (sum(services.values()),
             ",".join(sorted(services)), keyframed))
    return 0


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--out", default=os.path.dirname(
        os.path.abspath(__file__)),
        help="output directory (default: directory of this script)")
    ap.add_argument("--check", action="store_true",
                    help="validate existing output instead of writing "
                         "only (regenerates into a temp dir to compare)")
    args = ap.parse_args(argv)
    if args.check and os.path.isfile(
            os.path.join(args.out, "benchmark.kdenlive")):
        return check(args.out)
    hashes, _project = generate(args.out)
    for name, _gen in MEDIA:
        print("media/%-28s sha256=%s" % (name, hashes[name][2][:16]))
    print("benchmark.kdenlive written to %s" % args.out)
    if args.check:
        return check(args.out)
    return 0


if __name__ == "__main__":
    sys.exit(main())
