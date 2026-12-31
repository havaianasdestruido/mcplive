#!/bin/sh
# Build+run the A13 proxy-pool regression test against this tree.
# Needs Qt6Core dev + a fake photocraft-cli (created here from the
# FAKE_SPAWN_LOG-counting server inline, no ArtCraft app required).
set -eu
cd "$(dirname "$0")/../.."
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP/home" "$TMP/bin"
cat > "$TMP/bin/photocraft-cli" <<'PY'
#!/usr/bin/env python3
import json, os, sys
with open(os.environ["FAKE_SPAWN_LOG"], "a") as f: f.write(str(os.getpid()) + "\n")
for line in sys.stdin:
    msg = json.loads(line)
    if "id" not in msg: continue
    m = msg.get("method")
    if m == "initialize": r = {"protocolVersion": "2025-06-18"}
    elif m == "tools/list": r = {"tools": [{"name": "adjust"}]}
    elif m == "tools/call": r = {"content": [{"type": "text", "text": "ok"}]}
    else:
        print(json.dumps({"jsonrpc": "2.0", "id": msg["id"],
              "error": {"code": -32601, "message": "unknown"}}), flush=True); continue
    print(json.dumps({"jsonrpc": "2.0", "id": msg["id"], "result": r}), flush=True)
PY
chmod +x "$TMP/bin/photocraft-cli"
g++ -std=c++17 -O2 -fPIC -Isrc $(pkg-config --cflags Qt6Core) \
    tests/artcraft/test_proxy_pool.cpp src/mcp/tools/artcraft_tools.cpp \
    src/mcp/tools/toolregistry.cpp -o "$TMP/test_proxy_pool" $(pkg-config --libs Qt6Core)
HOME="$TMP/home" PATH="$TMP/bin:/usr/bin:/bin" FAKE_SPAWN_LOG="$TMP/spawns.log" \
    "$TMP/test_proxy_pool"
