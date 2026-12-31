#!/usr/bin/env python3
"""A24 i18n/unicode integration tests for the ArtCraft proxy.

Executes the real surface (catalog routing, discovery, launcher,
round-trip, MCP client, `artcraft` proxy tool through the real
ToolRegistry) against a fake `<app>-cli mcp` (fake_i18n_mcp.py) living
in CJK/emoji/RTL paths. Oracle: names, messages and paths round-trip
byte-exact; a tool the proxy lists is a tool the proxy can call;
dangerous names (emoji/bidi-control/space/overlong) are dropped and
disclosed, never listed-then-rejected; truncated diagnostics stay
valid Unicode; locale (tr_TR/ar_EG/ja_JP, LC_ALL=C) changes nothing
about identifiers.

Run: python3 tests/artcraft/test_i18n.py [source-root]
(source-root defaults to the repo root; orig/work copies also work.)
"""
import json, os, pathlib, re, shutil, subprocess, sys, tempfile, time

HERE = pathlib.Path(__file__).resolve().parent
ROOT = pathlib.Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else HERE.parents[1]

results = []
def check(name, cond, detail=""):
    results.append((name, bool(cond), detail))
    print(f"{'PASS' if cond else 'FAIL'} {name}" + (f"  {detail}" if detail and not cond else ""))

def build(tmp):
    moc = shutil.which("moc") or "/usr/lib/qt6/libexec/moc"
    moc_cpp = tmp / "moc_launcher.cpp"
    subprocess.run([moc, "-I", str(HERE / "stub"),
                    str(ROOT / "src/artcraft/artcraftlauncher.h"),
                    "-o", str(moc_cpp)], check=True)
    cflags = subprocess.check_output(
        ["pkg-config", "--cflags", "--libs", "Qt6Core"], text=True).split()
    exe = tmp / "i18n_harness"
    subprocess.run(
        ["g++", "-std=c++17", "-fPIC", "-Wall", "-Wextra",
         "-I", str(HERE / "stub"), "-I", str(ROOT / "src"),
         "-I", str(ROOT / "src/mcp/tools"),
         str(HERE / "i18n_harness.cpp"),
         str(ROOT / "src/mcp/tools/artcraft_tools.cpp"),
         str(ROOT / "src/mcp/tools/toolregistry.cpp"),
         str(moc_cpp), "-o", str(exe)] + cflags,
        check=True, env={**os.environ, "TMPDIR": str(tmp)})
    return exe

def main():
    tmp = pathlib.Path(tempfile.mkdtemp(prefix="a24-i18n-"))
    exe = build(tmp)

    # Unicode home / bin dirs: CJK + emoji + RTL + space.
    home = tmp / "家 🎨 مرحبا"
    bindir = home / ".local" / "bin"
    bindir.mkdir(parents=True)
    log = tmp / "calls.log"
    gui_log = tmp / "gui-argv.bin"
    cli = bindir / "photocraft-cli"
    cli.write_text("#!/bin/sh\nexec python3 \"%s\" \"$@\"\n" % (HERE / "fake_i18n_mcp.py"))
    cli.chmod(0o755)
    gui = bindir / "photocraft"
    gui.write_text("#!/usr/bin/env python3\nimport os,sys\n"
                   "open(os.environ['GUI_LOG'],'wb').write("
                   "b'\\0'.join(a.encode() for a in sys.argv[1:]))\n")
    gui.chmod(0o755)

    env = {**os.environ, "HOME": str(home), "PATH": str(bindir) + ":/usr/bin:/bin",
           "FAKE_LOG": str(log), "GUI_LOG": str(gui_log), "LC_ALL": "C"}
    env.pop("ART_CRAFT_CLI", None)

    def run(*args, extra_env=None):
        e = {**env, **(extra_env or {})}
        out = subprocess.run([str(exe), *args], capture_output=True,
                             env=e, timeout=60)
        # Output must be strict UTF-8 JSON: lone surrogates or split
        # sequences make .decode()/encode() blow up here.
        text = out.stdout.decode("utf-8")
        obj = json.loads(text)
        try:
            json.dumps(obj, ensure_ascii=False).encode("utf-8")
        except UnicodeEncodeError:
            obj["_invalidUnicode"] = True  # lone surrogate reached caller
        return obj

    def proxy(args, **kw):
        f = tmp / "args.json"
        f.write_text(json.dumps(args, ensure_ascii=False), encoding="utf-8")
        return run("proxy", str(f), **kw)

    def calls():
        if not log.exists():
            return []
        return [json.loads(l) for l in log.read_text(encoding="utf-8").splitlines()]

    # --- discovery in unicode HOME under LC_ALL=C ---------------------
    apps = {a["id"]: a for a in run("discover")["apps"]}
    check("discover-unicode-home", apps["photocraft"]["installed"]
          and apps["photocraft"]["cli"] == str(cli), str(apps["photocraft"]))

    # --- tools/list: listed => callable, dangerous dropped+counted ----
    r = proxy({"action": "tools", "app": "photocraft"})
    listed = [t["name"] for t in r["structured"].get("tools", [])] if r["ok"] else []
    expect_listed = ["adjust", "中文工具", "caf\u00e9_tool", "cafe\u0301_tool",
                     "أداة_عربية", "err-unicode", "iserr-unicode",
                     "lone-surrogate", "invalid-utf8"]
    check("tools-list-unicode-names", r["ok"] and listed == expect_listed,
          f"listed={listed!r} err={r['error']!r}")
    check("tools-list-dropped-disclosed",
          r["structured"].get("droppedTools") == 6,
          f"dropped={r['structured'].get('droppedTools')!r} listed={listed!r}")
    proxies = [t.get("proxyName") for t in r["structured"].get("tools", [])]
    check("tools-list-proxynames",
          proxies == [f"artcraft.photocraft.{n}" for n in expect_listed],
          f"{proxies!r}")

    # --- call every listed unicode name: forwarded byte-exact ---------
    for name in ["中文工具", "caf\u00e9_tool", "cafe\u0301_tool", "أداة_عربية"]:
        before = len(calls())
        r = proxy({"action": "call", "app": "photocraft", "tool": name,
                   "arguments": {"path": "/tmp/写真 🎨 مرحبا.png",
                                 "emoji": "👨‍👩‍👧‍👦", "rtl": "مرحبا abc 123",
                                 "結合キー": "値"}})
        got = calls()[before:]
        check(f"call-{name!r}", r["ok"] and len(got) == 1
              and got[0]["name"] == name
              and got[0]["arguments"]["path"] == "/tmp/写真 🎨 مرحبا.png"
              and got[0]["arguments"]["emoji"] == "👨‍👩‍👧‍👦"
              and got[0]["arguments"].get("結合キー") == "値",
              f"ok={r['ok']} err={r['error']!r} got={got!r}")

    # --- dangerous names rejected before spawn ------------------------
    for name in ["emoji🎨tool", "bad\u202etool", "tool name", "x" * 300,
                 "adjust\n{}", "café tool"]:
        before = len(calls())
        r = proxy({"action": "call", "app": "photocraft", "tool": name,
                   "arguments": {}})
        check(f"reject-{name[:12]!r}", not r["ok"] and len(calls()) == before,
              f"ok={r['ok']} err={r['error']!r}")

    # --- unicode error messages surface exact -------------------------
    r = proxy({"action": "call", "app": "photocraft", "tool": "err-unicode",
               "arguments": {}})
    check("error-message-unicode", not r["ok"]
          and "错误：ファイルが見つかりません مرحبا 🎨" in r["error"], repr(r["error"]))
    r = proxy({"action": "call", "app": "photocraft", "tool": "iserr-unicode",
               "arguments": {}})
    check("iserror-text-unicode", not r["ok"]
          and "실패: 写真🎨 مرحبا" in r["error"], repr(r["error"]))

    # --- hostile unicode from the app: no lone surrogates escape ------
    r = proxy({"action": "call", "app": "photocraft", "tool": "lone-surrogate",
               "arguments": {}})
    check("lone-surrogate-sanitized", not r["ok"]
          and not r.get("_invalidUnicode")
          and "\ud800" not in r["error"] and "�" in r["error"], repr(r["error"]))
    r = proxy({"action": "call", "app": "photocraft", "tool": "invalid-utf8",
               "arguments": {}})
    check("invalid-utf8-no-crash", isinstance(r["ok"], bool), repr(r)[:200])

    # --- stderr tail truncation stays valid Unicode -------------------
    for mode, needle in [("stderr-cjk", "あ"), ("stderr-emoji", "🎨")]:
        r = run("client-call", str(cli), "adjust",
                extra_env={"FAKE_MODE": mode})
        tail = r["error"]
        check(f"{mode}-tail-valid", not r["ok"] and needle in tail
              and "�" not in tail and len(tail) < 700
              and not r.get("_invalidUnicode"), repr(tail[:120]))
    r = run("client-call", str(cli), "adjust",
            extra_env={"FAKE_MODE": "stderr-combining"})
    shown = r["error"].split("server stderr: ", 1)[-1]
    check("stderr-combining-not-orphaned", not r["ok"]
          and not shown.startswith("\u0301"), repr(shown[:40]))
    r = run("client-call", str(cli), "adjust",
            extra_env={"FAKE_MODE": "stderr-bidi"})
    check("stderr-bidi-stripped", not r["ok"] and "مرحبا" in r["error"]
          and "\u202e" not in r["error"], repr(r["error"]))

    # --- launcher: unicode path argv byte-exact (by extension) --------
    for fname in ["写真 🎨 مرحبا.png", "cafe\u0301.png", "a\nb.png",
                  "bad\u202ename.png"]:
        if gui_log.exists():
            gui_log.unlink()
        path = tmp / fname
        path.write_bytes(b"png")
        r = run("launch", str(path))
        for _ in range(50):
            if gui_log.exists():
                break
            time.sleep(0.1)
        got = gui_log.read_bytes() if gui_log.exists() else b""
        check(f"launch-{fname[:10]!r}", r["error"] == ""
              and got == str(path).encode(), f"err={r['error']!r} argv={got!r}")
    (tmp / "写真.unknownext").write_bytes(b"x"); r = run("launch", str(tmp / "写真.unknownext"))
    check("launch-unknown-ext-message", ("No ArtCraft app" in r["error"] or "Craft Anything" in r["error"] or "not installed" in r["error"]),  # A01 fallback
          repr(r["error"]))

    # --- round-trip: unicode names preserved, history exact -----------
    for fname in ["写真🎨.png", "cafe\u0301.png", "مرحبا.png"]:
        orig = tmp / fname
        edited = tmp / ("edited-" + fname)
        orig.write_bytes(b"orig")
        edited.write_bytes(b"edited-bytes")
        r = run("roundtrip", str(orig), str(edited))
        dest = pathlib.Path(r["dest"]) if r["dest"] else None
        hist = pathlib.Path(str(orig) + ".artcraft-history.json")
        hist_ok = hist.exists() and json.loads(
            hist.read_text(encoding="utf-8"))[-1]["version"] == r["dest"]
        check(f"roundtrip-{fname[:10]!r}", dest is not None
              and dest.name == fname.rsplit(".", 1)[0] + ".v2.png"
              and dest.read_bytes() == b"edited-bytes" and hist_ok,
              f"dest={r['dest']!r}")

    # --- extension routing + locale independence ----------------------
    for ext, want in [("PNG", "photocraft"), ("png", "photocraft"),
                      ("TIFF", "photocraft"), ("SVG", "vectorcraft")]:
        r = run("ext", ext, "image")
        check(f"ext-{ext}", r["app"] == want, repr(r))
    for loc in ["tr_TR", "ar_EG", "ja_JP", "de_DE"]:
        r = run("locale-probe", extra_env={"HARNESS_LOCALE": loc})
        check(f"locale-{loc}", r["tiffApp"] == "photocraft"
              and r["lowerI"] == "tiff" and r["argInt"] == "limit 100000",
              repr(r))
        r = proxy({"action": "call", "app": "photocraft", "tool": "中文工具",
                   "arguments": {}}, extra_env={"HARNESS_LOCALE": loc})
        check(f"locale-{loc}-call", r["ok"], repr(r["error"]))

    failed = [n for n, ok, _ in results if not ok]
    print(f"\n{len(results) - len(failed)}/{len(results)} passed"
          + (f"; FAILED: {failed}" if failed else ""))
    return 1 if failed else 0

if __name__ == "__main__":
    sys.exit(main())
