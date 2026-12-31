#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Valida examples/templates.json (Fase 20)."""
import json, pathlib, sys
KNOWN_PRESETS={"youtube-1080p","youtube-4k","shorts-reels-tiktok-1080x1920","square-1080","portrait-4x5","x-1080p","archive-prores","audio-podcast-mp3"}
data=json.loads((pathlib.Path(__file__).parent/"templates.json").read_text())
ids=set(); errors=[]
for t in data["templates"]:
    if t["id"] in ids: errors.append(f"id duplicado: {t['id']}")
    ids.add(t["id"])
    if t["video_tracks"]<1 or t["audio_tracks"]<1: errors.append(f"{t['id']}: tracks < 1")
    if t["width"]%2 or t["height"]%2: errors.append(f"{t['id']}: dimensão ímpar")
    if t["export_preset"] not in KNOWN_PRESETS: errors.append(f"{t['id']}: preset desconhecido {t['export_preset']}")
print("\n".join(errors) if errors else f"OK: {len(ids)} templates válidos")
sys.exit(1 if errors else 0)
