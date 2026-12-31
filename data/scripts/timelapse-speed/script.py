#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Timelapse / speed applet (Fase 24).

Presets de duração alvo — curto 30s, mediano 1min, longo 3min — ou manual:
velocidade e duração total são os dois editáveis, um recalcula o outro.
Força do motion blur configurável (preset padrão ou parâmetro manual),
mapeada para samples/shutter do efeito mcplive.motionblur.

Emite plano JSON (dry-run) com velocidade, duração resultante e os
parâmetros do motion blur; quem aplica é o runner do editor ou o MCP.

Uso:
    python3 script.py entrada.mp4 --preset curto
    python3 script.py entrada.mp4 --target-duration 45
    python3 script.py entrada.mp4 --speed 8 --motion-blur 70
    python3 script.py --self-test
"""
from __future__ import annotations

import argparse
import json
import shutil
import subprocess
import sys
from dataclasses import dataclass

PRESETS = {"curto": 30.0, "mediano": 60.0, "longo": 180.0}
# Força padrão do motion blur por preset (0-100); manual sobrescreve.
PRESET_BLUR = {"curto": 60, "mediano": 50, "longo": 40}
DEFAULT_BLUR = 50


@dataclass
class TimelapsePlan:
    source_duration: float
    target_duration: float
    speed: float
    motion_blur: int  # 0-100
    samples: int
    shutter_degrees: int
    preset: str | None

    def to_dict(self) -> dict:
        return {
            "script": "timelapse-speed",
            "preset": self.preset,
            "source_duration_s": round(self.source_duration, 3),
            "target_duration_s": round(self.target_duration, 3),
            "speed": round(self.speed, 4),
            "motion_blur": {
                "strength": self.motion_blur,
                "effect": "mcplive.motionblur",
                "samples": self.samples,
                "shutter_degrees": self.shutter_degrees,
            },
            "applied": False,
        }


def blur_to_samples(strength: int) -> tuple[int, int]:
    """Força 0-100 -> (samples 1-16, shutter 0-360)."""
    if not 0 <= strength <= 100:
        raise ValueError("motion blur fora de 0-100")
    samples = 1 + round(strength / 100 * 15)
    shutter = round(strength / 100 * 360)
    return samples, shutter


def plan(source_duration: float, *, preset: str | None = None,
         target_duration: float | None = None, speed: float | None = None,
         motion_blur: int | None = None) -> TimelapsePlan:
    if source_duration <= 0:
        raise ValueError("duração da fonte deve ser positiva")
    if preset is not None:
        if preset not in PRESETS:
            raise ValueError(f"preset inválido: {preset} (use {sorted(PRESETS)})")
        target_duration = PRESETS[preset]
        if motion_blur is None:
            motion_blur = PRESET_BLUR[preset]
    if target_duration is not None and speed is not None:
        raise ValueError("informe duração alvo OU velocidade, não os dois")
    if target_duration is not None:
        if target_duration <= 0:
            raise ValueError("duração alvo deve ser positiva")
        speed = source_duration / target_duration
    elif speed is not None:
        if speed <= 0:
            raise ValueError("velocidade deve ser positiva")
        target_duration = source_duration / speed
    else:
        raise ValueError("informe --preset, --target-duration ou --speed")
    if motion_blur is None:
        motion_blur = DEFAULT_BLUR
    samples, shutter = blur_to_samples(motion_blur)
    return TimelapsePlan(source_duration, target_duration, speed,
                         motion_blur, samples, shutter, preset)


def probe_duration(path: str) -> float:
    if not shutil.which("ffprobe"):
        raise SystemExit("ffprobe não encontrado: instale o ffmpeg")
    out = subprocess.run(
        ["ffprobe", "-v", "error", "-show_entries", "format=duration",
         "-of", "csv=p=0", path], capture_output=True, text=True)
    try:
        return float(out.stdout.strip())
    except ValueError:
        raise SystemExit(f"não consegui ler a duração de {path}: {out.stderr.strip()}")


def self_test() -> int:
    p = plan(600, preset="curto")
    assert p.target_duration == 30 and p.speed == 20, p
    assert p.motion_blur == PRESET_BLUR["curto"]
    p = plan(600, preset="mediano")
    assert p.target_duration == 60 and p.speed == 10
    p = plan(600, preset="longo")
    assert p.target_duration == 180 and abs(p.speed - 600 / 180) < 1e-9
    # manual: velocidade recalcula duração e vice-versa
    assert plan(600, speed=8).target_duration == 75
    assert plan(600, target_duration=75).speed == 8
    # blur manual sobrescreve preset; extremos
    assert plan(600, preset="curto", motion_blur=0).samples == 1
    assert plan(600, speed=2, motion_blur=100).samples == 16
    assert plan(600, speed=2, motion_blur=100).shutter_degrees == 360
    for bad in (lambda: plan(600), lambda: plan(600, preset="x"),
                lambda: plan(600, speed=2, target_duration=3),
                lambda: plan(600, speed=2, motion_blur=101)):
        try:
            bad()
        except ValueError:
            pass
        else:
            raise AssertionError("deveria ter falhado")
    print("self-test ok")
    return 0


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("input", nargs="?")
    ap.add_argument("--preset", choices=sorted(PRESETS))
    ap.add_argument("--target-duration", type=float,
                    help="duração total alvo em segundos (recalcula a velocidade)")
    ap.add_argument("--speed", type=float,
                    help="velocidade x (recalcula a duração total)")
    ap.add_argument("--motion-blur", type=int,
                    help="força do motion blur 0-100 (manual; padrão do preset se omitido)")
    ap.add_argument("--source-duration", type=float,
                    help="duração da fonte em s (dispensa ffprobe)")
    ap.add_argument("--self-test", action="store_true")
    a = ap.parse_args(argv)
    if a.self_test:
        return self_test()
    if not a.input and a.source_duration is None:
        ap.error("informe o arquivo de entrada ou --source-duration")
    dur = a.source_duration if a.source_duration is not None else probe_duration(a.input)
    try:
        result = plan(dur, preset=a.preset, target_duration=a.target_duration,
                      speed=a.speed, motion_blur=a.motion_blur)
    except ValueError as e:
        print(f"erro: {e}", file=sys.stderr)
        return 2
    print(json.dumps(result.to_dict(), ensure_ascii=False, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
