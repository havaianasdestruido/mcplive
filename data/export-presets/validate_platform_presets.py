#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Valida platform-presets.json (Fase 20). Uso: python3 validate_platform_presets.py [arquivo]"""
import json, pathlib, sys
path = pathlib.Path(sys.argv[1]) if len(sys.argv)>1 else pathlib.Path(__file__).with_name("platform-presets.json")
data = json.loads(path.read_text())
ids=set(); errors=[]
for p in data["presets"]:
    if p["id"] in ids: errors.append(f"id duplicado: {p['id']}")
    ids.add(p["id"])
    for dim in ("width","height"):
        v=p[dim]
        if isinstance(v,int) and v%2: errors.append(f"{p['id']}: {dim} ímpar ({v})")
    if p["container"] not in {"mp4","mov","mkv","webm","mp3","wav"}: errors.append(f"{p['id']}: container {p['container']}")
    for k in p["params"]:
        if k in {"target","output","filename"}: errors.append(f"{p['id']}: param proibido {k}")
print("\n".join(errors) if errors else f"OK: {len(ids)} presets válidos em {path.name}")
sys.exit(1 if errors else 0)
