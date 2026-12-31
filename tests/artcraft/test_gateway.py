#!/usr/bin/env python3
"""Gateway `craft-ai-mcp --stdio` tests (A22): argv, discovery, missing
error, proxy via gateway vs direct.

Fakes are executable and strict about argv (gateway: exactly ["--stdio"],
direct app CLI: exactly ["mcp"]) and log every spawn, so each case proves
which process ran or that none did. Oracle: the launcher's own contract
(gateway shipped beside the launcher / $ARTCRAFT_LAUNCHER_GATEWAY_PATH,
registered as `craft-ai-mcp --stdio`) plus the proxy's documented shape.
Run: python3 tests/artcraft/test_gateway.py
"""
import json, os, pathlib, subprocess, sys, tempfile

ROOT = pathlib.Path(__file__).parents[2]
FAKE = ROOT / "tests/artcraft/fake_gateway_mcp.py"
GW_ENV = "ARTCRAFT_LAUNCHER_GATEWAY_PATH"


def build(tmp):
    exe = pathlib.Path(tmp) / "gateway-harness"
    flags = subprocess.check_output(
        ["pkg-config", "--cflags", "--libs", "Qt6Core"], text=True).split()
    subprocess.check_call(
        ["g++", "-std=c++17", "-fPIC", "-O1", "-Wall", "-Wextra",
         "-I", str(ROOT / "src"), "-I", str(ROOT / "src/mcp/tools"),
         str(ROOT / "tests/artcraft/gateway_harness.cpp"),
         str(ROOT / "src/mcp/tools/artcraft_tools.cpp"),
         str(ROOT / "src/mcp/tools/toolregistry.cpp"),
         *flags, "-o", str(exe)])
    return exe


def make_fake(path, kind, log):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(
        f"#!/bin/sh\nFAKE_KIND={kind} FAKE_LOG={log} "
        f"exec {sys.executable} {FAKE} \"$@\"\n")
    path.chmod(0o755)
    return path


class Case:
    def __init__(self, tmp, exe):
        self.tmp = pathlib.Path(tmp)
        self.exe = exe
        self.home = self.tmp / "home"
        self.home.mkdir(exist_ok=True)
        self.empty_bin = self.tmp / "empty-bin"
        self.empty_bin.mkdir(exist_ok=True)
        self.gw_log = self.tmp / "gateway.log"
        self.direct_log = self.tmp / "direct.log"
        # Hermetic base: no gateway/app discoverable unless a case adds one.
        # (Search dirs /usr/local/bin etc. are assumed clean of craft fakes.)
        self.env = {k: v for k, v in os.environ.items()
                    if k not in (GW_ENV, "ART_CRAFT_CLI")}
        self.env.update(HOME=str(self.home), PATH=str(self.empty_bin))

    def gateway_fake(self, where="env"):
        if where == "env":
            p = make_fake(self.tmp / "gw" / "craft-ai-mcp", "gateway", self.gw_log)
            self.env[GW_ENV] = str(p)
        elif where == "home":
            make_fake(self.home / ".local/bin/craft-ai-mcp", "gateway", self.gw_log)
        elif where == "path":
            make_fake(self.empty_bin / "craft-ai-mcp", "gateway", self.gw_log)
        return self

    def direct_fake(self):
        p = make_fake(self.tmp / "direct" / "photocraft-cli", "direct",
                      self.direct_log)
        self.env["ART_CRAFT_CLI"] = str(p)
        return self

    def run(self, *args):
        p = subprocess.run([str(self.exe), *args], env=self.env,
                           capture_output=True, text=True, timeout=20)
        assert p.returncode == 0, f"harness rc={p.returncode} {p.stderr[:300]}"
        return json.loads(p.stdout.splitlines()[-1])

    def proxy(self, args):
        return self.run("proxy", json.dumps(args))

    def spawns(self, log):
        if not log.exists():
            return []
        return [json.loads(l) for l in log.read_text().splitlines()
                if json.loads(l)["event"] == "spawn"]


def call_text(r):
    return "".join(c.get("text", "")
                   for c in r["result"].get("content", []))


CHECKS = []


def check(name):
    def deco(fn):
        CHECKS.append((name, fn))
        return fn
    return deco


@check("gateway argv is exactly --stdio; list+call work (env path)")
def _(c):
    c.gateway_fake()
    r = c.run("gateway-client")
    assert r["available"] and r["listOk"] and r["callOk"], r
    assert r["tools"] == ["photocraft.adjust", "soundcraft.normalize"], r
    assert r["callText"] == "gateway:photocraft.adjust", r
    spawns = c.spawns(c.gw_log)
    assert spawns and all(s["argv"] == ["--stdio"] for s in spawns), spawns


@check("gateway absent: unavailable, actionable error, fast, no spawn")
def _(c):
    r = c.run("gateway-client")
    assert not r["available"], r
    assert not r["listOk"] and "gateway" in r["listError"].lower(), r
    assert "not installed" in r["listError"], r
    assert r["elapsedMs"] < 3000, r
    assert not c.gw_log.exists()


@check("env set to nonexistent path: fail-closed, no PATH fallback spawn")
def _(c):
    c.gateway_fake("path")  # a working gateway IS on PATH...
    c.env[GW_ENV] = str(c.tmp / "does-not-exist")  # ...but env names another
    r = c.run("gateway-client")
    assert not r["available"] and not r["listOk"], r
    assert not c.spawns(c.gw_log), "silently fell back to a different binary"


@check("env set to non-executable file: unavailable, no spawn attempt loop")
def _(c):
    p = c.tmp / "craft-ai-mcp"
    p.write_text("not a program")
    p.chmod(0o644)
    c.env[GW_ENV] = str(p)
    r = c.run("gateway-client")
    assert not r["available"] and "not installed" in r["listError"], r


@check("env set to a directory: unavailable")
def _(c):
    c.env[GW_ENV] = str(c.tmp)
    r = c.run("gateway-client")
    assert not r["available"] and not r["listOk"], r


@check("gateway discovered in ~/.local/bin (not on PATH)")
def _(c):
    c.gateway_fake("home")
    r = c.run("gateway-client")
    assert r["available"] and r["callOk"], r
    assert c.spawns(c.gw_log)[0]["argv"] == ["--stdio"]


@check("gateway discovered on PATH")
def _(c):
    c.gateway_fake("path")
    r = c.run("gateway-client")
    assert r["available"] and r["callOk"], r


@check("wrong-argv gateway (exits 2): death reported with code+stderr")
def _(c):
    p = make_fake(c.tmp / "gw" / "craft-ai-mcp", "direct", c.gw_log)
    c.env[GW_ENV] = str(p)  # expects ["mcp"], will get ["--stdio"]
    r = c.run("gateway-client")
    assert not r["listOk"], r
    assert "exited (code 2)" in r["listError"], r
    assert "unknown option" in r["listError"], r


@check("action=apps reports gateway installed/path/argv; absent too")
def _(c):
    r = c.proxy({"action": "apps"})
    gw = r["result"].get("gateway") or {}
    assert r["ok"] and gw.get("installed") is False, r
    c.gateway_fake()
    r = c.proxy({"action": "apps"})
    gw = r["result"].get("gateway") or {}
    assert gw.get("installed") is True and gw.get("argv") == ["--stdio"], r
    assert gw.get("path", "").endswith("craft-ai-mcp"), r
    assert not c.spawns(c.gw_log), "apps must not spawn the gateway"


@check("proxy auto prefers direct when both installed")
def _(c):
    c.gateway_fake().direct_fake()
    r = c.proxy({"action": "call", "app": "photocraft", "tool": "adjust"})
    assert r["ok"] and call_text(r) == "direct:adjust", r
    assert not c.spawns(c.gw_log), "gateway spawned despite direct present"
    argv = c.spawns(c.direct_log)[0]["argv"]; assert argv[0] == "mcp" and (len(argv) == 1 or argv[1] == "--automation-read-root"), argv  # A17 roots


@check("proxy auto falls back to gateway when app CLI absent")
def _(c):
    c.gateway_fake()
    r = c.proxy({"action": "call", "app": "photocraft",
                 "tool": "photocraft.adjust"})
    assert r["ok"] and call_text(r) == "gateway:photocraft.adjust", r
    assert c.spawns(c.gw_log)[0]["argv"] == ["--stdio"]


@check("via=gateway explicit even though direct installed")
def _(c):
    c.gateway_fake().direct_fake()
    r = c.proxy({"action": "call", "app": "photocraft",
                 "tool": "photocraft.adjust", "via": "gateway"})
    assert r["ok"] and call_text(r) == "gateway:photocraft.adjust", r
    assert not c.spawns(c.direct_log)


@check("via=direct, CLI absent, gateway present: error, no gateway spawn")
def _(c):
    c.gateway_fake()
    r = c.proxy({"action": "call", "app": "photocraft", "tool": "adjust",
                 "via": "direct"})
    assert not r["ok"] and "not installed" in r["error"], r
    assert "gateway" in r["error"].lower(), r  # hint at the other route
    assert not c.spawns(c.gw_log), "explicit direct silently used gateway"


@check("via=gateway, gateway absent, direct present: error, no fallback")
def _(c):
    c.direct_fake()
    r = c.proxy({"action": "call", "app": "photocraft", "tool": "adjust",
                 "via": "gateway"})
    assert not r["ok"] and "gateway" in r["error"].lower(), r
    assert "not installed" in r["error"], r
    assert not c.spawns(c.direct_log), "explicit gateway silently used direct"


@check("via invalid value: error, nothing spawned")
def _(c):
    c.gateway_fake().direct_fake()
    r = c.proxy({"action": "call", "app": "photocraft", "tool": "adjust",
                 "via": "carrier-pigeon"})
    assert not r["ok"], r
    assert not c.spawns(c.gw_log) and not c.spawns(c.direct_log)


@check("tools via=gateway: gateway names, proxyName, via disclosed")
def _(c):
    c.gateway_fake().direct_fake()
    r = c.proxy({"action": "tools", "app": "photocraft", "via": "gateway"})
    assert r["ok"] and r["result"].get("via") == "gateway", r
    tools = r["result"]["tools"]
    assert [t["name"] for t in tools] == \
        ["photocraft.adjust", "soundcraft.normalize"], tools
    assert tools[0]["proxyName"] == "artcraft.gateway.photocraft.adjust", tools


@check("tools auto/direct: via=direct disclosed, app proxyName kept")
def _(c):
    c.direct_fake()
    r = c.proxy({"action": "tools", "app": "photocraft"})
    assert r["ok"] and r["result"].get("via") == "direct", r
    assert r["result"]["tools"][0]["proxyName"] == \
        "artcraft.photocraft.adjust", r


@check("neither installed: error names app and gateway routes")
def _(c):
    r = c.proxy({"action": "call", "app": "photocraft", "tool": "adjust"})
    assert not r["ok"] and "PhotoCraft" in r["error"], r
    assert "gateway" in r["error"].lower(), r
    assert "not installed" in r["error"], r


@check("action=apps with via: rejected, not silently ignored")
def _(c):
    r = c.proxy({"action": "apps", "via": "gateway"})
    assert not r["ok"], r


def main():
    failures = 0
    with tempfile.TemporaryDirectory() as tmp:
        exe = build(tmp)
        for i, (name, fn) in enumerate(CHECKS):
            case_dir = pathlib.Path(tmp) / f"case{i}"
            case_dir.mkdir()
            try:
                fn(Case(case_dir, exe))
                print(f"PASS  {name}")
            except Exception as e:  # noqa: BLE001 - report and continue
                failures += 1
                print(f"FAIL  {name} — {str(e)[:300]}")
    print(f"\n{len(CHECKS) - failures}/{len(CHECKS)} gateway cases passed")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
