#!/usr/bin/env python3
"""Stability a08: ArtCraft Phases 25-26 (catalog, CLI discovery, launch, watcher).

Faithful <app>-cli / GUI mocks: log argv as JSON, support `mcp` (JSON-RPC-ish
initialize on stdio), --help/--version, and app behaviours (atomic save,
in-place edit, crash). Same harness source builds against orig/ or fixed
headers; expectations encode the FIXED behaviour, so orig/ must fail some.
TMPDIR is forced under a08/tmp (never /tmp).
"""
import argparse, json, os, pathlib, shutil, subprocess, sys, time

A08 = pathlib.Path(__file__).resolve().parents[2]
TMP = A08 / "tmp"; TMP.mkdir(parents=True, exist_ok=True)
os.environ["TMPDIR"] = str(TMP)

MOCK = '''#!{py}
import json, os, sys, time
log = os.environ.get("MOCK_LOG")
if log:
    with open(log, "a", encoding="utf-8") as f:
        f.write(json.dumps({{"argv0": os.path.basename(sys.argv[0]),
                             "args": sys.argv[1:], "cwd": os.getcwd()}}) + "\\n")
args = sys.argv[1:]
if args == ["--help"]:
    print("Usage: %s [FILE] | mcp | --version" % os.path.basename(sys.argv[0])); sys.exit(0)
if args == ["--version"]:
    print(os.path.basename(sys.argv[0]) + " 0.20.0-mock"); sys.exit(0)
if args == ["mcp"]:
    for line in sys.stdin:
        try: req = json.loads(line)
        except Exception: continue
        print(json.dumps({{"jsonrpc": "2.0", "id": req.get("id"),
                           "result": {{"protocolVersion": "2024-11-05",
                                       "serverInfo": {{"name": os.path.basename(sys.argv[0])}}}}}}), flush=True)
    sys.exit(0)
beh = os.environ.get("MOCK_BEHAVIOR", "")
target = args[-1] if args else ""
if beh == "crash":
    sys.exit(3)
if beh == "edit-atomic" and target:
    time.sleep(0.2)
    tmp = target + ".tmp-save"
    with open(tmp, "w") as f: f.write("edited-by-app\\n")
    os.replace(tmp, target)
elif beh == "edit-inplace" and target:
    time.sleep(0.2)
    with open(target, "a") as f: f.write("edited-inplace\\n")
sys.exit(0)
'''

results = []
def check(name, ok, detail=""):
    results.append((name, bool(ok), str(detail)[:300]))
    print(("PASS " if ok else "FAIL ") + name + ("" if ok else f"  :: {detail}"))

class Env:
    """One isolated scenario: fake HOME, mock PATH dir, mock log."""
    def __init__(self, root, name):
        self.dir = root / name
        self.home = self.dir / "home"; self.localbin = self.home / ".local" / "bin"
        self.pathbin = self.dir / "pathbin"; self.files = self.dir / "files"
        for d in (self.localbin, self.pathbin, self.files): d.mkdir(parents=True)
        self.log = self.dir / "mock.log"
        self.extra = {}
    def mock(self, where, name, executable=True):
        p = where / name
        p.write_text(MOCK.format(py=sys.executable))
        p.chmod(0o755 if executable else 0o644)
        return p
    def file(self, name, content="data\n"):
        p = self.files / name; p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(content); return p
    def env(self):
        e = {"HOME": str(self.home), "PATH": str(self.pathbin),
             "TMPDIR": str(TMP), "MOCK_LOG": str(self.log),
             "ASAN_OPTIONS": "detect_leaks=0", "UBSAN_OPTIONS": "print_stacktrace=1",
             "QT_QPA_PLATFORM": "offscreen", "LANG": "C.UTF-8"}
        e.update(self.extra); return e
    def calls(self):
        if not self.log.exists(): return []
        return [json.loads(l) for l in self.log.read_text().splitlines() if l.strip()]

def run(binpath, env, args, cwd=None, timeout=20):
    r = subprocess.run([str(binpath)] + args, env=env.env(), cwd=cwd,
                       capture_output=True, text=True, timeout=timeout)
    return r.returncode, r.stdout, r.stderr

def open_wait(binpath, env, path, appid="-", wait_ms=1500, mutate=None, cwd=None):
    """Launch harness `open`, run mutate() after READY, collect output."""
    p = subprocess.Popen([str(binpath), "open", str(path), appid, str(wait_ms)],
                         env=env.env(), cwd=cwd, stdout=subprocess.PIPE,
                         stderr=subprocess.PIPE, text=True)
    lines = []
    deadline = time.time() + 15
    while time.time() < deadline:
        line = p.stdout.readline()
        if not line: break
        lines.append(line)
        if line.strip() == "READY": break
    if mutate: mutate()
    try:
        rest, err = p.communicate(timeout=20)
    except subprocess.TimeoutExpired:
        p.kill(); rest, err = p.communicate()
        lines.append("TIMEOUT-KILLED\n")
    return p.returncode, "".join(lines) + rest, err

def err_of(out):
    for l in out.splitlines():
        if l.startswith("OPEN_RESULT err=["): return l[len("OPEN_RESULT err=["):-1]
    return "<no OPEN_RESULT>"

def edits_of(out):
    for l in out.splitlines():
        if l.startswith("EDIT_COUNT "): return int(l.split()[1])
    return -1

def build(headers_dir, work):
    work.mkdir(parents=True, exist_ok=True)
    moc = shutil.which("moc") or "/usr/lib/qt6/libexec/moc"
    subprocess.run([moc, str(headers_dir / "artcraftlauncher.h"),
                    "-o", str(work / "moc_launcher.cpp")], check=True)
    cflags = subprocess.check_output(["pkg-config", "--cflags", "Qt6Core"], text=True).split()
    libs = subprocess.check_output(["pkg-config", "--libs", "Qt6Core"], text=True).split()
    binpath = work / "stability_a08"
    cmd = (["g++", "-std=c++17", "-fPIC", "-g", "-O1",
            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            "-I", str(headers_dir)] + cflags +
           [str(A08 / "tests/artcraft/stability_a08.cpp"),
            str(work / "moc_launcher.cpp"), "-o", str(binpath)] + libs)
    r = subprocess.run(cmd, capture_output=True, text=True, env={**os.environ, "TMPDIR": str(TMP)})
    if r.returncode != 0:
        print(r.stdout); print(r.stderr); raise SystemExit("BUILD FAILED")
    return binpath

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--headers", choices=["orig", "fixed"], default="fixed")
    a = ap.parse_args()
    headers = (A08 / "orig/src/artcraft") if a.headers == "orig" else (A08 / "src/artcraft")
    work = A08 / "work" / a.headers
    if work.exists(): shutil.rmtree(work)
    root = work / "scenarios"; root.mkdir(parents=True)
    binpath = build(headers, work)
    print(f"built against {headers} (ASan+UBSan), TMPDIR={TMP}")

    # ---------- catalog ----------
    e = Env(root, "catalog")
    rc, out, err = run(binpath, e, ["catalog"])
    check("catalog: rc0/no sanitizer", rc == 0 and "sanitizer" not in err.lower(), err[:200])
    check("catalog: 20 apps", "COUNT 20" in out, out.splitlines()[:1])
    check("catalog: unique ids/clis, cli=id-cli, formats clean, kinds present",
          "DUP 0 BADCLI 0 BADFMT 0 BADKIND 0" in out,
          [l for l in out.splitlines() if l.startswith("DUP")])
    for ext, want in [("png", "photocraft"), ("PNG", "photocraft"),
                      (".png", "photocraft"), (" png ", "photocraft"),
                      ("jpg", "photocraft"), ("svg", "vectorcraft"),
                      ("pdf", "vectorcraft"), ("mp4", "effectcraft"),
                      ("wav", "soundcraft"), ("zzz", "(null)"), ("", "(null)")]:
        check(f"catalog: ext [{ext}] -> {want}", f"EXT [{ext}] -> {want}" in out,
              [l for l in out.splitlines() if l.startswith(f"EXT [{ext}]")])
    check("catalog: searchdirs empty home has no /.local/bin",
          "SEARCHDIRS empty=[/usr/local/bin|/opt/homebrew/bin]" in out,
          [l for l in out.splitlines() if "SEARCHDIRS empty" in l])
    check("catalog: searchdirs trailing slash no //",
          "SEARCHDIRS slash=[/home/x/.local/bin|" in out,
          [l for l in out.splitlines() if "SEARCHDIRS slash" in l])

    # ---------- discovery: absent ----------
    e = Env(root, "absent")
    rc, out, err = run(binpath, e, ["discover"])
    inst = [l for l in out.splitlines() if l.startswith("INSTALL")]
    check("discover absent: 20 entries, none installed",
          len(inst) == 20 and all("installed=0" in l for l in inst), inst[:3])
    f = e.file("pic.png")
    rc, out, err = run(binpath, e, ["open", str(f), "-", "300"])
    check("launch absent app: honest not-installed error, no mock call",
          "not installed" in err_of(out) and not e.calls(), err_of(out))

    # ---------- discovery: local bin only ----------
    e = Env(root, "localonly")
    e.mock(e.localbin, "photocraft-cli")
    rc, out, err = run(binpath, e, ["discover"])
    check("discover local: photocraft cli found in ~/.local/bin",
          f"INSTALL photocraft cli=[{e.localbin}/photocraft-cli]" in out, out[:200])
    check("discover local: soundcraft still absent",
          "INSTALL soundcraft cli=[] gui=[] installed=0" in out)

    # PATH discovery + gui
    e = Env(root, "pathgui")
    e.mock(e.pathbin, "soundcraft-cli"); e.mock(e.pathbin, "photocraft")
    e.mock(e.localbin, "photocraft-cli")
    rc, out, err = run(binpath, e, ["discover"])
    check("discover PATH: soundcraft-cli found via PATH",
          f"INSTALL soundcraft cli=[{e.pathbin}/soundcraft-cli]" in out)
    check("discover PATH: photocraft gui found via PATH",
          f"gui=[{e.pathbin}/photocraft] installed=1" in out)
    f = e.file("pic.png")
    rc, out, err = run(binpath, e, ["open", str(f), "-", "400"])
    check("launch: gui preferred over cli", e.calls() and e.calls()[0]["argv0"] == "photocraft",
          e.calls())

    # precedence local > PATH
    e = Env(root, "precedence")
    e.mock(e.localbin, "photocraft-cli"); e.mock(e.pathbin, "photocraft-cli")
    rc, out, err = run(binpath, e, ["discover"])
    check("discover precedence: ~/.local/bin beats PATH",
          f"INSTALL photocraft cli=[{e.localbin}/photocraft-cli]" in out)

    # ART_CRAFT_CLI variants
    e = Env(root, "envmatch")
    envbin = e.dir / "envbin"; envbin.mkdir(); e.mock(envbin, "photocraft-cli")
    e.mock(e.localbin, "photocraft-cli")
    e.extra["ART_CRAFT_CLI"] = str(envbin / "photocraft-cli")
    rc, out, err = run(binpath, e, ["discover"])
    check("env: matching ART_CRAFT_CLI wins over local",
          f"INSTALL photocraft cli=[{envbin}/photocraft-cli]" in out)
    check("env: one app's cli is NOT claimed for all 20 apps",
          "INSTALL soundcraft cli=[] gui=[] installed=0" in out,
          [l for l in out.splitlines() if "soundcraft" in l])

    e = Env(root, "envdir")
    envbin = e.dir / "envbin"; envbin.mkdir(); e.mock(envbin, "photocraft-cli")
    e.extra["ART_CRAFT_CLI"] = str(envbin)
    rc, out, err = run(binpath, e, ["discover"])
    check("env: ART_CRAFT_CLI as directory -> <dir>/<app>-cli",
          f"INSTALL photocraft cli=[{envbin}/photocraft-cli]" in out,
          [l for l in out.splitlines() if "photocraft" in l])
    check("env: directory form does not claim other apps",
          "INSTALL soundcraft cli=[] gui=[] installed=0" in out)

    e = Env(root, "envbad")
    e.mock(e.localbin, "photocraft-cli")
    for label, val in [("nonexistent", str(e.dir / "nope-cli")),
                       ("empty-dir", str(e.files))]:
        e.extra["ART_CRAFT_CLI"] = val
        rc, out, err = run(binpath, e, ["discover"])
        check(f"env: ART_CRAFT_CLI {label} falls through to local",
              f"INSTALL photocraft cli=[{e.localbin}/photocraft-cli]" in out,
              [l for l in out.splitlines() if "photocraft" in l])
    bad = e.dir / "badbin"; bad.mkdir(); e.mock(bad, "photocraft-cli", executable=False)
    e.extra["ART_CRAFT_CLI"] = str(bad / "photocraft-cli")
    rc, out, err = run(binpath, e, ["discover"])
    check("env: non-executable ART_CRAFT_CLI falls through to local",
          f"INSTALL photocraft cli=[{e.localbin}/photocraft-cli]" in out,
          [l for l in out.splitlines() if "photocraft" in l])

    # shadowing by non-executable / directory / broken symlink in local bin
    for label, setup in [
        ("nonexec", lambda e: e.mock(e.localbin, "photocraft-cli", executable=False)),
        ("directory", lambda e: (e.localbin / "photocraft-cli").mkdir()),
        ("broken-symlink", lambda e: os.symlink(e.dir / "gone", e.localbin / "photocraft-cli")),
    ]:
        e = Env(root, f"shadow-{label}")
        setup(e); e.mock(e.pathbin, "photocraft-cli")
        rc, out, err = run(binpath, e, ["discover"])
        check(f"discover: local {label} does not shadow valid PATH cli",
              f"INSTALL photocraft cli=[{e.pathbin}/photocraft-cli]" in out,
              [l for l in out.splitlines() if "photocraft" in l])
        f = e.file("pic.png")
        rc, out, err = run(binpath, e, ["open", str(f), "-", "400"])
        check(f"launch: works despite local {label} shadow",
              err_of(out) == "" and len(e.calls()) == 1, err_of(out))

    # symlink to valid mock + HOME with spaces/unicode
    e = Env(root, "symlink-home")
    real = e.dir / "real bin ç"; real.mkdir(); e.mock(real, "photocraft-cli")
    os.symlink(real / "photocraft-cli", e.localbin / "photocraft-cli")
    rc, out, err = run(binpath, e, ["discover"])
    check("discover: symlinked cli accepted",
          f"INSTALL photocraft cli=[{e.localbin}/photocraft-cli]" in out)

    # ---------- launch: app selection ----------
    e = Env(root, "select")
    e.mock(e.localbin, "photocraft-cli"); e.mock(e.localbin, "vectorcraft-cli")
    f = e.file("pic.png")
    rc, out, err = run(binpath, e, ["open", str(f), "vectorcraft", "400"])
    check("launch explicit appId: vectorcraft-cli, no sanitizer (dangling-ptr probe)",
          rc == 0 and "sanitizer" not in err.lower() and e.calls()
          and e.calls()[0]["argv0"] == "vectorcraft-cli", f"rc={rc} err={err[:200]} calls={e.calls()}")
    e.log.unlink(missing_ok=True)
    rc, out, err = run(binpath, e, ["open", str(f), "nosuchcraft", "400"])
    check("launch unknown appId: error, does NOT fall back to extension app",
          err_of(out) != "" and not e.calls(), f"err={err_of(out)} calls={e.calls()}")
    e.log.unlink(missing_ok=True)
    rc, out, err = run(binpath, e, ["open", str(e.file("x.zzz")), "-", "300"])
    check("launch unknown extension: error, no call",
          "No ArtCraft app" in err_of(out) and not e.calls(), err_of(out))
    rc, out, err = run(binpath, e, ["open", str(e.file("UPPER.PNG")), "-", "400"])
    check("launch uppercase .PNG -> photocraft-cli",
          err_of(out) == "" and e.calls() and e.calls()[-1]["argv0"] == "photocraft-cli",
          err_of(out))
    rc, out, err = run(binpath, e, ["open", str(e.file("archive.tar.png")), "-", "400"])
    check("launch archive.tar.png -> photocraft-cli", err_of(out) == "", err_of(out))
    rc, out, err = run(binpath, e, ["open", str(e.file("trailing.png ")), "-", "400"])
    check("launch 'trailing.png ' (space in suffix) -> photocraft-cli",
          err_of(out) == "", err_of(out))
    rc, out, err = run(binpath, e, ["open", str(e.file("noext")), "-", "300"])
    check("launch no extension: error", err_of(out) != "", err_of(out))
    rc, out, err = run(binpath, e, ["open", str(e.file("dotend.")), "-", "300"])
    check("launch trailing dot: error", err_of(out) != "", err_of(out))

    # ---------- launch: bad targets ----------
    e = Env(root, "badtarget")
    e.mock(e.localbin, "photocraft-cli")
    (e.files / "dir.png").mkdir()
    os.symlink(e.files / "gone.png", e.files / "broken.png")
    os.mkfifo(e.files / "fifo.png")
    for label, target in [("empty path", ""), ("nonexistent", str(e.files / "gone.png")),
                          ("directory dir.png", str(e.files / "dir.png")),
                          ("broken symlink", str(e.files / "broken.png")),
                          ("fifo", str(e.files / "fifo.png"))]:
        e.log.unlink(missing_ok=True)
        rc, out, err = run(binpath, e, ["open", target, "-", "300"])
        check(f"launch bad target ({label}): error, no mock call",
              err_of(out) != "" and not e.calls(), f"err={err_of(out)} calls={e.calls()}")

    # symlink to real file launches with the symlink path
    e = Env(root, "linkfile")
    e.mock(e.localbin, "photocraft-cli")
    real = e.file("real.png"); link = e.files / "link.png"; os.symlink(real, link)
    rc, out, err = run(binpath, e, ["open", str(link), "-", "400"])
    check("launch symlinked file: argv is the symlink path",
          e.calls() and e.calls()[0]["args"] == [str(link)], e.calls())

    # ---------- launch: weird paths (argv integrity, no shell) ----------
    e = Env(root, "weird")
    e.mock(e.localbin, "photocraft-cli")
    names = ["with space.png", "quo'te\"d.png", "uniçode-🎨.png",
             "new\nline.png", "$(touch PWNED).png", "semi;touch PWNED2.png",
             "back`touch PWNED3`.png", "x" * 180 + ".png"]
    for n in names:
        f = e.file(n); e.log.unlink(missing_ok=True)
        rc, out, err = run(binpath, e, ["open", str(f), "-", "400"])
        ok = (err_of(out) == "" and len(e.calls()) == 1
              and e.calls()[0]["args"] == [str(f)])
        check(f"weird path argv intact: {n[:28]!r}", ok,
              f"err={err_of(out)} calls={e.calls()}")
    check("weird paths: no shell injection (no PWNED*)",
          not list(e.dir.rglob("PWNED*")), list(e.dir.rglob("PWNED*")))

    # relative + leading-dash + dotdot paths become absolute argv
    e = Env(root, "relative")
    e.mock(e.localbin, "photocraft-cli")
    e.file("rel.png"); e.file("-evil.png"); (e.files / "sub").mkdir()
    for label, rel, want in [("relative", "rel.png", str(e.files / "rel.png")),
                             ("leading-dash", "-evil.png", str(e.files / "-evil.png")),
                             ("dotdot", "sub/../rel.png", str(e.files / "rel.png"))]:
        e.log.unlink(missing_ok=True)
        rc, out, err = run(binpath, e, ["open", rel, "-", "400"], cwd=e.files)
        check(f"path {label}: argv is absolute cleaned path (no option injection)",
              e.calls() and e.calls()[0]["args"] == [want],
              f"calls={e.calls()} err={err_of(out)}")

    # ---------- watcher ----------
    def atomic(p, content):
        tmp = p.with_name(p.name + ".tmp-save")
        tmp.write_text(content); os.replace(tmp, p)

    e = Env(root, "watch-atomic-app")
    e.mock(e.localbin, "photocraft-cli"); e.extra["MOCK_BEHAVIOR"] = "edit-atomic"
    f = e.file("pic.png")
    rc, out, err = open_wait(binpath, e, f, wait_ms=1800)
    check("watcher: app atomic-save -> fileEdited, clean exit",
          rc == 0 and edits_of(out) >= 1 and "DONE" in out, out.replace("\n", " | "))

    e = Env(root, "watch-atomic-x5")
    e.mock(e.localbin, "photocraft-cli"); f = e.file("pic.png")
    def mut5():
        for i in range(5):
            time.sleep(0.18); atomic(f, f"v{i}\n")
        time.sleep(0.45)
        with open(f, "a") as fh: fh.write("append-after-atomics\n")
    rc, out, err = open_wait(binpath, e, f, wait_ms=3200, mutate=mut5)
    check("watcher: 5x atomic-save + append still armed (edits>=3)",
          rc == 0 and edits_of(out) >= 3, out.replace("\n", " | "))

    e = Env(root, "watch-inplace")
    e.mock(e.localbin, "photocraft-cli"); f = e.file("pic.png")
    def mut_inplace():
        for i in range(3):
            time.sleep(0.25)
            with open(f, "a") as fh: fh.write(f"line{i}\n")
    rc, out, err = open_wait(binpath, e, f, wait_ms=2200, mutate=mut_inplace)
    check("watcher: in-place appends -> edits>=2",
          rc == 0 and edits_of(out) >= 2, out.replace("\n", " | "))

    e = Env(root, "watch-delete-recreate")
    e.mock(e.localbin, "photocraft-cli"); f = e.file("pic.png")
    def mut_dr():
        time.sleep(0.3); f.unlink()
        time.sleep(0.45); f.write_text("recreated\n")
        time.sleep(0.45)
        with open(f, "a") as fh: fh.write("after-recreate\n")
    rc, out, err = open_wait(binpath, e, f, wait_ms=3000, mutate=mut_dr)
    check("watcher: delete+recreate recovers, later edit seen (edits>=2)",
          rc == 0 and edits_of(out) >= 2, out.replace("\n", " | "))

    e = Env(root, "watch-rename-away-back")
    e.mock(e.localbin, "photocraft-cli"); f = e.file("pic.png")
    def mut_rb():
        time.sleep(0.3); os.replace(f, e.files / "away.png")
        time.sleep(0.45); os.replace(e.files / "away.png", f)
        time.sleep(0.45)
        with open(f, "a") as fh: fh.write("after-return\n")
    rc, out, err = open_wait(binpath, e, f, wait_ms=3000, mutate=mut_rb)
    check("watcher: rename away+back recovers (edits>=2)",
          rc == 0 and edits_of(out) >= 2, out.replace("\n", " | "))

    e = Env(root, "watch-delete-forever")
    e.mock(e.localbin, "photocraft-cli"); f = e.file("pic.png")
    def mut_del():
        time.sleep(0.3); f.unlink()
    rc, out, err = open_wait(binpath, e, f, wait_ms=1800, mutate=mut_del)
    check("watcher: permanent delete -> clean exit, no hang/crash",
          rc == 0 and "DONE" in out, f"rc={rc} out={out!r} err={err[:150]}")

    e = Env(root, "watch-rapid")
    e.mock(e.localbin, "photocraft-cli"); f = e.file("pic.png")
    def mut_rapid():
        for i in range(20): atomic(f, f"rapid{i}\n")
        time.sleep(0.5)
        with open(f, "a") as fh: fh.write("final\n")
    rc, out, err = open_wait(binpath, e, f, wait_ms=2600, mutate=mut_rapid)
    check("watcher: 20 rapid atomic saves coalesce, still armed, final content kept",
          rc == 0 and edits_of(out) >= 1 and "final" in f.read_text(),
          out.replace("\n", " | "))

    e = Env(root, "watch-crash-app")
    e.mock(e.localbin, "photocraft-cli"); e.extra["MOCK_BEHAVIOR"] = "crash"
    f = e.file("pic.png")
    rc, out, err = open_wait(binpath, e, f, wait_ms=1000)
    check("launch: app crashing instantly does not crash/hang launcher (known: reported as success)",
          rc == 0 and "DONE" in out and err_of(out) == "", out.replace("\n", " | "))

    # ---------- mock fidelity: mcp / help / version ----------
    e = Env(root, "mockfidelity")
    cli = e.mock(e.localbin, "photocraft-cli")
    r = subprocess.run([str(cli), "mcp"], input='{"jsonrpc":"2.0","id":1,"method":"initialize"}\n',
                       capture_output=True, text=True, env=e.env(), timeout=10)
    ok = False
    try: ok = json.loads(r.stdout)["result"]["serverInfo"]["name"] == "photocraft-cli"
    except Exception: pass
    check("mock fidelity: `photocraft-cli mcp` answers initialize", ok, r.stdout[:150])
    r = subprocess.run([str(cli), "--help"], capture_output=True, text=True, env=e.env())
    check("mock fidelity: --help", "Usage:" in r.stdout, r.stdout[:100])
    r = subprocess.run([str(cli), "--version"], capture_output=True, text=True, env=e.env())
    check("mock fidelity: --version", "photocraft-cli" in r.stdout, r.stdout[:100])

    failed = [r for r in results if not r[1]]
    print(f"\n{len(results) - len(failed)}/{len(results)} PASS "
          f"(headers={a.headers})")
    for name, _, detail in failed:
        print(f"  FAIL {name} :: {detail}")
    return 1 if failed else 0

if __name__ == "__main__":
    sys.exit(main())
