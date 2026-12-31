#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 MCPLive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Organize-bin: plano de organização/renomeação do bin (dry-run por padrão).

Gera um plano JSON determinístico que agrupa os clips do bin por tipo, data
e/ou duração e propõe novos nomes a partir de um template configurável.

Segurança (regra central deste script):
  * O modo padrão é SEMPRE dry-run: nada é movido, renomeado ou escrito,
    exceto o próprio plano JSON pedido em ``--output``/stdout.
  * Mover arquivos no disco é opt-in duplo: o plano precisa ter sido gerado
    com ``move_files=true`` E a aplicação exige ``--apply --confirm <plan_id>``,
    onde ``plan_id`` é o hash do conteúdo do plano. Sem o token exato, o
    script recusa (exit 3) e não toca em nada.
  * Aplicar nunca sobrescreve: se um destino já existir, a ação é recusada.
  * Antes de mover qualquer arquivo, um log de desfazer (undo) em JSON é
    gravado com origem/destino de cada movimento.
  * Mudanças virtuais do bin (pasta do bin / nome de exibição) nunca são
    aplicadas por este script standalone: elas voltam no resultado JSON para
    o editor/MCP aplicarem com undo transacional. Este script não edita
    arquivos ``.kdenlive``.

Entrada (uma das três):
  --input clips.json   lista JSON de clips (ou {"clips": [...]})
  --input -            idem, via stdin
  --scan-dir PASTA     varre uma pasta (metadados do sistema de arquivos;
                       duração via ffprobe se disponível e habilitado)

Somente biblioteca padrão. ffprobe é opcional e só é chamado com
``probe_duration=true`` (padrão) ao varrer uma pasta.

Exemplos:
  python3 organize_bin.py --scan-dir ~/Videos/brutos
  python3 organize_bin.py --input clips.json --group-by type,date \\
      --date-granularity month --rename-template "{date}_{type}_{index:03d}_{name}"
  python3 organize_bin.py --input clips.json --params meus-parametros.json \\
      --output plano.json
  # aplicar (só move arquivos se o plano foi gerado com --move-files):
  python3 organize_bin.py --apply --plan plano.json --confirm <plan_id>
"""

import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
from datetime import datetime, timezone
from pathlib import Path

SCRIPT_ID = "organize-bin"
SCRIPT_VERSION = "1.0.0"
SCHEMA_VERSION = 1

EXIT_OK = 0
EXIT_VALIDATION = 2
EXIT_CONFIRMATION = 3
EXIT_APPLY_FAILED = 4

# --------------------------------------------------------------------------
# Parâmetros configuráveis (defaults). O manifest.json descreve o mesmo
# conjunto para a UI/MCP; mantenha os dois em sincronia.
# --------------------------------------------------------------------------
DEFAULT_PARAMS = {
    # Ordem dos níveis de pasta do bin. Valores: "type", "date", "duration".
    # Lista vazia = não agrupar (todos na raiz / pasta atual, ver root_folder).
    "group_by": ["type", "date"],
    # Pasta raiz (virtual) sob a qual os grupos são criados. "" = raiz do bin.
    "root_folder": "",
    # Manter a pasta atual do clip como prefixo em vez de root_folder.
    "keep_current_folder": False,
    # Rótulos das pastas por tipo (chave = tipo normalizado).
    "type_labels": {
        "video": "Vídeo",
        "audio": "Áudio",
        "image": "Imagem",
        "title": "Título",
        "subtitle": "Legenda",
        "sequence": "Sequência",
        "other": "Outros",
    },
    # day -> 2026-12-29 | month -> 2026-12 | year -> 2026
    "date_granularity": "month",
    # auto: recorded_at/created_at do clip, depois modified_at, depois mtime
    # do arquivo. Ou force: "recorded", "created", "modified", "file_mtime".
    "date_source": "auto",
    # Rótulo quando a data é desconhecida.
    "unknown_date_label": "sem-data",
    # Faixas de duração em segundos (crescentes) e rótulos (len = faixas + 1).
    "duration_thresholds": [10, 60, 300],
    "duration_labels": ["curta (<10s)", "média (10s–1min)",
                        "longa (1–5min)", "muito longa (>5min)"],
    "unknown_duration_label": "sem-duração",
    # Template do novo nome de exibição. "" = não renomear.
    # Placeholders: {name} {type} {date} {duration} {index} {ext}
    # {width} {height} {fps} — {index:03d} aceita formato numérico.
    "rename_template": "",
    # Formato de {duration}: "compact" (1m30s), "seconds" (90s), "clock" (01:30).
    "duration_format": "compact",
    # Ordenação que define {index}: name|date|duration|type|path
    "sort_by": "date",
    "sort_reverse": False,
    "index_start": 1,
    "index_padding": 3,
    # Transformação de caixa do nome proposto: keep|lower|upper|title
    "name_case": "keep",
    # Separador que substitui espaços no nome proposto: " " (manter), "_" ou "-".
    "name_separator": " ",
    # Remover acentos do nome proposto (útil p/ sistemas de arquivos antigos).
    "strip_accents": False,
    # Tamanho máximo do nome proposto (sem contar a extensão); 0 = sem limite.
    "max_name_length": 0,
    # Filtros: listas de tipos normalizados ou extensões (".mp4").
    # Vazio = sem filtro. Excluir tem prioridade sobre incluir.
    "include_types": [],
    "exclude_types": [],
    "include_extensions": [],
    "exclude_extensions": [],
    # Colisão de nome na mesma pasta: suffix (nome (2)) | skip | error
    "collision_policy": "suffix",
    "collision_case_insensitive": True,
    # Mover arquivos no disco ao aplicar (exige também --confirm <plan_id>).
    "move_files": False,
    # Raiz de destino dos arquivos movidos; "" = manter a pasta atual do
    # arquivo e criar os subdiretórios do agrupamento dentro dela.
    "target_root": "",
    # Ao varrer pasta: recursivo? sondar duração com ffprobe? seguir symlinks?
    "scan_recursive": True,
    "probe_duration": True,
    "follow_symlinks": False,
    # Incluir timestamp de geração no plano (quebra determinismo; fora do hash).
    "include_timestamp": False,
}

TYPE_BY_EXTENSION = {}
for _t, _exts in {
    "video": "mp4 mov mkv avi webm m4v mpg mpeg ts m2ts mxf prores dnxhd "
             "wmv flv 3gp vob ogv",
    "audio": "wav mp3 flac ogg opus m4a aac aif aiff wma amr",
    "image": "png jpg jpeg gif webp bmp tif tiff svg exr hdr heic avif",
    "title": "kdenlivetitle title",
    "subtitle": "srt vtt ass ssa sub sbv",
    "sequence": "kdenlive mlt xml otio edl fcpxml",
}.items():
    for _e in _exts.split():
        TYPE_BY_EXTENSION[_e] = _t

TYPE_ALIASES = {
    "av": "video", "audiovideo": "video", "movie": "video", "clip": "video",
    "sound": "audio", "music": "audio", "picture": "image", "photo": "image",
    "text": "title", "captions": "subtitle", "subtitles": "subtitle",
    "timeline": "sequence", "project": "sequence", "unknown": "other",
}

VALID_GROUP_KEYS = ("type", "date", "duration")
VALID_PLACEHOLDERS = ("name", "type", "date", "duration", "index", "ext",
                      "width", "height", "fps")


class ValidationError(Exception):
    pass


# --------------------------------------------------------------------------
# Normalização de clips de entrada
# --------------------------------------------------------------------------
def _first(d, *keys):
    for k in keys:
        if d.get(k) not in (None, ""):
            return d[k]
    return None


def normalize_type(raw_type, path):
    if raw_type:
        t = str(raw_type).strip().lower()
        t = TYPE_ALIASES.get(t, t)
        if t in DEFAULT_PARAMS["type_labels"]:
            return t
    ext = Path(path).suffix.lower().lstrip(".") if path else ""
    return TYPE_BY_EXTENSION.get(ext, "other")


def parse_datetime(value):
    """Aceita ISO-8601, 'YYYY-MM-DD[ HH:MM[:SS]]' e epoch (s ou ms)."""
    if value in (None, ""):
        return None
    if isinstance(value, (int, float)):
        ts = float(value)
        if ts > 1e12:  # milissegundos
            ts /= 1000.0
        try:
            return datetime.fromtimestamp(ts, tz=timezone.utc)
        except (OverflowError, OSError, ValueError):
            return None
    text = str(value).strip()
    if not text:
        return None
    try:
        return datetime.fromisoformat(text.replace("Z", "+00:00"))
    except ValueError:
        pass
    for fmt in ("%Y-%m-%d %H:%M:%S", "%Y-%m-%d %H:%M", "%Y-%m-%d",
                "%d/%m/%Y %H:%M", "%d/%m/%Y"):
        try:
            return datetime.strptime(text, fmt)
        except ValueError:
            continue
    return None


def parse_duration(value):
    """Aceita segundos (número), '90s', '1m30s' e relógio 'HH:MM:SS[.fff]'."""
    if value in (None, ""):
        return None
    if isinstance(value, (int, float)):
        return float(value) if value >= 0 else None
    text = str(value).strip().lower()
    m = re.fullmatch(r"(?:(\d+(?:\.\d+)?)h)?(?:(\d+(?:\.\d+)?)m)?"
                     r"(?:(\d+(?:\.\d+)?)s)?", text)
    if m and any(m.groups()):
        h, mi, s = (float(g) if g else 0.0 for g in m.groups())
        return h * 3600 + mi * 60 + s
    parts = text.split(":")
    if 2 <= len(parts) <= 3:
        try:
            nums = [float(p) for p in parts]
        except ValueError:
            return None
        total = 0.0
        for n in nums:
            total = total * 60 + n
        return total
    try:
        return float(text)
    except ValueError:
        return None


def normalize_clip(raw, position):
    if not isinstance(raw, dict):
        raise ValidationError(f"clip #{position}: esperado objeto JSON")
    path = _first(raw, "path", "file", "resource", "url", "filepath")
    name = _first(raw, "name", "display_name", "title")
    if not name and path:
        name = Path(str(path)).stem
    if not name:
        name = f"clip-{position}"
    clip_id = _first(raw, "id", "clip_id", "bin_id", "mcp_id")
    return {
        "id": str(clip_id) if clip_id is not None else f"clip-{position}",
        "name": str(name),
        "path": str(path) if path else None,
        "type": normalize_type(_first(raw, "type", "kind", "media_type"), path),
        "duration_seconds": parse_duration(
            _first(raw, "duration_seconds", "duration", "length")),
        "recorded_at": _first(raw, "recorded_at", "recording_date",
                              "capture_date", "date"),
        "created_at": _first(raw, "created_at", "creation_time", "created"),
        "modified_at": _first(raw, "modified_at", "modified", "mtime"),
        "bin_folder": str(_first(raw, "bin_folder", "folder", "bin_path") or ""),
        "width": _first(raw, "width"),
        "height": _first(raw, "height"),
        "fps": _first(raw, "fps", "frame_rate"),
    }


def probe_duration_seconds(path):
    """Duração via ffprobe; None se indisponível/ilegível (nunca levanta)."""
    ffprobe = shutil.which("ffprobe")
    if not ffprobe:
        return None
    try:
        out = subprocess.run(
            [ffprobe, "-v", "error", "-show_entries", "format=duration",
             "-of", "csv=p=0", str(path)],
            capture_output=True, text=True, timeout=30, check=False)
        return float(out.stdout.strip())
    except (OSError, ValueError, subprocess.SubprocessError):
        return None


def scan_directory(root, params):
    root = Path(root).expanduser()
    if not root.is_dir():
        raise ValidationError(f"pasta para varrer não existe: {root}")
    clips, warnings = [], []
    walker = root.rglob("*") if params["scan_recursive"] else root.glob("*")
    for entry in sorted(walker, key=lambda p: str(p).lower()):
        try:
            if entry.is_symlink() and not params["follow_symlinks"]:
                continue
            if not entry.is_file():
                continue
            stat = entry.stat()
        except OSError as exc:
            warnings.append(f"ignorado (erro ao ler): {entry}: {exc}")
            continue
        ext = entry.suffix.lower().lstrip(".")
        if ext not in TYPE_BY_EXTENSION:
            continue  # varredura só considera mídia conhecida
        clip_type = TYPE_BY_EXTENSION[ext]
        duration = None
        if params["probe_duration"] and clip_type in ("video", "audio"):
            duration = probe_duration_seconds(entry)
        clips.append({
            "id": str(entry),
            "name": entry.stem,
            "path": str(entry),
            "type": clip_type,
            "duration_seconds": duration,
            "recorded_at": None,
            "created_at": None,
            "modified_at": datetime.fromtimestamp(
                stat.st_mtime, tz=timezone.utc).isoformat(),
            "bin_folder": "",
            "width": None, "height": None, "fps": None,
        })
    return clips, warnings


# --------------------------------------------------------------------------
# Validação de parâmetros
# --------------------------------------------------------------------------
def validate_params(params):
    unknown = sorted(set(params) - set(DEFAULT_PARAMS))
    if unknown:
        raise ValidationError(
            "parâmetro(s) desconhecido(s): " + ", ".join(unknown) +
            " (veja manifest.json / --help)")
    group_by = params["group_by"]
    if not isinstance(group_by, list) or \
            any(g not in VALID_GROUP_KEYS for g in group_by):
        raise ValidationError(
            f"group_by deve ser lista com valores de {VALID_GROUP_KEYS}")
    if len(set(group_by)) != len(group_by):
        raise ValidationError("group_by não pode repetir chaves")
    if params["date_granularity"] not in ("day", "month", "year"):
        raise ValidationError("date_granularity: day|month|year")
    if params["date_source"] not in ("auto", "recorded", "created",
                                     "modified", "file_mtime"):
        raise ValidationError(
            "date_source: auto|recorded|created|modified|file_mtime")
    thresholds = params["duration_thresholds"]
    if not isinstance(thresholds, list) or \
            any(not isinstance(t, (int, float)) or t <= 0 for t in thresholds) or \
            thresholds != sorted(set(thresholds)):
        raise ValidationError(
            "duration_thresholds: lista crescente de segundos positivos")
    if len(params["duration_labels"]) != len(thresholds) + 1:
        raise ValidationError(
            "duration_labels precisa ter len(duration_thresholds) + 1 itens")
    if params["collision_policy"] not in ("suffix", "skip", "error"):
        raise ValidationError("collision_policy: suffix|skip|error")
    if params["sort_by"] not in ("name", "date", "duration", "type", "path"):
        raise ValidationError("sort_by: name|date|duration|type|path")
    if params["name_case"] not in ("keep", "lower", "upper", "title"):
        raise ValidationError("name_case: keep|lower|upper|title")
    if params["duration_format"] not in ("compact", "seconds", "clock"):
        raise ValidationError("duration_format: compact|seconds|clock")
    if not isinstance(params["index_start"], int) or params["index_start"] < 0:
        raise ValidationError("index_start: inteiro >= 0")
    if not isinstance(params["index_padding"], int) or \
            not 0 <= params["index_padding"] <= 10:
        raise ValidationError("index_padding: inteiro entre 0 e 10")
    if not isinstance(params["max_name_length"], int) or \
            params["max_name_length"] < 0:
        raise ValidationError("max_name_length: inteiro >= 0")
    template = params["rename_template"]
    for field in re.findall(r"\{([^{}]+)\}", template):
        name = field.split(":")[0].split("!")[0]
        # "{index:100000000d}" allocates a 100 MB string before
        # sanitize_name truncates it; cap format-spec width/precision.
        spec = field.partition(":")[2]
        if any(int(n) > 64 for n in re.findall(r"\d+", spec)):
            raise ValidationError(
                f"format spec muito larga no template: {{{field}}} "
                "(largura/precisão máxima 64)")
        if name not in VALID_PLACEHOLDERS:
            raise ValidationError(
                f"placeholder desconhecido no template: {{{field}}} "
                f"(válidos: {', '.join(VALID_PLACEHOLDERS)})")
    # Folder fragments become real paths when move_files is on; a
    # "../../escape" root_folder/type label must not leave target_root.
    for label, value in [("root_folder", params["root_folder"])] + \
            [(f"type_labels[{k}]", v) for k, v in params["type_labels"].items()]:
        if not isinstance(value, str) or "\\" in value or \
                any(part in ("..", "") for part in str(value).split("/")) and value:
            raise ValidationError(f"{label}: caminho relativo simples, sem '..': {value!r}")
    for key in ("include_types", "exclude_types"):
        bad = [t for t in params[key] if t not in DEFAULT_PARAMS["type_labels"]]
        if bad:
            raise ValidationError(f"{key}: tipo(s) inválido(s): {bad}")
    return params


def merge_params(file_params, cli_overrides):
    params = json.loads(json.dumps(DEFAULT_PARAMS))  # cópia profunda
    for source in (file_params or {}, cli_overrides or {}):
        for key, value in source.items():
            if value is None:
                continue
            if key == "type_labels" and isinstance(value, dict):
                params["type_labels"].update(value)
            else:
                params[key] = value
    return validate_params(params)


# --------------------------------------------------------------------------
# Agrupamento e renomeação
# --------------------------------------------------------------------------
def clip_datetime(clip, params):
    source = params["date_source"]
    candidates = {
        "recorded": [clip["recorded_at"]],
        "created": [clip["created_at"]],
        "modified": [clip["modified_at"]],
        "file_mtime": [],
        "auto": [clip["recorded_at"], clip["created_at"], clip["modified_at"]],
    }[source]
    for value in candidates:
        dt = parse_datetime(value)
        if dt:
            return dt
    if source in ("auto", "file_mtime") and clip["path"]:
        try:
            return datetime.fromtimestamp(
                Path(clip["path"]).stat().st_mtime, tz=timezone.utc)
        except OSError:
            return None
    return None


def date_label(dt, params):
    if dt is None:
        return params["unknown_date_label"]
    return {"day": dt.strftime("%Y-%m-%d"),
            "month": dt.strftime("%Y-%m"),
            "year": dt.strftime("%Y")}[params["date_granularity"]]


def duration_bucket(seconds, params):
    if seconds is None:
        return params["unknown_duration_label"]
    for i, limit in enumerate(params["duration_thresholds"]):
        if seconds < limit:
            return params["duration_labels"][i]
    return params["duration_labels"][-1]


def format_duration(seconds, fmt):
    if seconds is None:
        return "sem-duracao"
    total = int(round(seconds))
    if fmt == "seconds":
        return f"{total}s"
    if fmt == "clock":
        h, rem = divmod(total, 3600)
        m, s = divmod(rem, 60)
        return f"{h:02d}:{m:02d}:{s:02d}" if h else f"{m:02d}:{s:02d}"
    h, rem = divmod(total, 3600)
    m, s = divmod(rem, 60)
    if h:
        return f"{h}h{m:02d}m{s:02d}s"
    if m:
        return f"{m}m{s:02d}s"
    return f"{s}s"


def sanitize_name(name, params):
    name = re.sub(r"[/\\:\x00-\x1f]", "-", name).strip(" .")
    if params["strip_accents"]:
        import unicodedata
        name = "".join(c for c in unicodedata.normalize("NFKD", name)
                       if not unicodedata.combining(c))
    sep = params["name_separator"]
    if sep != " ":
        name = re.sub(r"\s+", sep, name)
        name = re.sub(re.escape(sep) + r"{2,}", sep, name).strip(sep)
    else:
        name = re.sub(r"\s{2,}", " ", name)
    case = params["name_case"]
    if case == "lower":
        name = name.lower()
    elif case == "upper":
        name = name.upper()
    elif case == "title":
        name = name.title()
    limit = params["max_name_length"]
    if limit and len(name) > limit:
        name = name[:limit].rstrip(" .-_")
    return name or "sem-nome"


def group_parts(clip, dt, params):
    """Só os níveis do agrupamento (sem root_folder/pasta atual)."""
    parts = []
    for key in params["group_by"]:
        if key == "type":
            parts.append(params["type_labels"].get(clip["type"], clip["type"]))
        elif key == "date":
            parts.append(date_label(dt, params))
        elif key == "duration":
            parts.append(duration_bucket(clip["duration_seconds"], params))
    return [p for p in parts if p]


def clean_folder_parts(parts):
    """Drop '', '.' and '..' segments: a folder name from params/clip
    data (root_folder, bin_folder, type_labels...) must never escape the
    virtual bin root or, with move_files+target_root, the target root."""
    cleaned = []
    for part in parts:
        for segment in str(part).replace("\\", "/").split("/"):
            segment = segment.strip()
            if segment and segment not in (".", ".."):
                cleaned.append(segment)
    return cleaned


def proposed_folder(clip, dt, params):
    parts = []
    base = clip["bin_folder"] if params["keep_current_folder"] \
        else params["root_folder"]
    if base:
        parts.append(str(base).strip("/"))
    parts.extend(group_parts(clip, dt, params))
    return "/".join(clean_folder_parts(parts))


def sort_key(clip, dt, params):
    by = params["sort_by"]
    if by == "name":
        return (clip["name"].lower(),)
    if by == "duration":
        d = clip["duration_seconds"]
        return (d is None, d or 0.0, clip["name"].lower())
    if by == "type":
        return (clip["type"], clip["name"].lower())
    if by == "path":
        return ((clip["path"] or "").lower(),)
    return (dt is None, dt.timestamp() if dt else 0.0, clip["name"].lower())


def is_filtered(clip, params):
    ext = Path(clip["path"]).suffix.lower() if clip["path"] else ""
    if params["exclude_types"] and clip["type"] in params["exclude_types"]:
        return f"tipo excluído: {clip['type']}"
    if params["include_types"] and clip["type"] not in params["include_types"]:
        return f"tipo fora de include_types: {clip['type']}"
    norm = lambda xs: [x.lower() if x.startswith(".") else "." + x.lower()
                       for x in xs]
    if params["exclude_extensions"] and \
            ext in norm(params["exclude_extensions"]):
        return f"extensão excluída: {ext}"
    if params["include_extensions"] and \
            ext not in norm(params["include_extensions"]):
        return f"extensão fora de include_extensions: {ext or '(sem)'}"
    return None


def build_plan(clips, params, input_warnings=()):
    warnings = list(input_warnings)
    enriched = []
    for clip in clips:
        dt = clip_datetime(clip, params)
        enriched.append((clip, dt))
    enriched.sort(key=lambda cd: sort_key(cd[0], cd[1], params),
                  reverse=bool(params["sort_reverse"]))

    actions, skipped = [], []
    taken = {}  # (pasta, nome) -> clip_id, p/ detectar colisão
    collisions = 0
    index = params["index_start"]

    for clip, dt in enriched:
        reason = is_filtered(clip, params)
        if reason:
            skipped.append({"clip_id": clip["id"], "name": clip["name"],
                            "path": clip["path"], "reason": reason})
            continue

        folder = proposed_folder(clip, dt, params)
        ext = Path(clip["path"]).suffix if clip["path"] else ""
        if params["rename_template"]:
            values = {
                "name": clip["name"],
                "type": clip["type"],
                "date": date_label(dt, params),
                "duration": format_duration(clip["duration_seconds"],
                                            params["duration_format"]),
                "index": index,
                "ext": ext.lstrip("."),
                "width": clip["width"] or "",
                "height": clip["height"] or "",
                "fps": clip["fps"] or "",
            }
            # {index} sem formato explícito usa index_padding; {index:03d}
            # continua valendo como formato numérico normal.
            template = params["rename_template"]
            if params["index_padding"]:
                template = template.replace(
                    "{index}",
                    str(index).zfill(params["index_padding"]))
            try:
                raw_name = template.format(**values)
            except (ValueError, IndexError, KeyError) as exc:
                raise ValidationError(
                    f"rename_template inválido: {exc}") from exc
            new_name = sanitize_name(raw_name, params)
        else:
            new_name = clip["name"]
        index += 1

        key_name = new_name.lower() if params["collision_case_insensitive"] \
            else new_name
        key = (folder.lower() if params["collision_case_insensitive"]
               else folder, key_name)
        if key in taken:
            collisions += 1
            policy = params["collision_policy"]
            if policy == "error":
                raise ValidationError(
                    f"colisão de nome: '{new_name}' em '{folder or '/'}' "
                    f"(clips {taken[key]} e {clip['id']})")
            if policy == "skip":
                skipped.append({"clip_id": clip["id"], "name": clip["name"],
                                "path": clip["path"],
                                "reason": f"colisão com {taken[key]}: "
                                          f"'{new_name}' em '{folder or '/'}'"})
                continue
            n = 2
            sep = params["name_separator"]
            while True:
                candidate = f"{new_name} ({n})" if sep == " " \
                    else f"{new_name}{sep}{n}"
                ckey = (key[0], candidate.lower()
                        if params["collision_case_insensitive"] else candidate)
                if ckey not in taken:
                    new_name, key = candidate, ckey
                    break
                n += 1
        taken[key] = clip["id"]

        proposed_path = None
        if params["move_files"] and clip["path"]:
            if params["target_root"]:
                # Com target_root, a pasta virtual inteira vira caminho.
                base = Path(params["target_root"]).expanduser()
                sub = Path(folder) if folder else Path()
            else:
                # Sem target_root, só os níveis do agrupamento viram
                # subpastas da pasta atual do arquivo; root_folder e
                # keep_current_folder são conceitos do bin, não do disco.
                base = Path(clip["path"]).expanduser().parent
                sub = Path(*clean_folder_parts(group_parts(clip, dt, params)))
            file_name = new_name if new_name.lower().endswith(ext.lower()) \
                or not ext else new_name + ext
            proposed_path = str(base / sub / file_name)

        reasons = []
        if folder != clip["bin_folder"]:
            reasons.append(f"pasta do bin: '{clip['bin_folder'] or '/'}' "
                           f"-> '{folder or '/'}'")
        if new_name != clip["name"]:
            reasons.append(f"nome: '{clip['name']}' -> '{new_name}'")
        if proposed_path and clip["path"] and \
                os.path.normpath(proposed_path) != \
                os.path.normpath(os.path.expanduser(clip["path"])):
            reasons.append("arquivo seria movido (só com --confirm)")
        if not reasons:
            reasons.append("já organizado (nenhuma mudança)")

        actions.append({
            "clip_id": clip["id"],
            "type": clip["type"],
            "duration_seconds": clip["duration_seconds"],
            "date": dt.isoformat() if dt else None,
            "current_name": clip["name"],
            "proposed_name": new_name,
            "current_bin_folder": clip["bin_folder"],
            "proposed_bin_folder": folder,
            "source_path": clip["path"],
            "proposed_path": proposed_path,
            "changed": bool(folder != clip["bin_folder"]
                            or new_name != clip["name"]
                            or (proposed_path and clip["path"] and
                                os.path.normpath(proposed_path) !=
                                os.path.normpath(
                                    os.path.expanduser(clip["path"])))),
            "reasons": reasons,
        })

    by_type, by_folder = {}, {}
    for a in actions:
        by_type[a["type"]] = by_type.get(a["type"], 0) + 1
        by_folder[a["proposed_bin_folder"] or "/"] = \
            by_folder.get(a["proposed_bin_folder"] or "/", 0) + 1

    plan = {
        "schema_version": SCHEMA_VERSION,
        "script": SCRIPT_ID,
        "script_version": SCRIPT_VERSION,
        "dry_run": True,
        "parameters": params,
        "summary": {
            "total_clips": len(clips),
            "planned": len(actions),
            "changed": sum(1 for a in actions if a["changed"]),
            "skipped": len(skipped),
            "collisions_resolved": collisions,
            "by_type": dict(sorted(by_type.items())),
            "by_folder": dict(sorted(by_folder.items())),
            "moves_files": bool(params["move_files"]),
        },
        "actions": actions,
        "skipped": skipped,
        "warnings": warnings,
        "apply": {
            "requires_confirmation": True,
            "how": "python3 organize_bin.py --apply --plan <plano.json> "
                   "--confirm <plan_id>",
            "note": "Sem --confirm <plan_id> exato nada é movido. Mudanças "
                    "de pasta/nome no bin são devolvidas em JSON para o "
                    "editor/MCP aplicarem com undo; este script só move "
                    "arquivos no disco se parameters.move_files=true.",
        },
    }
    if params["include_timestamp"]:
        plan["generated_at"] = datetime.now(timezone.utc).isoformat()
    plan["plan_id"] = compute_plan_id(plan)
    return plan


def compute_plan_id(plan):
    """Hash do conteúdo que importa (parâmetros + ações), sem timestamp."""
    canonical = json.dumps(
        {"parameters": plan.get("parameters"),
         "actions": plan.get("actions")},
        sort_keys=True, ensure_ascii=False, separators=(",", ":"))
    return hashlib.sha256(canonical.encode("utf-8")).hexdigest()


# --------------------------------------------------------------------------
# Aplicação (só com confirmação exata)
# --------------------------------------------------------------------------
def apply_plan(plan, confirm, undo_log_path=None):
    expected = compute_plan_id(plan)
    if plan.get("plan_id") != expected:
        raise ValidationError(
            "plano adulterado ou de outra versão: plan_id não confere com "
            "o conteúdo; gere um plano novo (dry-run) e confirme de novo")
    if not confirm or confirm != expected:
        return {"applied": False, "refused": True,
                "reason": "confirmação ausente ou diferente do plan_id; "
                          "nada foi movido",
                "plan_id": expected}, EXIT_CONFIRMATION

    params = plan.get("parameters") or {}
    moves = [a for a in plan.get("actions", [])
             if params.get("move_files") and a.get("proposed_path")
             and a.get("source_path")
             and os.path.normpath(a["proposed_path"]) !=
             os.path.normpath(os.path.expanduser(a["source_path"]))]

    # Pré-validação completa ANTES de mover qualquer coisa.
    problems = []
    seen_dests = set()
    for a in moves:
        src = Path(a["source_path"]).expanduser()
        dst = Path(a["proposed_path"]).expanduser()
        if not src.is_file():
            problems.append(f"origem não existe: {src}")
        if dst.exists() or os.path.normpath(str(dst)) in seen_dests:
            problems.append(f"destino já existe (nunca sobrescreve): {dst}")
        seen_dests.add(os.path.normpath(str(dst)))
    if problems:
        return {"applied": False, "refused": True,
                "reason": "pré-validação falhou; nada foi movido",
                "problems": problems, "plan_id": expected}, EXIT_APPLY_FAILED

    undo = {"plan_id": expected, "script": SCRIPT_ID,
            "applied_at": datetime.now(timezone.utc).isoformat(),
            "moves": [{"from": str(Path(a["source_path"]).expanduser()),
                       "to": str(Path(a["proposed_path"]).expanduser())}
                      for a in moves]}
    if moves:
        log_path = Path(undo_log_path).expanduser() if undo_log_path else \
            Path.cwd() / f"organize-bin-undo-{expected[:12]}.json"
        log_path.write_text(json.dumps(undo, ensure_ascii=False, indent=2),
                            encoding="utf-8")
    else:
        log_path = None

    done, errors = [], []
    for a in moves:
        src = Path(a["source_path"]).expanduser()
        dst = Path(a["proposed_path"]).expanduser()
        try:
            dst.parent.mkdir(parents=True, exist_ok=True)
            if dst.exists():  # corrida entre pré-validação e movimento
                raise FileExistsError(f"destino surgiu no meio: {dst}")
            shutil.move(str(src), str(dst))
            done.append({"from": str(src), "to": str(dst)})
        except OSError as exc:
            errors.append({"from": str(src), "to": str(dst),
                           "error": str(exc)})
            break  # para no primeiro erro; undo log cobre o que já moveu

    result = {
        "applied": not errors,
        "plan_id": expected,
        "moved_files": done,
        "errors": errors,
        "undo_log": str(log_path) if log_path else None,
        "virtual_bin_changes": [
            {"clip_id": a["clip_id"],
             "proposed_name": a["proposed_name"],
             "proposed_bin_folder": a["proposed_bin_folder"]}
            for a in plan.get("actions", []) if a.get("changed")],
        "note": "virtual_bin_changes devem ser aplicadas pelo editor/MCP "
                "com undo transacional; este script não edita .kdenlive.",
    }
    return result, (EXIT_OK if not errors else EXIT_APPLY_FAILED)


# --------------------------------------------------------------------------
# CLI
# --------------------------------------------------------------------------
def build_parser():
    p = argparse.ArgumentParser(
        prog="organize_bin.py",
        description="Plano de organização/renomeação do bin por "
                    "tipo/data/duração. Dry-run por padrão: nunca move "
                    "arquivo sem --apply --confirm <plan_id>.")
    src = p.add_mutually_exclusive_group()
    src.add_argument("--input", metavar="ARQUIVO",
                     help="JSON com clips ('-' = stdin)")
    src.add_argument("--scan-dir", metavar="PASTA",
                     help="varrer pasta de mídia em vez de ler JSON")
    p.add_argument("--params", metavar="ARQUIVO",
                   help="JSON com parâmetros (ver manifest.json)")
    p.add_argument("--output", metavar="ARQUIVO",
                   help="gravar o plano neste arquivo (padrão: stdout)")
    p.add_argument("--compact", action="store_true",
                   help="JSON compacto em vez de indentado")
    # Atalhos para os parâmetros mais usados (sobrescrevem --params).
    p.add_argument("--group-by", help="ex.: type,date,duration (vazio = nenhum)")
    p.add_argument("--root-folder")
    p.add_argument("--keep-current-folder", action="store_true", default=None)
    p.add_argument("--date-granularity", choices=("day", "month", "year"))
    p.add_argument("--date-source",
                   choices=("auto", "recorded", "created", "modified",
                            "file_mtime"))
    p.add_argument("--duration-thresholds",
                   help="segundos separados por vírgula, ex.: 10,60,300")
    p.add_argument("--duration-labels",
                   help="rótulos separados por ';' (faixas + 1)")
    p.add_argument("--rename-template",
                   help="ex.: '{date}_{type}_{index:03d}_{name}'")
    p.add_argument("--sort-by",
                   choices=("name", "date", "duration", "type", "path"))
    p.add_argument("--sort-reverse", action="store_true", default=None)
    p.add_argument("--index-start", type=int)
    p.add_argument("--index-padding", type=int)
    p.add_argument("--name-case", choices=("keep", "lower", "upper", "title"))
    p.add_argument("--name-separator", choices=(" ", "_", "-"))
    p.add_argument("--strip-accents", action="store_true", default=None)
    p.add_argument("--max-name-length", type=int)
    p.add_argument("--include-types", help="separados por vírgula")
    p.add_argument("--exclude-types", help="separados por vírgula")
    p.add_argument("--include-extensions", help="ex.: .mp4,.mov")
    p.add_argument("--exclude-extensions", help="ex.: .tmp,.srt")
    p.add_argument("--collision-policy", choices=("suffix", "skip", "error"))
    p.add_argument("--move-files", action="store_true", default=None,
                   help="incluir movimento de arquivos no plano (aplicar "
                        "ainda exige --confirm <plan_id>)")
    p.add_argument("--target-root",
                   help="raiz de destino dos arquivos movidos")
    p.add_argument("--no-probe-duration", action="store_true",
                   help="não chamar ffprobe ao varrer pasta")
    p.add_argument("--no-scan-recursive", action="store_true")
    # Aplicação de um plano já gerado.
    p.add_argument("--apply", action="store_true",
                   help="aplicar --plan (exige --confirm <plan_id>)")
    p.add_argument("--plan", metavar="ARQUIVO", help="plano JSON gerado antes")
    p.add_argument("--confirm", metavar="PLAN_ID",
                   help="token de confirmação = plan_id do plano")
    p.add_argument("--undo-log", metavar="ARQUIVO",
                   help="onde gravar o log de desfazer ao aplicar")
    p.add_argument("--version", action="version",
                   version=f"{SCRIPT_ID} {SCRIPT_VERSION}")
    return p


def cli_overrides(args):
    def csv(value):
        return [v.strip() for v in value.split(",") if v.strip()] \
            if value is not None else None

    overrides = {
        "root_folder": args.root_folder,
        "keep_current_folder": args.keep_current_folder,
        "date_granularity": args.date_granularity,
        "date_source": args.date_source,
        "rename_template": args.rename_template,
        "sort_by": args.sort_by,
        "sort_reverse": args.sort_reverse,
        "index_start": args.index_start,
        "index_padding": args.index_padding,
        "name_case": args.name_case,
        "name_separator": args.name_separator,
        "strip_accents": args.strip_accents,
        "max_name_length": args.max_name_length,
        "include_types": csv(args.include_types),
        "exclude_types": csv(args.exclude_types),
        "include_extensions": csv(args.include_extensions),
        "exclude_extensions": csv(args.exclude_extensions),
        "collision_policy": args.collision_policy,
        "move_files": args.move_files,
        "target_root": args.target_root,
    }
    if args.group_by is not None:
        overrides["group_by"] = csv(args.group_by) or []
    if args.duration_thresholds is not None:
        try:
            overrides["duration_thresholds"] = [
                float(v) for v in csv(args.duration_thresholds)]
        except ValueError as exc:
            raise ValidationError(
                f"--duration-thresholds inválido: {exc}") from exc
    if args.duration_labels is not None:
        overrides["duration_labels"] = [
            v.strip() for v in args.duration_labels.split(";")]
    if args.no_probe_duration:
        overrides["probe_duration"] = False
    if args.no_scan_recursive:
        overrides["scan_recursive"] = False
    return overrides


def load_json_file(path, what):
    try:
        text = sys.stdin.read() if path == "-" else \
            Path(path).expanduser().read_text(encoding="utf-8")
    except OSError as exc:
        raise ValidationError(f"não consegui ler {what} '{path}': {exc}")
    try:
        return json.loads(text)
    except json.JSONDecodeError as exc:
        raise ValidationError(f"{what} não é JSON válido: {exc}")


def emit(payload, output, compact):
    text = json.dumps(payload, ensure_ascii=False,
                      indent=None if compact else 2,
                      separators=(",", ":") if compact else None)
    if output:
        Path(output).expanduser().write_text(text + "\n", encoding="utf-8")
        print(json.dumps({"written": str(Path(output).expanduser()),
                          "plan_id": payload.get("plan_id"),
                          "dry_run": payload.get("dry_run", False)},
                         ensure_ascii=False))
    else:
        print(text)


def main(argv=None):
    args = build_parser().parse_args(argv)
    try:
        if args.apply:
            if not args.plan:
                raise ValidationError("--apply exige --plan <plano.json>")
            plan = load_json_file(args.plan, "plano")
            result, code = apply_plan(plan, args.confirm, args.undo_log)
            emit(result, None, args.compact)
            return code

        file_params = load_json_file(args.params, "parâmetros") \
            if args.params else {}
        if not isinstance(file_params, dict):
            raise ValidationError("--params deve ser um objeto JSON")
        params = merge_params(file_params, cli_overrides(args))

        warnings = []
        if args.scan_dir:
            clips, warnings = scan_directory(args.scan_dir, params)
        elif args.input:
            data = load_json_file(args.input, "entrada")
            raw_clips = data.get("clips") if isinstance(data, dict) else data
            if not isinstance(raw_clips, list):
                raise ValidationError(
                    "entrada deve ser lista de clips ou {\"clips\": [...]}")
            clips = [normalize_clip(c, i + 1)
                     for i, c in enumerate(raw_clips)]
        else:
            raise ValidationError(
                "informe --input <clips.json> ou --scan-dir <pasta> "
                "(ou --apply --plan <plano.json> --confirm <plan_id>)")

        plan = build_plan(clips, params, warnings)
        emit(plan, args.output, args.compact)
        return EXIT_OK
    except ValidationError as exc:
        print(json.dumps({"error": str(exc)}, ensure_ascii=False),
              file=sys.stderr)
        return EXIT_VALIDATION


if __name__ == "__main__":
    sys.exit(main())
