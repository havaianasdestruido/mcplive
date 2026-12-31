#!/usr/bin/env python3
"""mcplive Fase 23 / applets tipo B2 — geradores de projeto .kdenlive editável.

Três geradores (todos produzem XML MLT/Kdenlive editável na GUI, nenhum
renderiza vídeo):

  multicam     2+ ângulos sincronizados por áudio (correlação) ou offset manual
  intro-outro  template intro/outro (vídeo ou imagem) aplicado a um vídeo
  shorts       lote de shorts verticais 9:16, um projeto .kdenlive por short
  validate     valida estruturalmente um .kdenlive gerado (ou qualquer outro)

Pensado para agente fraco: CLI simples, --help em tudo, --json em todos os
subcomandos (saída legível por máquina em stdout; erro também em JSON quando
--json está presente). Só stdlib + ffprobe/ffmpeg no PATH (probe e sync).

Exemplos:
  mcplive_b2.py multicam --angle cam1.mp4 --angle cam2.mp4 --sync audio -o multi.kdenlive --json
  mcplive_b2.py multicam --angle a.mp4 --angle b.mp4 --offsets 0,-2.5 -o multi.kdenlive
  mcplive_b2.py intro-outro --intro intro.mp4 --video main.mp4 --outro outro.png -o final.kdenlive
  mcplive_b2.py shorts --input live.mp4 --segments 0-30,45-75 --out-dir shorts/ --json
  mcplive_b2.py validate multi.kdenlive --json
"""
from __future__ import annotations

import argparse
import array
import hashlib
import json
import math
import os
import subprocess
import sys
import uuid
import xml.etree.ElementTree as ET
from fractions import Fraction
from pathlib import Path

MLT_VERSION = "7.42.0"
KDENLIVE_VERSION = "27.03.70"  # versão observada nos projetos da Fase 8
IMAGE_EXTS = {".png", ".jpg", ".jpeg", ".webp", ".bmp", ".gif", ".tif", ".tiff"}
AUDIO_EXTS = {".wav", ".mp3", ".m4a", ".aac", ".ogg", ".opus", ".flac"}


class B2Error(Exception):
    pass


# --------------------------------------------------------------------------- #
# utilidades de tempo / probe
# --------------------------------------------------------------------------- #
def tc(seconds: float) -> str:
    """Segundos -> HH:MM:SS.mmm (formato MLT)."""
    if seconds < 0:
        seconds = 0.0
    ms = int(round(seconds * 1000))
    h, ms = divmod(ms, 3_600_000)
    m, ms = divmod(ms, 60_000)
    s, ms = divmod(ms, 1000)
    return f"{h:02d}:{m:02d}:{s:02d}.{ms:03d}"


def parse_time(value: str) -> float:
    """Aceita '12', '12.5', '1:30', '00:01:30.500' -> segundos."""
    value = value.strip()
    if not value:
        raise B2Error("tempo vazio")
    try:
        if ":" not in value:
            total = float(value)
        else:
            parts = value.split(":")
            if len(parts) > 3 or any(p.strip() == "" for p in parts):
                raise B2Error(f"tempo inválido: {value!r}")
            total = 0.0
            for p in parts:
                total = total * 60 + float(p)
    except ValueError:
        raise B2Error(f"tempo inválido: {value!r}")
    if not math.isfinite(total) or total < 0:
        raise B2Error(f"tempo inválido: {value!r} (precisa ser >= 0 e finito)")
    return total


def probe(path: Path) -> dict:
    """ffprobe -> {duration, width, height, fps, has_video, has_audio, is_image}."""
    if not path.is_file():
        raise B2Error(f"arquivo não encontrado: {path}")
    is_image = path.suffix.lower() in IMAGE_EXTS
    cmd = ["ffprobe", "-v", "error", "-show_format", "-show_streams",
           "-of", "json", str(path)]
    try:
        out = subprocess.run(cmd, capture_output=True, text=True, timeout=120)
    except FileNotFoundError:
        raise B2Error("ffprobe não encontrado no PATH (instale o ffmpeg)")
    if out.returncode != 0:
        raise B2Error(f"ffprobe falhou em {path}: {out.stderr.strip()[:300]}")
    data = json.loads(out.stdout or "{}")
    streams = data.get("streams", [])
    video = next((s for s in streams if s.get("codec_type") == "video"), None)
    audio = next((s for s in streams if s.get("codec_type") == "audio"), None)
    duration = None
    for src in (data.get("format", {}), video or {}, audio or {}):
        if src.get("duration"):
            duration = float(src["duration"])
            break
    fps = None
    if video:
        for key in ("avg_frame_rate", "r_frame_rate"):
            raw = video.get(key, "0/0")
            try:
                frac = Fraction(raw)
            except (ValueError, ZeroDivisionError):
                continue
            if frac > 0:
                fps = float(frac)
                break
    return {
        "path": path,
        "duration": duration,
        "width": int(video["width"]) if video and video.get("width") else None,
        "height": int(video["height"]) if video and video.get("height") else None,
        "fps": fps,
        "has_video": video is not None and not is_image,
        "has_audio": audio is not None,
        "is_image": is_image,
    }


def file_hash(path: Path) -> str:
    h = hashlib.md5()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def rel_resource(media: Path, project_dir: Path) -> str:
    """Caminho relativo ao projeto quando possível (projeto portátil)."""
    try:
        return os.path.relpath(media.resolve(), project_dir.resolve())
    except ValueError:
        return str(media.resolve())


# --------------------------------------------------------------------------- #
# sync por áudio: envelope de energia + correlação via FFT (stdlib)
# --------------------------------------------------------------------------- #
def _fft(a: list[complex], invert: bool) -> list[complex]:
    n = len(a)
    j = 0
    for i in range(1, n):
        bit = n >> 1
        while j & bit:
            j ^= bit
            bit >>= 1
        j |= bit
        if i < j:
            a[i], a[j] = a[j], a[i]
    length = 2
    while length <= n:
        ang = 2 * math.pi / length * (-1 if invert else 1)
        wlen = complex(math.cos(ang), math.sin(ang))
        for i in range(0, n, length):
            w = 1 + 0j
            half = length // 2
            for k in range(half):
                u = a[i + k]
                v = a[i + k + half] * w
                a[i + k] = u + v
                a[i + k + half] = u - v
                w *= wlen
        length <<= 1
    if invert:
        a = [x / n for x in a]
    return a


def _envelope(path: Path, rate: int = 8000, hop: int = 80,
              max_seconds: float = 600.0) -> list[float]:
    """RMS por janela de 10 ms do áudio mono (ffmpeg decodifica)."""
    cmd = ["ffmpeg", "-v", "error", "-i", str(path), "-t", str(max_seconds),
           "-vn", "-ac", "1", "-ar", str(rate), "-f", "s16le", "-"]
    try:
        out = subprocess.run(cmd, capture_output=True, timeout=600)
    except FileNotFoundError:
        raise B2Error("ffmpeg não encontrado no PATH")
    if out.returncode != 0 or len(out.stdout) < hop * 2:
        raise B2Error(f"não consegui decodificar áudio de {path} "
                      f"(tem trilha de áudio?) {out.stderr.decode(errors='replace')[:200]}")
    samples = array.array("h")
    samples.frombytes(out.stdout[: len(out.stdout) // 2 * 2])
    env = []
    for i in range(0, len(samples) - hop + 1, hop):
        acc = 0
        for s in samples[i:i + hop]:
            acc += s * s
        env.append(math.sqrt(acc / hop))
    mean = sum(env) / len(env)
    return [e - mean for e in env]  # remove DC p/ correlação não casar silêncio


def audio_lag_seconds(reference: Path, other: Path,
                      max_lag: float = 120.0) -> tuple[float, float]:
    """Retorna (lag, confiança 0..1).

    lag > 0  => o mesmo evento aparece `lag` s MAIS TARDE em `other`
                (other começou a gravar antes; para alinhar, corte o início
                dele / shift negativo).
    lag < 0  => evento aparece antes em `other` (shift positivo).
    Resolução do envelope: 10 ms.
    """
    if not math.isfinite(max_lag) or max_lag < 0:
        raise B2Error("--max-lag precisa ser >= 0 e finito")
    a = _envelope(reference)
    b = _envelope(other)
    if not any(a) or not any(b):
        return 0.0, 0.0  # silêncio: sem evento p/ alinhar, lag seria fantasma
    n = 1
    while n < len(a) + len(b):
        n <<= 1
    fa = _fft([complex(x, 0) for x in a] + [0j] * (n - len(a)), False)
    fb = _fft([complex(x, 0) for x in b] + [0j] * (n - len(b)), False)
    # correlação cruzada: IFFT(conj(FA) * FB)[k] = sum a[i] * b[i+k]
    corr = _fft([x.conjugate() * y for x, y in zip(fa, fb)], True)
    hop_s = 0.010
    # nunca além do comprimento dos envelopes (senão k % n dá wrap e
    # encontra um "pico" fantasma fora do áudio)
    max_k = min(int(max_lag / hop_s), len(a) - 1, len(b) - 1)
    best_k, best_v = 0, -1e30
    for k in range(-max_k, max_k + 1):
        v = corr[k % n].real
        if v > best_v:
            best_k, best_v = k, v
    norm = math.sqrt(sum(x * x for x in a) * sum(x * x for x in b))
    if norm == 0 or best_v <= 0:
        return 0.0, 0.0
    confidence = max(0.0, min(1.0, best_v / norm))
    return best_k * hop_s, confidence


# --------------------------------------------------------------------------- #
# construtor de projeto .kdenlive (estrutura espelhada dos projetos Fase 8)
# --------------------------------------------------------------------------- #
class Clip:
    """Um arquivo de mídia no bin. `info` vem de probe()."""

    _next_id = 4  # ids 0..3 reservados (black/sequência nos projetos reais)

    def __init__(self, info: dict, name: str | None = None):
        self.info = info
        self.path: Path = info["path"]
        self.name = name or self.path.stem
        self.kdenlive_id = Clip._next_id
        Clip._next_id += 1
        self.uuid = "{" + str(uuid.uuid5(
            uuid.NAMESPACE_URL, f"mcplive-b2:{self.path.resolve()}")) + "}"
        self._hash: str | None = None

    @property
    def duration(self) -> float:
        return self.info["duration"] or 0.0

    @property
    def clip_type(self) -> int:  # 0=AV/vídeo 1=áudio 2=imagem (observado)
        if self.info["is_image"]:
            return 2
        return 0 if self.info["has_video"] else 1


class Entry:
    """Clipe numa playlist: trecho [src_in, src_in+length) ou blank."""

    def __init__(self, clip: Clip | None, src_in: float = 0.0,
                 length: float = 0.0, filters: list[dict] | None = None):
        self.clip = clip
        self.src_in = src_in
        self.length = length
        self.filters = filters or []

    @staticmethod
    def blank(length: float) -> "Entry":
        return Entry(None, 0.0, length)


class Track:
    def __init__(self, kind: str, entries: list[Entry]):
        assert kind in ("video", "audio")
        self.kind = kind
        self.entries = entries

    @property
    def length(self) -> float:
        return sum(e.length for e in self.entries)


def _prop(parent: ET.Element, name: str, value) -> None:
    el = ET.SubElement(parent, "property", {"name": name})
    el.text = "" if value is None else str(value)


class ProjectBuilder:
    def __init__(self, width: int, height: int, fps: float,
                 sequence_name: str = "Sequence 1"):
        if width <= 0 or height <= 0 or not math.isfinite(fps) or fps <= 0:
            raise B2Error(f"perfil inválido: {width}x{height} @ {fps} fps")
        self.width, self.height, self.fps = width, height, fps
        self.sequence_name = sequence_name
        self.clips: list[Clip] = []
        self.audio_tracks: list[Track] = []   # de baixo p/ cima (A1, A2...)
        self.video_tracks: list[Track] = []   # de baixo p/ cima (V1, V2...)
        self._chain_seq = 0
        self._playlist_seq = 0
        self._tractor_seq = 0
        self._filter_seq = 0
        self.seq_uuid = "{" + str(uuid.uuid5(
            uuid.NAMESPACE_URL, f"mcplive-b2:seq:{sequence_name}:{width}x{height}")) + "}"

    def add_clip(self, info: dict, name: str | None = None) -> Clip:
        clip = Clip(info, name)
        self.clips.append(clip)
        return clip

    # -- peças ------------------------------------------------------------- #
    def _chain(self, root: ET.Element, clip: Clip, project_dir: Path,
               bin_copy: bool = False) -> str:
        cid = f"chain{self._chain_seq}"
        self._chain_seq += 1
        dur = clip.duration if not clip.info["is_image"] else 3600.0
        frames = max(1, int(round(dur * self.fps)))
        ch = ET.SubElement(root, "chain",
                           {"id": cid, "out": tc((frames - 1) / self.fps)})
        _prop(ch, "length", frames)
        _prop(ch, "eof", "pause")
        _prop(ch, "resource", rel_resource(clip.path, project_dir))
        if clip.info["is_image"]:
            _prop(ch, "ttl", int(round(self.fps)))
            _prop(ch, "aspect_ratio", 1)
            _prop(ch, "seekable", 1)
            _prop(ch, "mlt_service", "qimage")
        else:
            _prop(ch, "mlt_service", "avformat" if bin_copy else "avformat-novalidate")
            _prop(ch, "seekable", 1)
            _prop(ch, "audio_index", 0 if clip.info["has_audio"] else -1)
            _prop(ch, "video_index", 0 if clip.info["has_video"] else -1)
            if clip.info["has_audio"]:
                _prop(ch, "astream", 0)
        if clip.info["width"]:
            _prop(ch, "meta.media.width", clip.info["width"])
        if clip.info["height"]:
            _prop(ch, "meta.media.height", clip.info["height"])
        _prop(ch, "kdenlive:clipname", clip.name)
        _prop(ch, "kdenlive:folderid", -1)
        _prop(ch, "kdenlive:id", clip.kdenlive_id)
        _prop(ch, "kdenlive:control_uuid", clip.uuid)
        _prop(ch, "kdenlive:clip_type", clip.clip_type)
        _prop(ch, "kdenlive:file_size", clip.path.stat().st_size)
        if clip._hash is None:
            clip._hash = file_hash(clip.path)
        _prop(ch, "kdenlive:file_hash", clip._hash)
        return cid

    def _playlist(self, root: ET.Element, track: Track,
                  project_dir: Path) -> str:
        pid = f"playlist{self._playlist_seq}"
        self._playlist_seq += 1
        pl = ET.SubElement(root, "playlist", {"id": pid})
        if track.kind == "audio":
            _prop(pl, "kdenlive:audio_track", 1)
        for entry in track.entries:
            if not math.isfinite(entry.length) or entry.length < 0 or \
                    not math.isfinite(entry.src_in) or entry.src_in < 0:
                raise B2Error(f"trecho inválido na timeline: "
                              f"in={entry.src_in} length={entry.length}")
            if entry.length == 0:
                continue
            if entry.clip is None:
                ET.SubElement(pl, "blank", {"length": tc(entry.length)})
                continue
            chain_id = self._chain(root, entry.clip, project_dir)
            # chain precisa vir ANTES da playlist no documento: move p/ frente
            chain_el = root[-1]
            root.remove(chain_el)
            root.insert(list(root).index(pl), chain_el)
            in_f = int(round(entry.src_in * self.fps))
            len_f = max(1, int(round(entry.length * self.fps)))
            ent = ET.SubElement(pl, "entry", {
                "producer": chain_id,
                "in": tc(in_f / self.fps),
                "out": tc((in_f + len_f - 1) / self.fps),
            })
            _prop(ent, "kdenlive:id", entry.clip.kdenlive_id)
            for spec in entry.filters:
                self._filter(ent, spec, len_f)
        return pid

    def _filter(self, entry_el: ET.Element, spec: dict, len_frames: int) -> None:
        fid = f"filter{self._filter_seq}"
        self._filter_seq += 1
        fel = ET.SubElement(entry_el, "filter", {
            "id": fid, "in": tc(0), "out": tc((len_frames - 1) / self.fps)})
        for key, value in spec.items():
            _prop(fel, key, value)

    def _track_tractor(self, root: ET.Element, track: Track,
                       project_dir: Path, total: float) -> str:
        main_pid = self._playlist(root, track, project_dir)
        empty_pid = f"playlist{self._playlist_seq}"  # 2ª playlist (transições)
        self._playlist_seq += 1
        empty = ET.SubElement(root, "playlist", {"id": empty_pid})
        if track.kind == "audio":
            _prop(empty, "kdenlive:audio_track", 1)
        tid = f"tractor{self._tractor_seq}"
        self._tractor_seq += 1
        tr = ET.SubElement(root, "tractor", {
            "id": tid, "in": tc(0),
            "out": tc(max(0.0, total - 1 / self.fps))})
        if track.kind == "audio":
            _prop(tr, "kdenlive:audio_track", 1)
        _prop(tr, "kdenlive:trackheight", 100)
        _prop(tr, "kdenlive:timeline_active", 1)
        _prop(tr, "kdenlive:collapsed", 0)
        _prop(tr, "kdenlive:thumbs_format", "")
        _prop(tr, "kdenlive:audio_rec", "")
        hide = "video" if track.kind == "audio" else "audio"
        ET.SubElement(tr, "track", {"producer": main_pid, "hide": hide})
        ET.SubElement(tr, "track", {"producer": empty_pid, "hide": hide})
        return tid

    # -- documento --------------------------------------------------------- #
    def build(self, project_path: Path) -> dict:
        project_dir = project_path.parent
        total = max([t.length for t in self.audio_tracks + self.video_tracks]
                    + [1 / self.fps])
        total_f = max(1, int(round(total * self.fps)))
        total = total_f / self.fps

        root = ET.Element("mlt", {"LC_NUMERIC": "C", "producer": "main_bin",
                                  "version": MLT_VERSION})
        fps_frac = Fraction(self.fps).limit_denominator(1001)
        aspect = Fraction(self.width, self.height)
        ET.SubElement(root, "profile", {
            "colorspace": "709",
            "description": f"mcplive-b2 {self.width}x{self.height} {self.fps:g} fps",
            "display_aspect_den": str(aspect.denominator),
            "display_aspect_num": str(aspect.numerator),
            "frame_rate_den": str(fps_frac.denominator),
            "frame_rate_num": str(fps_frac.numerator),
            "height": str(self.height), "progressive": "1",
            "sample_aspect_den": "1", "sample_aspect_num": "1",
            "width": str(self.width),
        })
        # fundo preto (track 0 da sequência, como nos projetos reais)
        black = ET.SubElement(root, "producer", {
            "id": "producer0", "in": tc(0), "out": tc(total)})
        _prop(black, "length", 2147483647)
        _prop(black, "eof", "continue")
        _prop(black, "resource", "black")
        _prop(black, "aspect_ratio", 1)
        _prop(black, "mlt_service", "color")
        _prop(black, "kdenlive:playlistid", "black_track")
        _prop(black, "mlt_image_format", "rgba")
        _prop(black, "set.test_audio", 0)

        audio_ids = [self._track_tractor(root, t, project_dir, total)
                     for t in self.audio_tracks]
        video_ids = [self._track_tractor(root, t, project_dir, total)
                     for t in self.video_tracks]

        # sequência
        seq = ET.SubElement(root, "tractor", {
            "id": self.seq_uuid, "in": tc(0),
            "out": tc((total_f - 1) / self.fps)})
        n_tracks = len(audio_ids) + len(video_ids)
        for name, value in [
            ("kdenlive:uuid", self.seq_uuid),
            ("kdenlive:clipname", self.sequence_name),
            ("kdenlive:sequenceproperties.hasAudio", 1 if audio_ids else 0),
            ("kdenlive:sequenceproperties.hasVideo", 1 if video_ids else 0),
            ("kdenlive:sequenceproperties.activeTrack", 1),
            ("kdenlive:sequenceproperties.tracksCount", n_tracks),
            ("kdenlive:sequenceproperties.documentuuid", self.seq_uuid),
            ("kdenlive:control_uuid", self.seq_uuid),
            ("kdenlive:duration", tc(total)),
            ("kdenlive:maxduration", total_f),
            ("kdenlive:producer_type", 17),
            ("kdenlive:id", 3),
            ("kdenlive:clip_type", 0),
            ("kdenlive:file_size", 0),
            ("kdenlive:folderid", 2),
            ("kdenlive:sequenceproperties.audioTarget", 0),
            ("kdenlive:sequenceproperties.tracks", n_tracks),
            ("kdenlive:sequenceproperties.verticalzoom", 1),
            ("kdenlive:sequenceproperties.videoTarget", 1),
            ("kdenlive:sequenceproperties.zonein", 0),
            ("kdenlive:sequenceproperties.zoneout", total_f - 1),
            ("kdenlive:sequenceproperties.zoom", 8),
            ("kdenlive:sequenceproperties.groups", "[\n]"),
            ("kdenlive:sequenceproperties.guides", "[\n]"),
        ]:
            _prop(seq, name, value)
        ET.SubElement(seq, "track", {"producer": "producer0"})
        for tid in audio_ids + video_ids:
            ET.SubElement(seq, "track", {"producer": tid})
        # transições internas: qtblend p/ vídeo, mix p/ áudio (a_track=0=black)
        trans = 0
        for i in range(len(video_ids)):
            b = 1 + len(audio_ids) + i
            el = ET.SubElement(seq, "transition", {"id": f"transition{trans}"})
            trans += 1
            for k, v in [("a_track", 0), ("b_track", b), ("compositing", 0),
                         ("distort", 0), ("rotate_center", 0),
                         ("mlt_service", "qtblend"), ("kdenlive_id", "qtblend"),
                         ("internal_added", 237), ("always_active", 1)]:
                _prop(el, k, v)
        for i in range(len(audio_ids)):
            el = ET.SubElement(seq, "transition", {"id": f"transition{trans}"})
            trans += 1
            for k, v in [("a_track", 0), ("b_track", 1 + i),
                         ("duck_threshold", 0), ("duck_attenuation", -12),
                         ("duck_level", 0), ("duck_fade_in", 1500),
                         ("duck_fade_out", 250), ("prefix", ""),
                         ("mlt_service", "mix"), ("kdenlive_id", "mix"),
                         ("internal_added", 237), ("always_active", 1),
                         ("accepts_blanks", 1), ("sum", 1)]:
                _prop(el, k, v)

        # bin: cópia de cada clipe + sequência
        bin_ids = [(self._chain(root, c, project_dir, bin_copy=True), c)
                   for c in self.clips]
        main_bin = ET.SubElement(root, "playlist", {"id": "main_bin"})
        for name, value in [
            ("kdenlive:folder.-1.2", "Sequences"),
            ("kdenlive:sequenceFolder", 2),
            ("kdenlive:docproperties.audioChannels", 2),
            ("kdenlive:docproperties.binsort", 0),
            ("kdenlive:docproperties.documentid", 1798587856327),
            ("kdenlive:docproperties.enableproxy", 0),
            ("kdenlive:docproperties.kdenliveversion", KDENLIVE_VERSION),
            ("kdenlive:docproperties.patchversion", 1),
            ("kdenlive:docproperties.profile",
             f"custom_{self.width}x{self.height}_{self.fps:g}"),
            ("kdenlive:docproperties.seekOffset", 30000),
            ("kdenlive:docproperties.storagetype", 1),
            ("kdenlive:docproperties.uuid", self.seq_uuid),
            ("kdenlive:docproperties.version", "1.1"),
            ("kdenlive:docproperties.activetimeline", self.seq_uuid),
            ("kdenlive:docproperties.mcplive_b2", "generated-by-type-b2-applet"),
        ]:
            _prop(main_bin, name, value)
        ET.SubElement(main_bin, "entry", {
            "producer": self.seq_uuid, "in": tc(0), "out": tc(0)})
        for chain_id, clip in bin_ids:
            dur = clip.duration if not clip.info["is_image"] else 5.0
            frames = max(1, int(round(dur * self.fps)))
            ET.SubElement(main_bin, "entry", {
                "producer": chain_id, "in": tc(0),
                "out": tc((frames - 1) / self.fps)})

        proj = ET.SubElement(root, "tractor", {
            "id": f"tractor{self._tractor_seq}", "in": tc(0),
            "out": tc((total_f - 1) / self.fps)})
        _prop(proj, "kdenlive:projectTractor", 1)
        ET.SubElement(proj, "track", {
            "producer": self.seq_uuid, "in": tc(0),
            "out": tc((total_f - 1) / self.fps)})

        ET.indent(root, space=" ")
        project_path.parent.mkdir(parents=True, exist_ok=True)
        ET.ElementTree(root).write(project_path, encoding="utf-8",
                                   xml_declaration=True)
        return {"project": str(project_path), "duration_seconds": round(total, 3),
                "width": self.width, "height": self.height, "fps": self.fps,
                "audio_tracks": len(audio_ids), "video_tracks": len(video_ids),
                "clips_in_bin": len(self.clips)}


def check_output(path: Path, overwrite: bool) -> None:
    if path.exists() and not overwrite:
        raise B2Error(f"{path} já existe (use --overwrite)")


def profile_from(info: dict, width, height, fps) -> tuple[int, int, float]:
    w = width or info["width"] or 1920
    h = height or info["height"] or 1080
    f = fps or info["fps"] or 25.0
    if w <= 0 or h <= 0 or not math.isfinite(f) or f <= 0:
        raise B2Error(f"perfil inválido: {w}x{h} @ {f} fps")
    return int(w), int(h), float(f)


def fade_filters(fade_in: float, fade_out: float, length: float,
                 fps: float, has_audio: bool) -> list[dict]:
    """Fade de vídeo (brightness) + áudio (volume) como filtros do entry."""
    if fade_in <= 0 and fade_out <= 0:
        return []
    total_f = max(1, int(round(length * fps)))
    points = []
    if fade_in > 0:
        points.append((0, 0.0))
        points.append((min(total_f - 1, int(round(fade_in * fps))), 1.0))
    if fade_out > 0:
        start = max(0, total_f - 1 - int(round(fade_out * fps)))
        if not points or points[-1][0] < start:
            points.append((start, 1.0))
        points.append((total_f - 1, 0.0))
    if not points:
        points = [(0, 1.0)]
    spec_v = ";".join(f"{tc(fr / fps)}~={v:g}" for fr, v in points)
    filters = [{"mlt_service": "brightness", "kdenlive_id": "fadein" if fade_in else "fadeout",
                "level": spec_v, "alpha": 1}]
    if has_audio:
        filters.append({"mlt_service": "volume", "kdenlive_id": "fadein_audio",
                        "level": spec_v})
    return filters


def title_filter(text: str, width: int, height: int) -> dict:
    """Texto sobreposto (dynamictext do MLT) — experimental, ver REPORT."""
    size = max(24, height // 18)
    return {
        "mlt_service": "dynamictext", "kdenlive_id": "dynamictext",
        "geometry": f"0 {int(height * 0.78)} {width} {int(height * 0.18)} 1",
        "text": text, "fontfamily": "Sans", "size": size, "weight": 700,
        "fgcolour": "#ffffffff", "bgcolour": "#00000000",
        "olcolour": "#aa000000", "pad": 10, "halign": 1, "valign": 1,
    }


# --------------------------------------------------------------------------- #
# multicam
# --------------------------------------------------------------------------- #
def cmd_multicam(args) -> dict:
    angles = [Path(p) for p in args.angle]
    if len(angles) < 2:
        raise B2Error("multicam precisa de 2+ ângulos (--angle repetido)")
    infos = [probe(p) for p in angles]
    for info in infos:
        if not info["has_video"]:
            raise B2Error(f"ângulo sem vídeo: {info['path']}")
        if not info["duration"]:
            raise B2Error(f"duração desconhecida: {info['path']}")
    output = Path(args.output)
    check_output(output, args.overwrite)

    shifts = [0.0] * len(angles)
    sync_info = []
    if args.offsets:
        try:
            parts = [float(x) for x in args.offsets.split(",") if x.strip() != ""]
        except ValueError:
            raise B2Error(f"--offsets inválido: {args.offsets!r}")
        if not all(math.isfinite(x) for x in parts):
            raise B2Error("--offsets não aceita nan/inf")
        if len(parts) != len(angles):
            raise B2Error(f"--offsets tem {len(parts)} valores, "
                           f"mas são {len(angles)} ângulos")
        shifts = parts
        sync_info = [{"angle": str(p), "method": "manual", "shift_seconds": s}
                     for p, s in zip(angles, shifts)]
    elif args.sync == "audio":
        for i in range(1, len(angles)):
            if not infos[0]["has_audio"] or not infos[i]["has_audio"]:
                raise B2Error("--sync audio exige áudio em todos os ângulos; "
                              "use --offsets manual")
            lag, conf = audio_lag_seconds(angles[0], angles[i],
                                          max_lag=args.max_lag)
            # evento aparece `lag` s mais tarde no ângulo i => ele começou
            # antes => para alinhar, corta o início (shift negativo)
            shifts[i] = -lag
            item = {"angle": str(angles[i]), "method": "audio",
                    "lag_seconds": round(lag, 3),
                    "shift_seconds": round(shifts[i], 3),
                    "confidence": round(conf, 3)}
            if conf < 0.1:
                item["warning"] = ("confiança de sync muito baixa; confira "
                                   "ou use --offsets manual")
            sync_info.append(item)
        sync_info.insert(0, {"angle": str(angles[0]), "method": "reference",
                             "shift_seconds": 0.0})
    else:
        sync_info = [{"angle": str(p), "method": "none", "shift_seconds": 0.0}
                     for p in angles]

    # normaliza: nenhum shift negativo vira corte de cabeça além do arquivo;
    # shift>0 = blank no início da track; shift<0 = trim do início do clipe
    w, h, fps = profile_from(infos[0], args.width, args.height, args.fps)
    builder = ProjectBuilder(w, h, fps, args.name or "Multicam")
    clips = [builder.add_clip(info, f"Angle {i + 1} - {info['path'].stem}")
             for i, info in enumerate(infos)]

    def placed(i: int) -> tuple[float, float, float]:
        """(blank_inicial, src_in, comprimento) do ângulo i já alinhado."""
        shift, dur = shifts[i], infos[i]["duration"]
        if shift >= 0:
            return shift, 0.0, dur
        trim = min(-shift, dur - 1 / fps)
        return 0.0, trim, dur - trim

    ref_blank, _, ref_len = placed(0)
    for i in range(len(angles)):
        blank, _, length = placed(i)
        if -shifts[i] >= infos[i]["duration"]:
            raise B2Error(f"shift {shifts[i]}s corta o ângulo {i + 1} inteiro")
        if i and (blank >= ref_blank + ref_len or blank + length <= ref_blank):
            raise B2Error(f"ângulo {i + 1} sem sobreposição com a referência "
                          f"(shift {shifts[i]}s)")
    total = max(placed(i)[0] + placed(i)[2] for i in range(len(angles)))

    # tracks de ângulo (V1 = ângulo 1 embaixo ... Vn no topo)
    for i, clip in enumerate(clips):
        blank, src_in, length = placed(i)
        entries = ([Entry.blank(blank)] if blank > 0 else []) + \
                  [Entry(clip, src_in, length)]
        builder.video_tracks.append(Track("video", entries))

    # track de programa opcional a partir de --cuts "0:1,10:2,25:1"
    cuts_info = None
    if args.cuts:
        cuts = []
        for token in args.cuts.split(","):
            t, _, a = token.partition(":")
            if not a:
                raise B2Error(f"corte inválido {token!r} (esperado tempo:ângulo)")
            try:
                angle_no = int(a)
            except ValueError:
                raise B2Error(f"corte inválido {token!r} (ângulo precisa "
                              f"ser inteiro: tempo:ângulo)")
            cuts.append((parse_time(t), angle_no - 1))
        cuts.sort()
        if cuts[0][0] > 0:
            cuts.insert(0, (0.0, cuts[0][1]))
        entries, cuts_info = [], []
        for idx, (start, angle_idx) in enumerate(cuts):
            if not 0 <= angle_idx < len(angles):
                raise B2Error(f"ângulo {angle_idx + 1} não existe nos cortes")
            end = cuts[idx + 1][0] if idx + 1 < len(cuts) else total
            if end <= start:
                continue
            blank, src_in, length = placed(angle_idx)
            # posição no arquivo do ângulo correspondente ao tempo `start`
            src_at_start = src_in + (start - blank)
            if src_at_start < 0:  # ângulo ainda não começou: blank
                gap = min(end, blank) - start
                entries.append(Entry.blank(gap))
                start += gap
                src_at_start = src_in
                if end <= start:
                    continue
            seg = min(end - start, infos[angle_idx]["duration"] - src_at_start)
            if seg <= 0:
                entries.append(Entry.blank(end - start))
                continue
            entries.append(Entry(clips[angle_idx], src_at_start, seg))
            if seg < end - start:
                entries.append(Entry.blank(end - start - seg))
            cuts_info.append({"start": round(start, 3),
                              "angle": angle_idx + 1,
                              "duration": round(seg, 3)})
        builder.video_tracks.append(Track("video", entries))  # programa no topo

    # áudio: ângulo escolhido (padrão 1) ou todos, cada um na sua track
    audio_angles = range(len(angles)) if args.audio == "all" else \
        [max(1, min(len(angles), args.audio_angle)) - 1]
    for i in audio_angles:
        if not infos[i]["has_audio"]:
            continue
        blank, src_in, length = placed(i)
        entries = ([Entry.blank(blank)] if blank > 0 else []) + \
                  [Entry(clips[i], src_in, length)]
        builder.audio_tracks.append(Track("audio", entries))

    result = builder.build(output)
    result.update({"command": "multicam", "angles": len(angles),
                   "sync": sync_info, "cuts": cuts_info})
    return result


# --------------------------------------------------------------------------- #
# intro / outro
# --------------------------------------------------------------------------- #
def cmd_intro_outro(args) -> dict:
    if not args.intro and not args.outro:
        raise B2Error("passe --intro e/ou --outro (senão é só o vídeo)")
    main_info = probe(Path(args.video))
    if not main_info["has_video"]:
        raise B2Error(f"--video sem trilha de vídeo: {args.video}")
    output = Path(args.output)
    check_output(output, args.overwrite)
    w, h, fps = profile_from(main_info, args.width, args.height, args.fps)
    builder = ProjectBuilder(w, h, fps, args.name or "Intro-Outro")

    def segment(path_str, default_image_dur, label):
        info = probe(Path(path_str))
        clip = builder.add_clip(info, label)
        if info["is_image"]:
            if not math.isfinite(default_image_dur) or default_image_dur <= 0:
                raise B2Error(f"duração de imagem inválida p/ {label}: "
                              f"{default_image_dur} (precisa ser > 0)")
            length = default_image_dur
        else:
            if not info["duration"]:
                raise B2Error(f"duração desconhecida: {path_str}")
            length = info["duration"]
        return clip, info, length

    video_entries: list[Entry] = []
    audio_entries: list[Entry] = []
    parts = []

    def append_part(clip, info, src_in, length, label, filters=None):
        video_entries.append(Entry(clip, src_in, length, filters))
        if info["has_audio"]:
            audio_entries.append(Entry(clip, src_in, length))
        else:
            audio_entries.append(Entry.blank(length))
        parts.append({"part": label, "file": str(info["path"]),
                      "start": round(sum(e.length for e in video_entries)
                                     - length, 3),
                      "duration": round(length, 3)})

    if args.intro:
        clip, info, length = segment(args.intro, args.intro_duration, "Intro")
        append_part(clip, info, 0.0, length, "intro")
    main_clip = builder.add_clip(main_info, f"Main - {main_info['path'].stem}")
    main_in = parse_time(args.trim_start) if args.trim_start else 0.0
    main_end = parse_time(args.trim_end) if args.trim_end else main_info["duration"]
    if main_end <= main_in:
        raise B2Error("--trim-end precisa ser maior que --trim-start")
    if main_in >= main_info["duration"]:
        raise B2Error("--trim-start além do fim do vídeo principal")
    main_len = min(main_end, main_info["duration"]) - main_in
    if main_len <= 0:
        raise B2Error("trecho do vídeo principal ficou vazio após o trim")
    if not math.isfinite(args.fade) or args.fade < 0:
        raise B2Error("--fade precisa ser >= 0 e finito")
    fade = min(args.fade, main_len / 2)
    filters = fade_filters(fade, fade, main_len, fps, False)
    if args.title:
        filters.append(title_filter(args.title, w, h))
    append_part(main_clip, main_info, main_in, main_len, "main", filters)
    if args.outro:
        clip, info, length = segment(args.outro, args.outro_duration, "Outro")
        append_part(clip, info, 0.0, length, "outro")

    builder.video_tracks.append(Track("video", video_entries))
    if any(not e.clip is None for e in audio_entries):
        builder.audio_tracks.append(Track("audio", audio_entries))
    result = builder.build(output)
    result.update({"command": "intro-outro", "parts": parts,
                   "title": args.title, "fade_seconds": fade})
    return result


# --------------------------------------------------------------------------- #
# shorts verticais 9:16
# --------------------------------------------------------------------------- #
def _rect_filter(src_w: int, src_h: int, dst_w: int, dst_h: int,
                 mode: str, focus_x: float) -> dict:
    """qtblend rect: crop central (scale-to-fill) ou fit (letterbox)."""
    if mode == "fit":
        scale = min(dst_w / src_w, dst_h / src_h)
    else:  # crop
        scale = max(dst_w / src_w, dst_h / src_h)
    rw, rh = int(round(src_w * scale)), int(round(src_h * scale))
    x = int(round((dst_w - rw) * focus_x)) if rw != dst_w else 0
    y = int(round((dst_h - rh) / 2))
    return {"mlt_service": "qtblend", "kdenlive_id": "qtblend",
            "compositing": 0, "distort": 0, "rotate_center": 0,
            "rect": f"{x} {y} {rw} {rh} 1"}


def cmd_shorts(args) -> dict:
    info = probe(Path(args.input))
    if not info["has_video"] or not info["duration"]:
        raise B2Error(f"--input precisa ser vídeo com duração: {args.input}")
    out_dir = Path(args.out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)

    segments: list[tuple[float, float]] = []
    if args.segments:
        for token in args.segments.split(","):
            a, _, b = token.partition("-")
            if not b:
                raise B2Error(f"segmento inválido {token!r} (esperado inicio-fim)")
            segments.append((parse_time(a), parse_time(b)))
    elif args.every:
        step = parse_time(args.every)
        if step <= 0:
            raise B2Error("--every precisa ser > 0")
        start = parse_time(args.start) if args.start else 0.0
        if args.count is not None and args.count <= 0:
            raise B2Error("--count precisa ser > 0")
        count = args.count or int((info["duration"] - start) // step)
        for i in range(count):
            segments.append((start + i * step,
                             min(info["duration"], start + (i + 1) * step)))
    else:
        raise B2Error("passe --segments 0-30,45-75 ou --every 30 [--count N]")
    if not segments:
        raise B2Error("nenhum segmento gerado (confira --every/--count)")

    if not 0.0 <= args.focus_x <= 1.0:
        raise B2Error("--focus-x precisa estar entre 0 e 1")
    if args.prefix != Path(args.prefix).name or args.prefix in ("", ".", ".."):
        raise B2Error("--prefix precisa ser só um nome de arquivo, sem pastas")
    width, height = args.width or 1080, args.height or 1920
    fps = args.fps or info["fps"] or 30.0
    if width <= 0 or height <= 0 or not math.isfinite(fps) or fps <= 0:
        raise B2Error(f"perfil inválido: {width}x{height} @ {fps} fps")
    made = []
    for i, (start, end) in enumerate(segments, 1):
        start = max(0.0, start)
        end = min(info["duration"], end)
        if end <= start:
            raise B2Error(f"segmento {i} vazio: {start}-{end}")
        name = f"{args.prefix}-{i:02d}"
        project = out_dir / f"{name}.kdenlive"
        check_output(project, args.overwrite)
        builder = ProjectBuilder(width, height, fps, name)
        clip = builder.add_clip(info, info["path"].stem)
        filters = [_rect_filter(info["width"] or width, info["height"] or height,
                                width, height, args.mode, args.focus_x)]
        if args.title:
            filters.append(title_filter(
                args.title.replace("{n}", str(i)), width, height))
        length = end - start
        builder.video_tracks.append(
            Track("video", [Entry(clip, start, length, filters)]))
        if info["has_audio"]:
            builder.audio_tracks.append(
                Track("audio", [Entry(clip, start, length)]))
        result = builder.build(project)
        made.append({"index": i, "project": str(project),
                     "source_start": round(start, 3),
                     "source_end": round(end, 3),
                     "duration_seconds": result["duration_seconds"]})

    manifest = {"command": "shorts", "input": str(info["path"]),
                "width": width, "height": height, "fps": fps,
                "mode": args.mode, "focus_x": args.focus_x,
                "count": len(made), "shorts": made}
    manifest_path = out_dir / "manifest.json"
    manifest_path.write_text(json.dumps(manifest, indent=2, ensure_ascii=False),
                             encoding="utf-8")
    manifest["manifest"] = str(manifest_path)
    return manifest


# --------------------------------------------------------------------------- #
# validate
# --------------------------------------------------------------------------- #
def validate_project(path: Path, strict_files: bool = False) -> dict:
    errors, warnings = [], []
    if not path.is_file():
        return {"project": str(path), "ok": False,
                "errors": [f"projeto não encontrado: {path}"], "warnings": []}
    try:
        root = ET.parse(path).getroot()
    except (ET.ParseError, OSError) as exc:
        return {"project": str(path), "ok": False,
                "errors": [f"XML inválido: {exc}"], "warnings": []}
    if root.tag != "mlt":
        errors.append(f"raiz é <{root.tag}>, esperado <mlt>")
    profile = root.find("profile")
    if profile is None:
        errors.append("sem <profile>")
    else:
        for attr in ("width", "height", "frame_rate_num", "frame_rate_den"):
            v = profile.get(attr) or ""
            if not v.isascii() or not v.isdigit() or int(v) <= 0:
                errors.append(f"profile.{attr} inválido: {v!r}")
    for el in root.iter():
        if el.get("in") and el.get("out"):
            try:
                if parse_time(el.get("in")) > parse_time(el.get("out")) + 1e-9:
                    errors.append(f"in > out em <{el.tag} id={el.get('id')}>")
            except B2Error:
                errors.append(f"tempo inválido em <{el.tag} id={el.get('id')}>")
    ids: dict[str, str] = {}
    for el in root.iter():
        eid = el.get("id")
        if eid:
            if eid in ids:
                errors.append(f"id duplicado: {eid}")
            ids[eid] = el.tag
    for el in root.iter():
        ref = el.get("producer")
        if ref and el.tag in ("entry", "track") and ref not in ids:
            errors.append(f"<{el.tag}> referencia produtor inexistente: {ref}")
    if "main_bin" not in ids:
        errors.append("sem playlist main_bin")
    sequences = [el for el in root.iter("tractor")
                 if any(p.get("name") == "kdenlive:sequenceproperties.tracksCount"
                        for p in el.findall("property"))]
    if not sequences:
        errors.append("sem tractor de sequência")
    resources = []
    for el in root.iter():
        for p in el.findall("property"):
            if p.get("name") == "resource" and p.text and p.text != "black":
                resources.append(p.text)
    for res in sorted(set(resources)):
        target = Path(res)
        if not target.is_absolute():
            target = path.parent / target
        if not target.exists():
            msg = f"recurso não encontrado: {res}"
            (errors if strict_files else warnings).append(msg)
    return {"project": str(path), "ok": not errors, "errors": errors,
            "warnings": warnings,
            "elements_with_id": len(ids),
            "resources": sorted(set(resources)),
            "sequences": len(sequences)}


def cmd_validate(args) -> dict:
    result = validate_project(Path(args.project), args.strict_files)
    result["command"] = "validate"
    if not result["ok"]:
        raise B2Error("validação falhou: " + "; ".join(result["errors"]))
    return result


# --------------------------------------------------------------------------- #
# CLI
# --------------------------------------------------------------------------- #
def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="mcplive_b2.py",
        description="Geradores de projeto .kdenlive editável (mcplive tipo B2): "
                    "multicam, intro/outro e shorts verticais 9:16.",
        epilog="Exemplos:\n"
               "  mcplive_b2.py multicam --angle a.mp4 --angle b.mp4 --sync audio -o multi.kdenlive --json\n"
               "  mcplive_b2.py intro-outro --intro in.mp4 --video main.mp4 --outro out.png -o final.kdenlive\n"
               "  mcplive_b2.py shorts --input live.mp4 --segments 0-30,45-75 --out-dir shorts/ --json\n"
               "  mcplive_b2.py validate multi.kdenlive --json",
        formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest="command", required=True)

    def common(p, output=True):
        if output:
            p.add_argument("-o", "--output", required=True,
                           help="arquivo .kdenlive de saída")
            p.add_argument("--overwrite", action="store_true",
                           help="sobrescreve a saída se já existir")
        p.add_argument("--width", type=int, help="largura do perfil (px)")
        p.add_argument("--height", type=int, help="altura do perfil (px)")
        p.add_argument("--fps", type=float, help="fps do perfil")
        p.add_argument("--json", action="store_true",
                       help="saída JSON em stdout (para agentes/scripts)")

    p = sub.add_parser("multicam", help="2+ ângulos sincronizados",
                       description="Um ângulo por track de vídeo (V1=ângulo 1). "
                       "Sync por áudio (correlação do envelope) ou offset manual. "
                       "Offset/shift positivo empurra o ângulo p/ direita (blank); "
                       "negativo corta o início do clipe.")
    p.add_argument("--angle", action="append", required=True, metavar="ARQUIVO",
                   help="arquivo de um ângulo (repita p/ cada câmera, mín. 2)")
    p.add_argument("--sync", choices=["none", "audio"], default="none",
                   help="audio = sincroniza pelo áudio vs. 1º ângulo")
    p.add_argument("--offsets", metavar="0,-2.5,1",
                   help="shift manual em segundos, um por ângulo (vence --sync)")
    p.add_argument("--max-lag", type=float, default=120.0,
                   help="lag máximo procurado no sync por áudio (s, padrão 120)")
    p.add_argument("--cuts", metavar="0:1,10:2,25:1",
                   help="cortes do programa: tempo:ângulo,... gera track de "
                        "programa no topo com os trechos escolhidos")
    p.add_argument("--audio", choices=["one", "all"], default="one",
                   help="one = só o áudio de --audio-angle; all = um por ângulo")
    p.add_argument("--audio-angle", type=int, default=1,
                   help="ângulo cujo áudio entra na timeline (padrão 1)")
    p.add_argument("--name", help="nome da sequência")
    common(p)
    p.set_defaults(func=cmd_multicam)

    p = sub.add_parser("intro-outro", help="template intro/outro num vídeo",
                       description="Intro + vídeo principal + outro em sequência, "
                       "editável. Intro/outro podem ser vídeo ou imagem.")
    p.add_argument("--video", required=True, help="vídeo principal")
    p.add_argument("--intro", help="arquivo de intro (vídeo ou imagem)")
    p.add_argument("--outro", help="arquivo de outro (vídeo ou imagem)")
    p.add_argument("--intro-duration", type=float, default=3.0,
                   help="duração da intro se for imagem (s, padrão 3)")
    p.add_argument("--outro-duration", type=float, default=3.0,
                   help="duração do outro se for imagem (s, padrão 3)")
    p.add_argument("--trim-start", help="corta o início do vídeo (s ou mm:ss)")
    p.add_argument("--trim-end", help="corta o fim do vídeo (s ou mm:ss)")
    p.add_argument("--fade", type=float, default=0.0,
                   help="fade in/out do vídeo principal (s, padrão 0)")
    p.add_argument("--title", help="texto sobreposto no vídeo principal "
                                   "(dynamictext, experimental)")
    p.add_argument("--name", help="nome da sequência")
    common(p)
    p.set_defaults(func=cmd_intro_outro)

    p = sub.add_parser("shorts", help="lote de shorts verticais 9:16",
                       description="Um projeto .kdenlive 1080x1920 por short + "
                       "manifest.json na pasta de saída.")
    p.add_argument("--input", required=True, help="vídeo de origem")
    p.add_argument("--segments", metavar="0-30,45-75",
                   help="trechos inicio-fim em segundos (ou mm:ss)")
    p.add_argument("--every", help="fatia a cada N segundos (alternativa)")
    p.add_argument("--start", help="início da fatia com --every (s ou mm:ss)")
    p.add_argument("--count", type=int, help="quantos shorts com --every")
    p.add_argument("--out-dir", required=True, help="pasta dos projetos")
    p.add_argument("--prefix", default="short", help="prefixo dos arquivos")
    p.add_argument("--mode", choices=["crop", "fit"], default="crop",
                   help="crop = preenche 9:16 cortando lados; fit = letterbox")
    p.add_argument("--focus-x", type=float, default=0.5,
                   help="0=esquerda 0.5=centro 1=direita (modo crop)")
    p.add_argument("--title", help="texto sobreposto; {n} vira o número")
    p.add_argument("--overwrite", action="store_true")
    p.add_argument("--width", type=int, help="padrão 1080")
    p.add_argument("--height", type=int, help="padrão 1920")
    p.add_argument("--fps", type=float)
    p.add_argument("--json", action="store_true")
    p.set_defaults(func=cmd_shorts)

    p = sub.add_parser("validate", help="valida um .kdenlive (XML/refs/recursos)")
    p.add_argument("project", help="arquivo .kdenlive")
    p.add_argument("--strict-files", action="store_true",
                   help="recurso faltando vira erro (padrão: aviso)")
    p.add_argument("--json", action="store_true")
    p.set_defaults(func=cmd_validate)
    return parser


def main(argv: list[str] | None = None) -> int:
    argv = list(sys.argv[1:] if argv is None else argv)
    parser = build_parser()
    args = parser.parse_args(argv)
    try:
        result = args.func(args)
    except (B2Error, ValueError, OSError, ZeroDivisionError, TypeError) as exc:
        if "--json" in argv:
            print(json.dumps({"ok": False, "error": str(exc)},
                             ensure_ascii=False))
        else:
            print(f"erro: {exc}", file=sys.stderr)
        return 2
    result = {"ok": True, **result}
    if getattr(args, "json", False):
        print(json.dumps(result, indent=2, ensure_ascii=False))
    else:
        print(f"ok: {result.get('project') or result.get('manifest') or ''} "
              f"({result.get('duration_seconds', result.get('count', ''))})")
        for key in ("sync", "parts", "shorts", "warnings"):
            if result.get(key):
                print(f"  {key}: {json.dumps(result[key], ensure_ascii=False)}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
