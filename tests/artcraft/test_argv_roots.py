#!/usr/bin/env python3
"""Argv / automation-root tests for ArtCraftMcpClient::forApp (A17).

Oracle: the per-app argv evidence from real shipped CLIs in stability
areas A08 (image), A09 (video/audio) and A10 (docs), 2026-12-30:
- REQUIRE both roots (plain `mcp` refused): photo/fig/design/word.
- ACCEPT roots (initialize OK with them; confinement claimed, not yet
  proven on the real binaries): vector/effect/ani/sound/texture/material
  (A08/A09) and deck/pdf/cad (roots session in the pre-A10 harness,
  plain also OK in A10). Policy: pass roots, so the proxy is confined
  wherever the app supports it.
- REJECT roots: lightcraft (unknown option, A08), filmcraft (no answer
  with roots, plain OK, A09 -- weaker evidence, timeout not distinguished
  from rejection). Policy: plain `mcp`, documented unconfined.
- Plain OK, roots UNTESTED: gridcraft, craft-anything (A10). Policy:
  plain until a real-app test proves roots are accepted; guessing could
  break a working app.
- No public release found (A10): solid/note/mail. Policy: plain default
  if one ever appears; argv unknown, not evidence.

Fakes only: no downloaded binary is executed. The fake records the argv it
was spawned with and models write-root confinement; escape scenarios prove
the check detects both a conforming refusal and a non-conforming app that
writes outside its root. They do not prove real apps confine.

Run: python3 tests/artcraft/test_argv_roots.py
"""
import json, os, pathlib, subprocess, sys, tempfile

ROOT = pathlib.Path(__file__).parents[2]
FAKE = ROOT / "tests/artcraft/fake_argv_mcp.py"

ROOTS = ["photocraft", "figcraft", "designcraft", "wordcraft",          # require
         "vectorcraft", "effectcraft", "anicraft", "soundcraft",        # accept
         "texturecraft", "materialcraft", "deckcraft", "pdfcraft",
         "cadcraft"]
PLAIN = ["lightcraft", "filmcraft",          # reject roots
         "gridcraft", "craft-anything",      # roots untested
         "solidcraft", "notecraft", "mailcraft"]  # no release; default
assert len(ROOTS) + len(PLAIN) == 20

fails = []


def check(name, cond, detail=""):
    print(("PASS " if cond else "FAIL ") + name + ("" if cond else f"  {detail}"))
    if not cond:
        fails.append(name)


def build(tmp):
    exe = pathlib.Path(tmp) / "harness"
    flags = subprocess.check_output(
        ["pkg-config", "--cflags", "--libs", "Qt6Core"], text=True).split()
    subprocess.check_call(
        ["g++", "-std=c++17", "-fPIC", "-O1", "-Wall", "-Wextra",
         "-I", str(ROOT / "src"),
         str(ROOT / "tests/artcraft/argv_client_harness.cpp"),
         *flags, "-o", str(exe)])
    # A01: ART_CRAFT_CLI as a directory holding every <app>-cli.
    wrapper = pathlib.Path(tmp) / "fake-bin"
    wrapper.mkdir()
    for app in ROOTS + PLAIN:
        cli = wrapper / f"{app}-cli"
        cli.write_text(f'#!/bin/sh\nexec python3 "{FAKE}" "$@"\n')
        cli.chmod(0o755)
    return exe, wrapper


def run(exe, wrapper, tmp, app, op, *args, mode="conforming", cli=True):
    """One harness run in an isolated HOME/XDG under tmp/<app>-<op>-<mode>."""
    home = pathlib.Path(tmp) / f"home-{app}-{op}-{mode}-{len(list(pathlib.Path(tmp).glob('home-*')))}"
    (home / "data").mkdir(parents=True)
    argv_file = home / "argv.jsonl"
    env = dict(os.environ, HOME=str(home),
               XDG_DATA_HOME=str(home / "data"),
               XDG_CONFIG_HOME=str(home / "config"),
               FAKE_ARGV_FILE=str(argv_file), FAKE_MODE=mode)
    if cli:
        env["ART_CRAFT_CLI"] = str(wrapper)
    else:
        env.pop("ART_CRAFT_CLI", None)
        env["PATH"] = "/nonexistent"
    p = subprocess.run([str(exe), app, op, *args], env=env,
                       capture_output=True, text=True, timeout=30, cwd=home)
    lines = [json.loads(l) for l in p.stdout.splitlines() if l.startswith("{")]
    spawned = [json.loads(l) for l in argv_file.read_text().splitlines()] \
        if argv_file.exists() else []
    return (lines[0] if lines else {"ok": False, "error": p.stderr[:200]}), spawned, home


def root_of(spawned, home):
    """Spawned write root, or a dummy path when argv had none (pre-fix)."""
    if spawned and len(spawned[0]) > 4:
        return pathlib.Path(spawned[0][4])
    return home / "no-root-spawned"


def main():
    with tempfile.TemporaryDirectory() as tmp:
        exe, wrapper = build(tmp)

        # 1. Exact argv per app (all 20 catalog ids).
        for app in ROOTS:
            r, spawned, home = run(exe, wrapper, tmp, app, "list")
            root = home / "data" / "mcplive-a17" / "artcraft-automation" / app
            # AppDataLocation layout may add org/app segments; take spawned root.
            ok = r["ok"] and len(spawned) == 1 and spawned[0][:1] == ["mcp"] \
                and spawned[0][1:2] == ["--automation-read-root"] \
                and spawned[0][3:4] == ["--automation-write-root"] \
                and spawned[0][2] == spawned[0][4] \
                and pathlib.Path(spawned[0][2]).is_dir() \
                and spawned[0][2].endswith("/artcraft-automation/" + app)
            check(f"argv roots {app}", ok, f"r={r} spawned={spawned}")
        for app in PLAIN:
            r, spawned, _ = run(exe, wrapper, tmp, app, "list")
            check(f"argv plain {app}", r["ok"] and spawned == [["mcp"]],
                  f"r={r} spawned={spawned}")

        # 2. Write-root escape, conforming fake (photocraft = requires roots).
        r, spawned, home = run(exe, wrapper, tmp, "photocraft", "write", "inside.txt")
        root = root_of(spawned, home)
        check("write inside root ok", r["ok"] and (root / "inside.txt").exists(), str(r))
        for name, path in [("dotdot", "../escape.txt"),
                           ("absolute", None),  # filled below per-run
                           ("nested dotdot", "sub/../../escape2.txt")]:
            target = path or str(pathlib.Path(tmp) / "abs-escape.txt")
            r, spawned, home = run(exe, wrapper, tmp, "photocraft", "write", target)
            root = root_of(spawned, home)
            escaped = [p for p in home.rglob("escape*.txt")] + \
                      ([pathlib.Path(tmp) / "abs-escape.txt"]
                       if (pathlib.Path(tmp) / "abs-escape.txt").exists() else [])
            check(f"escape refused ({name})", not r["ok"] and not escaped,
                  f"r={r} escaped={escaped}")
        # Symlink inside the root pointing out must not launder the escape.
        r0, spawned, home = run(exe, wrapper, tmp, "photocraft", "list")
        root = root_of(spawned, home)
        outside = home / "outside"; outside.mkdir()
        root.mkdir(parents=True, exist_ok=True)  # no-op post-fix; pre-fix dummy
        (root / "link").symlink_to(outside)
        # Reuse same home: rerun manually so the symlink survives.
        env = dict(os.environ, HOME=str(home), XDG_DATA_HOME=str(home / "data"),
                   XDG_CONFIG_HOME=str(home / "config"),
                   ART_CRAFT_CLI=str(wrapper), FAKE_MODE="conforming",
                   FAKE_ARGV_FILE=str(home / "argv2.jsonl"))
        p = subprocess.run([str(exe), "photocraft", "write", "link/escape3.txt"],
                           env=env, capture_output=True, text=True, timeout=30)
        r = json.loads(p.stdout.strip().splitlines()[-1])
        check("escape refused (symlink in root)",
              not r["ok"] and not (outside / "escape3.txt").exists(), str(r))

        # 3. Non-conforming fake: escape happens and is DETECTED (teeth).
        r, spawned, home = run(exe, wrapper, tmp, "photocraft", "write",
                               "../escape.txt", mode="escaping")
        escaped = list(home.rglob("escape.txt"))
        check("escaping app detected (file outside root)",
              r["ok"] and len(escaped) == 1, f"r={r} escaped={escaped}")

        # 4. Plain app is unconfined: outside write succeeds (documented risk).
        r, spawned, home = run(exe, wrapper, tmp, "lightcraft", "write",
                               str(pathlib.Path(tmp) / "plain-outside.txt"))
        check("plain app unconfined (known risk)",
              r["ok"] and (pathlib.Path(tmp) / "plain-outside.txt").exists(), str(r))

        # 5. Error paths: bad automation root => clear error, NO spawn.
        def bad_root(name, setup):
            home = pathlib.Path(tmp) / f"bad-{name}"
            (home / "data").mkdir(parents=True)
            # Discover AppDataLocation layout from a good run is overkill:
            # pre-create every plausible segment via a probe run instead.
            r0, spawned, probe = run(exe, wrapper, tmp, "wordcraft", "list")
            rel = pathlib.Path("mcplive-a17/artcraft-automation/wordcraft") if len(spawned[0])<=4 else pathlib.Path(spawned[0][4]).relative_to(probe / "data")
            target = home / "data" / rel
            setup(target, home)
            env = dict(os.environ, HOME=str(home), XDG_DATA_HOME=str(home / "data"),
                       XDG_CONFIG_HOME=str(home / "config"),
                       ART_CRAFT_CLI=str(wrapper),
                       FAKE_ARGV_FILE=str(home / "argv.jsonl"))
            p = subprocess.run([str(exe), "wordcraft", "list"], env=env,
                               capture_output=True, text=True, timeout=30)
            r = json.loads(p.stdout.strip().splitlines()[-1])
            check(f"bad root refused, not spawned ({name})",
                  not r["ok"] and "automation root" in r["error"]
                  and not (home / "argv.jsonl").exists(), str(r))

        bad_root("root-is-file",
                 lambda t, h: (t.parent.mkdir(parents=True, exist_ok=True),
                               t.write_text("x")))
        bad_root("root-is-symlink",
                 lambda t, h: (t.parent.mkdir(parents=True, exist_ok=True),
                               (h / "elsewhere").mkdir(exist_ok=True),
                               t.symlink_to(h / "elsewhere")))
        bad_root("parent-is-file",
                 lambda t, h: (t.parent.parent.mkdir(parents=True, exist_ok=True),
                               t.parent.write_text("x")))

        # 6. Missing CLI: honest not-installed, no spawn, no hang.
        r, spawned, _ = run(exe, wrapper, tmp, "photocraft", "list", cli=False)
        check("missing CLI error", not r["ok"] and not spawned
              and "not installed" in r["error"], str(r))

    print(f"\n{len(fails)} failure(s)" if fails else "\nall checks passed")
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
