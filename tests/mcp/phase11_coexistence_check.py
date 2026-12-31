#!/usr/bin/env python3
"""Check MCPLive/Kdenlive coexistence artifacts in an install prefix."""
import pathlib,sys
prefix=pathlib.Path(sys.argv[1] if len(sys.argv)>1 else ".")
checks={
 "mcplive binary": list(prefix.rglob("mcplive*")),
 "desktop id": list(prefix.rglob("ultimate.quack.mcplive.desktop")),
 "mcplive icon": list(prefix.rglob("*mcplive*.png"))+list(prefix.rglob("*mcplive*.svg")),
}
for k,v in checks.items(): print(k, "OK" if v else "MISSING", v[:3])
sys.exit(0 if all(checks.values()) else 1)
