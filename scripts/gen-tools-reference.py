#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Generate dev-docs/mcp/tools-reference.md from the MCP tool sources.

The registry is built in C++ (ToolDef structs in src/mcp/tools/*.cpp,
registered in order by src/mcp/mcpserverfactory.cpp; a later registration
with the same name replaces the earlier one). This script mirrors that:
it reads the factory order, extracts each addTool() chunk from the
register*() function that owns it, and pulls name/title/description,
the action enum, input properties and required fields out of the
QStringLiteral schema-building code.

It is a source extractor, not a C++ parser: schemas assembled through
shared helpers (mutationArgsSchema, addCommon, ...) are noted as such
instead of being fully expanded. When in doubt, tools/list on a running
server is the ground truth.

Usage: scripts/gen-tools-reference.py [--check]
  --check: exit 1 if the generated file differs from the committed one.
"""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
OUT = ROOT / "dev-docs" / "mcp" / "tools-reference.md"
FACTORY = ROOT / "src" / "mcp" / "mcpserverfactory.cpp"
TOOLS_DIR = ROOT / "src" / "mcp" / "tools"
PROTOCOL = ROOT / "src" / "mcp" / "protocol" / "protocol.cpp"

# QStringLiteral("...") or a plain "..." continuation piece
LIT = r'"((?:[^"\\]|\\.)*)"'


def unescape(s):
    return s.replace('\\"', '"').replace("\\\\", "\\").replace("\\n", " ")


def literals(text):
    return [unescape(m) for m in re.findall(LIT, text)]


def concat_literals(text):
    """Join adjacent QStringLiteral("...") pieces (C++ string concat)."""
    return "".join(literals(text))


def balanced(text, start, open_ch="(", close_ch=")"):
    """Return (inner, end_index) for the bracket pair opening at start."""
    depth = 0
    in_str = False
    esc = False
    for i in range(start, len(text)):
        c = text[i]
        if in_str:
            if esc:
                esc = False
            elif c == "\\":
                esc = True
            elif c == '"':
                in_str = False
            continue
        if c == '"':
            in_str = True
        elif c == open_ch:
            depth += 1
        elif c == close_ch:
            depth -= 1
            if depth == 0:
                return text[start + 1:i], i
    return text[start + 1:], len(text)


def function_body(text, fname):
    m = re.search(r"\b[\w:<>]+\s+" + re.escape(fname) + r"\s*\([^)]*\)\s*\{", text)
    if not m:
        return None
    inner, _ = balanced(text, m.end() - 1, "{", "}")
    return inner


def addtool_chunks(body):
    """Split a register function body into one chunk per addTool() call."""
    chunks = []
    pos = 0
    for m in re.finditer(r"registry\.addTool\(", body):
        _, end = balanced(body, m.end() - 1)
        chunks.append(body[pos:end + 1])
        pos = end + 1
    return chunks


def field_literal(chunk, field):
    m = re.search(r"def\." + field + r"\s*=\s*QStringLiteral\(", chunk)
    if not m:
        return None
    # description/title run to the terminating ';' at paren depth 0
    seg = chunk[m.start():]
    depth = 0
    in_str = False
    esc = False
    for i, c in enumerate(seg):
        if in_str:
            if esc:
                esc = False
            elif c == "\\":
                esc = True
            elif c == '"':
                in_str = False
            continue
        if c == '"':
            in_str = True
        elif c == "(":
            depth += 1
        elif c == ")":
            depth -= 1
        elif c == ";" and depth == 0:
            seg = seg[:i]
            break
    return concat_literals(seg)


def first_three_literals(call_args):
    """name/title/description from makeTool/makeDef/ToolDef{...} args.

    Each of the first three arguments is a (possibly concatenated)
    QStringLiteral; split top-level commas to isolate them.
    """
    parts, depth, in_str, esc, cur = [], 0, False, False, ""
    for c in call_args:
        if in_str:
            cur += c
            if esc:
                esc = False
            elif c == "\\":
                esc = True
            elif c == '"':
                in_str = False
            continue
        if c == '"':
            in_str = True
        elif c in "({[":
            depth += 1
        elif c in ")}]":
            depth -= 1
        elif c == "," and depth == 0:
            parts.append(cur)
            cur = ""
            if len(parts) == 3:
                break
            continue
        cur += c
    if len(parts) < 3:
        parts.append(cur)
    return [concat_literals(p) for p in parts[:3]]


HELPER_TYPES = {
    "stringProp": "string", "intProp": "integer", "frameProp": "integer",
    "boolProp": "boolean", "numberProp": "number", "enumProp": "enum",
    "limitProp": "integer", "cursorProp": "string",
    "sequenceIdProp": "string", "ranged": "number",
}


def enum_values(segment):
    """Enum values from enumProp({...}, desc) / enumProp(desc, {...}) /
    x.insert("enum", QJsonArray{...})."""
    vals = []
    for m in re.finditer(r"\{([^{}]*QStringLiteral[^{}]*)\}", segment):
        cand = literals(m.group(1))
        if cand and all(re.fullmatch(r"[a-z0-9_.\-]+", v) for v in cand):
            vals.extend(cand)
    m = re.search(r'"enum"\)\s*,\s*QJsonArray\{([^}]*)\}', segment)
    if m:
        vals.extend(literals(m.group(1)))
    # dedupe, keep order
    seen, out = set(), []
    for v in vals:
        if v not in seen:
            seen.add(v)
            out.append(v)
    return out


def prop_description(segment, enum_vals):
    """Longest descriptive literals in a property definition segment."""
    lits = [l for l in literals(segment)
            if l not in enum_vals and not l.startswith("^")
            and l not in ("string", "integer",
                          "boolean", "number",
                          "object", "array", "enum",
                          "type", "description",
                          "minimum", "maximum",
                          "pattern", "maxLength", "minLength")]
    desc = [l for l in lits if (" " in l or len(l) > 24) and "QStringLiteral(" not in l and ".insert(" not in l]
    return "".join(desc).strip()


def var_segment(chunk, var):
    """Definition + .insert(...) statements of a QJsonObject local.

    The definition scan respects string literals, so a ';' inside a
    description does not truncate it (the old index(';') cut)."""
    parts = []
    dm = re.search(r"QJsonObject\s+" + re.escape(var) + r"\s*=\s*", chunk)
    if dm:
        i = dm.end()
        depth = 0
        in_str = False
        esc = False
        while i < len(chunk):
            c = chunk[i]
            if in_str:
                if esc:
                    esc = False
                elif c == "\\":
                    esc = True
                elif c == '"':
                    in_str = False
            elif c == '"':
                in_str = True
            elif c in "([{":
                depth += 1
            elif c in ")]}":
                depth -= 1
            elif c == ";" and depth == 0:
                break
            i += 1
        parts.append(chunk[dm.start():i + 1])
    for vm in re.finditer(r"\b" + re.escape(var) + r"\.insert\(", chunk):
        _, vend = balanced(chunk, chunk.index("(", vm.start()))
        parts.append(chunk[vm.start():vend + 1])
    return "\n".join(parts)


def extract_properties(chunk):
    props = []  # (name, type, enum_values, description)
    seen = set()

    def add(name, segment):
        if name in seen or name in ("type", "properties", "required",
                                    "additionalProperties", "enum",
                                    "description", "minimum", "maximum"):
            return
        seen.add(name)
        helper = re.search(r"\b(\w+Prop|ranged)\s*\(", segment)
        ptype = HELPER_TYPES.get(helper.group(1)) if helper else None
        if ptype is None:
            m = re.search(r'prop\(QStringLiteral\("(\w+)"\)', segment) or \
                re.search(r'"type"\)\s*,\s*QStringLiteral\("(\w+)"\)', segment)
            ptype = m.group(1) if m else "?"
        vals = enum_values(segment) if (ptype == "enum" or name == "action"
                                        or '"enum"' in segment) else []
        if vals and ptype == "?":
            ptype = "enum"
        props.append((name, ptype, vals, prop_description(segment, vals)))

    # properties.insert("x", ...) / props.insert("x", ...)
    for m in re.finditer(r"\b(?:properties|props)\.insert\(QStringLiteral\(\"(\w+)\"\)", chunk):
        _, end = balanced(chunk, chunk.index("(", m.start()))
        segment = chunk[m.start():end + 1]
        var = re.search(r",\s*(\w+)\s*\)$", segment)
        if var:  # QJsonObject var built earlier: var.insert("type"/"enum"/"description", ...)
            segment += "\n" + var_segment(chunk, var.group(1))
        add(m.group(1), segment)
    # inline schema entries {QStringLiteral("x"), helperProp(...)}
    for m in re.finditer(r"\{QStringLiteral\(\"(\w+)\"\)\s*,\s*(\w+Prop|prop)\s*\(", chunk):
        _, end = balanced(chunk, chunk.index("(", m.start() + len(m.group(0)) - 1))
        add(m.group(1), chunk[m.start():end + 1])
    # action enum built as a separate QJsonObject (action.insert("enum",...))
    if "action" not in seen and re.search(r"\baction\.insert\(QStringLiteral\(\"enum\"\)", chunk):
        add("action", var_segment(chunk, "action"))
    return props


def extract_required(chunk):
    req = []
    for pat in (r'"required"\)\s*,\s*QJsonArray\{([^}]*)\}',
                r'required\s*=\s*QJsonArray\{([^}]*)\}',
                r'required\.insert\([^)]*\)'):
        for m in re.finditer(pat, chunk):
            if m.groups() and m.group(1):
                req.extend(literals(m.group(1)))
    # makeTool(name, title, desc, props, {required...}, handler)
    m = re.search(r"makeTool\(.*?,\s*props\s*,\s*\{([^}]*)\}", chunk, re.S)
    if m:
        req.extend(literals(m.group(1)))
    m = re.search(r"schemaOf\(properties\s*,\s*QJsonArray\{([^}]*)\}\)", chunk)
    if m:
        req.extend(literals(m.group(1)))
    m = re.search(r"objectSchema\(.*?,\s*QJsonArray\{([^}]*)\}\)", chunk, re.S)
    if m:
        req.extend(literals(m.group(1)))
    seen, out = set(), []
    for r in req:
        if r not in seen:
            seen.add(r)
            out.append(r)
    return out


def extract_annotations(chunk):
    hints = {}
    for hint in ("readOnlyHint", "destructiveHint", "idempotentHint",
                 "openWorldHint"):
        m = re.search(r'"' + hint + r'"\)\s*,\s*(true|false)', chunk)
        if m:
            hints[hint] = m.group(1) == "true"
    if "readOnlyAnnotations()" in chunk:
        hints.setdefault("readOnlyHint", True)
        hints.setdefault("destructiveHint", False)
    return hints


def extract_tool(chunk, source):
    name = field_literal(chunk, "name")
    title = field_literal(chunk, "title")
    desc = field_literal(chunk, "description")
    if name is None:
        m = re.search(r"(?:makeTool|makeDef)\(", chunk) or \
            re.search(r"ToolDef\{", chunk)
        if not m:
            return None
        open_ch = "(" if chunk[m.end() - 1] == "(" else "{"
        close_ch = ")" if open_ch == "(" else "}"
        args, _ = balanced(chunk, m.end() - 1, open_ch, close_ch)
        name, title, desc = first_three_literals(args)
    if not name:
        return None
    props = extract_properties(chunk)
    actions = []
    for pname, _t, vals, _d in props:
        if pname == "action":
            actions = vals
    notes = []
    if "mutationArgsSchema" in chunk:
        notes.append("also accepts the shared mutation args "
                     "(dry_run, expected_revision, confirm_token)")
    if "addCommon" in chunk or "sequence_id" in chunk and "makeTool" in chunk:
        if not any(p[0] == "sequence_id" for p in props):
            notes.append("also accepts sequence_id (shared)")
    return {
        "name": name, "title": title or "", "description": desc or "",
        "actions": actions, "props": props,
        "required": extract_required(chunk),
        "hints": extract_annotations(chunk),
        "notes": notes, "source": source,
    }


def app_status_tool():
    text = PROTOCOL.read_text()
    body = function_body(text, "appStatusToolDefinition") or ""
    name = re.search(r'tool\.insert\(QStringLiteral\("name"\)\s*,\s*QStringLiteral\("([^"]+)"\)', body)
    title = re.search(r'tool\.insert\(QStringLiteral\("title"\)\s*,\s*QStringLiteral\("([^"]+)"\)', body)
    desc_m = re.search(r'tool\.insert\(QStringLiteral\("description"\)\s*,\s*QStringLiteral\(', body)
    desc = ""
    if desc_m:
        seg = body[desc_m.end():]
        desc = concat_literals(seg[:seg.index("));")])
    return {"name": name.group(1) if name else "app_status",
            "title": title.group(1) if title else "",
            "description": desc, "actions": [], "props": [],
            "required": [], "hints": {"readOnlyHint": True},
            "notes": ["no input arguments"],
            "source": "src/mcp/protocol/protocol.cpp"}


def collect():
    factory = FACTORY.read_text()
    order = re.findall(r"\b(register\w+Tools)\s*\(server->registry\(\)\)", factory)
    files = {p.name: p.read_text() for p in TOOLS_DIR.glob("*.cpp")}
    tools = [app_status_tool()]
    for fname in order:
        for filename, text in files.items():
            body = function_body(text, fname)
            if body is None:
                continue
            for chunk in addtool_chunks(body):
                tool = extract_tool(chunk, f"src/mcp/tools/{filename}")
                if tool:
                    tools.append(tool)
            break
        else:
            print(f"warning: {fname} not found in src/mcp/tools/",
                  file=sys.stderr)
    # later registration replaces earlier, keeping first position
    final, pos = [], {}
    for tool in tools:
        if tool["name"] in pos:
            tool["supersedes"] = True
            final[pos[tool["name"]]] = tool
        else:
            pos[tool["name"]] = len(final)
            final.append(tool)
    return final


def md_escape(s):
    return s.replace("|", "\\|").replace("\n", " ")


def render(tools):
    lines = [
        "<!-- Generated by scripts/gen-tools-reference.py — do not edit by hand. -->",
        "",
        "# MCP tools reference",
        "",
        f"{len(tools)} tools, in registration order (a later registration "
        "with the same name replaces the earlier definition). Generated "
        "from the ToolDef sources; `tools/list` on a running server is "
        "the ground truth. Times are integer frames at the project fps; "
        "ids are stable prefixed strings (`clip:`, `track:`, `bin:`, "
        "`sequence:`, `effect:`, `composition:`).",
        "",
        "| Tool | Title | Actions | Read-only |",
        "|---|---|---|---|",
    ]
    for t in tools:
        actions = ", ".join(f"`{a}`" for a in t["actions"]) or "—"
        ro = "yes" if t["hints"].get("readOnlyHint") else "no"
        lines.append(f"| [`{t['name']}`](#{t['name']}) | "
                     f"{md_escape(t['title'])} | {actions} | {ro} |")
    lines.append("")
    for t in tools:
        lines += [f"## {t['name']}", ""]
        if t["title"]:
            lines += [f"**{t['title']}**", ""]
        if t["description"]:
            lines += [t["description"], ""]
        meta = [f"source: `{t['source']}`"]
        if t.get("supersedes"):
            meta.append("supersedes an earlier same-name registration")
        hints = [f"{k}={str(v).lower()}" for k, v in t["hints"].items()]
        if hints:
            meta.append("annotations: " + ", ".join(hints))
        lines += [" · ".join(meta), ""]
        if t["actions"]:
            lines += ["Actions: " + ", ".join(f"`{a}`" for a in t["actions"]), ""]
        if t["props"]:
            lines += ["| Argument | Type | Required | Description |",
                      "|---|---|---|---|"]
            for pname, ptype, vals, pdesc in t["props"]:
                typ = ptype
                if vals:
                    typ += " (" + ", ".join(f"`{v}`" for v in vals) + ")"
                req = "yes" if pname in t["required"] else ""
                lines.append(f"| `{pname}` | {typ} | {req} | "
                             f"{md_escape(pdesc)} |")
            lines.append("")
        for note in t["notes"]:
            lines += [f"_{note}._", ""]
    return "\n".join(lines).rstrip() + "\n"


def main():
    tools = collect()
    text = render(tools)
    if "--check" in sys.argv:
        current = OUT.read_text() if OUT.exists() else ""
        if current != text:
            print("tools-reference.md is stale; run "
                  "scripts/gen-tools-reference.py", file=sys.stderr)
            return 1
        print(f"tools-reference.md up to date ({len(tools)} tools)")
        return 0
    OUT.write_text(text)
    print(f"wrote {OUT.relative_to(ROOT)} ({len(tools)} tools)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
