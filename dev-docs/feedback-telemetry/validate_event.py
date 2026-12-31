# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
#!/usr/bin/env python3
"""Validate one telemetry event against the allowlist contract.

Stdlib only. Mirrors event.schema.json plus rules JSON Schema cannot
express: no paths, URLs, e-mails or token-looking strings anywhere.
Usage: validate_event.py event.json | --self-test
Exit 0 = allowed to leave the machine; 1 = must be dropped.
"""
import json, re, sys

EVENTS = {"app_started", "mcp_session_started", "tool_call_finished",
          "render_finished", "crash_report_offered"}
ALLOWED = {"schema_version", "event", "day", "app_version", "os_family",
           "arch", "locale_language", "install_id", "mode", "protocol_era",
           "tool", "outcome", "duration_bucket", "preset_family"}
REQUIRED = {"schema_version", "event", "day", "app_version", "os_family",
            "arch", "install_id"}
ENUMS = {
    "os_family": {"linux", "windows", "macos", "other"},
    "arch": {"x86_64", "arm64", "other"},
    "mode": {"stdio", "http", "bridge"},
    "protocol_era": {"modern", "legacy"},
    "outcome": {"ok", "error", "cancelled", "sent", "declined"},
    "duration_bucket": {"<1s", "1-10s", "10-60s", ">60s"},
    "preset_family": {"youtube", "vertical-social", "broadcast",
                      "archive", "custom", "other"},
}
PER_EVENT = {
    "mcp_session_started": {"mode", "protocol_era"},
    "tool_call_finished": {"tool", "outcome", "duration_bucket"},
    "render_finished": {"outcome", "duration_bucket", "preset_family"},
    "crash_report_offered": {"outcome"},
}
PATTERNS = {
    "day": r"^[0-9]{4}-[0-9]{2}-[0-9]{2}$",
    "app_version": r"^[0-9]+\.[0-9]+\.[0-9]+([-.+][A-Za-z0-9.-]+)?$",
    "locale_language": r"^[a-z]{2,3}$",
    "tool": r"^[a-z][a-z0-9_]{0,63}$",
    "install_id": r"^[0-9a-f]{8}-[0-9a-f]{4}-4[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}$",
}
FORBIDDEN = re.compile(r"(/|\\|://|@|\s|\.kdenlive|\.mlt)", re.I)

def validate(ev):
    errs = []
    if not isinstance(ev, dict):
        return ["event is not an object"]
    extra = set(ev) - ALLOWED
    if extra:
        errs.append(f"fields outside allowlist: {sorted(extra)}")
    missing = REQUIRED - set(ev)
    if missing:
        errs.append(f"missing required fields: {sorted(missing)}")
    if ev.get("schema_version") != 1:
        errs.append("schema_version must be 1")
    if ev.get("event") not in EVENTS:
        errs.append(f"unknown event: {ev.get('event')!r}")
    else:
        miss = PER_EVENT.get(ev["event"], set()) - set(ev)
        if miss:
            errs.append(f"{ev['event']} missing: {sorted(miss)}")
    for k, vals in ENUMS.items():
        if k in ev and ev[k] not in vals:
            errs.append(f"{k}={ev[k]!r} not in {sorted(vals)}")
    for k, pat in PATTERNS.items():
        if k in ev and not re.match(pat, str(ev[k])):
            errs.append(f"{k}={ev[k]!r} fails {pat}")
    for k, v in ev.items():
        if isinstance(v, str) and k not in ("day", "install_id") \
                and FORBIDDEN.search(v):
            errs.append(f"{k} looks like path/url/free text: {v!r}")
        if not isinstance(v, (str, int)):
            errs.append(f"{k} must be a scalar, got {type(v).__name__}")
    return errs

GOOD = {"schema_version": 1, "event": "tool_call_finished",
        "day": "2026-12-30", "app_version": "2.0.0", "os_family": "linux",
        "arch": "x86_64", "locale_language": "pt",
        "install_id": "123e4567-e89b-42d3-a456-426614174000",
        "tool": "timeline_edit", "outcome": "ok", "duration_bucket": "1-10s"}

def self_test():
    assert validate(GOOD) == [], validate(GOOD)
    bad = [dict(GOOD, project_path="/home/x/filme.kdenlive"),
           dict(GOOD, tool="timeline_edit /home/x"),
           dict(GOOD, event="prompt_sent"),
           {k: v for k, v in GOOD.items() if k != "outcome"},
           dict(GOOD, day="2026-12-30T11:14:00Z"),
           dict(GOOD, install_id="meu-pc-de-casa"),
           dict(GOOD, args={"clip": "clip:abc"})]
    for b in bad:
        assert validate(b), f"should reject: {b}"
    print(f"self-test ok: 1 accepted, {len(bad)} rejected")

if __name__ == "__main__":
    if sys.argv[1:] == ["--self-test"]:
        self_test()
    elif len(sys.argv) == 2:
        with open(sys.argv[1], encoding="utf-8") as fh:
            errors = validate(json.load(fh))
        print("\n".join(errors) if errors else "ok")
        sys.exit(1 if errors else 0)
    else:
        print(__doc__); sys.exit(2)
