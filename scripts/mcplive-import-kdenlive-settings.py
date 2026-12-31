#!/usr/bin/env python3
"""Copy (never move) Kdenlive config to MCPLive config, dry-run by default."""
import argparse,pathlib,shutil
ap=argparse.ArgumentParser(); ap.add_argument("--apply",action="store_true"); a=ap.parse_args()
src=pathlib.Path.home()/".config/kdenliverc"; dst=pathlib.Path.home()/".config/mcpliverc"
print(src,"->",dst,"apply" if a.apply else "dry-run")
if a.apply and src.exists() and not dst.exists(): shutil.copy2(src,dst)
