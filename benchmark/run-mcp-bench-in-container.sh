#!/bin/bash
# Roda o bench DENTRO do container mcplive-arch-deps (workspace em /workspace).
# Uso (do host):
#   ~/workspace/mcplive-build/run.sh \
#     'bash /workspace/mcplive-phase21/int-mcp/benchmark/run-mcp-bench-in-container.sh before <rev>'
#   ... idem 'after <rev>' depois de rebuildar o prefix com os patches.
# Pré-requisito: binário já buildado em /workspace/mcplive-build/prefix
# (este script NÃO builda nem copia árvore nenhuma).
set -euo pipefail
LABEL="${1:?uso: run-in-container.sh <label> [rev] [scale]}"
REV="${2:-unknown}"
SCALE="${3:-large}"
export LD_LIBRARY_PATH="/workspace/mcplive-build/prefix/lib:${LD_LIBRARY_PATH:-}"
export XDG_DATA_DIRS="/workspace/mcplive-build/prefix/share:/usr/share"
export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/tmp}"
export QT_QPA_PLATFORM=offscreen
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
exec python3 "$HERE/bench_mcp.py" \
  --server-cmd "/workspace/mcplive-build/prefix/bin/kdenlive --mcp" \
  --label "$LABEL" --rev "$REV" --scale "$SCALE" --repeats 10 \
  --workdir "$HERE/work-$LABEL" \
  --out "$HERE/$LABEL.json"
