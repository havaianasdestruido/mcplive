"""Applets CLI: shared library in the bin + cross-app tasks (31-32)."""
from __future__ import annotations
import argparse, json, re, sys
from pathlib import Path
from .assets import bin_manifest, index_assets, search, write_manifest
from .catalog import discover, shared_roots
from .mcp import McpClient, McpError
from .orchestrator import RECIPES, Orchestrator

def main(argv=None) -> int:
    p = argparse.ArgumentParser(prog="mcplive-artcraft",
        description="MCPLive x ArtCraft: shared assets in the bin, one-task cross-app automation")
    sub = p.add_subparsers(dest="cmd", required=True)
    sub.add_parser("apps", help="list Craft apps and whether their helper CLI was found")
    a = sub.add_parser("assets", help="index shared LightCraft/materials/fonts/LUTs")
    a.add_argument("--query", default=""); a.add_argument("--kind")
    a.add_argument("--manifest", help="write bin manifest JSON here")
    b = sub.add_parser("import-to-bin", help="import shared photos/videos into the MCPLive bin via MCP")
    b.add_argument("--mcplive-command", default="mcplive --mcp")
    b.add_argument("--query", default=""); b.add_argument("--dry-run", action="store_true")
    b.add_argument("--folder-id", default="folder:root",
                   help="bin folder_id from bin_list (folder:<id>); default bin root. "
                        "The manifest folder name is metadata, not a bin_import argument")
    r = sub.add_parser("run", help="run a cross-app workflow JSON (or built-in recipe name)")
    r.add_argument("workflow"); r.add_argument("--var", action="append", default=[],
                   help="name=value (JSON values accepted)")
    r.add_argument("--mcplive-command", default="mcplive --mcp")
    r.add_argument("--dry-run", action="store_true")
    args = p.parse_args(argv)
    try:
        if args.cmd == "apps":
            print(json.dumps([{"slug": x.slug, "name": x.name, "domain": x.domain,
                               "cli": x.cli} for x in discover()], indent=2))
        elif args.cmd == "assets":
            assets = search(index_assets(), args.query, args.kind)
            if args.manifest: write_manifest(assets, args.manifest)
            print(json.dumps([x.to_dict() for x in assets], indent=2))
        elif args.cmd == "import-to-bin":
            manifest = bin_manifest(search(index_assets(), args.query))
            paths = [i["path"] for i in manifest["items"]]
            plan = {"tool": "bin_import",
                    "arguments": {"paths": paths, "folder_id": args.folder_id},
                    "manifest_folder": manifest["folder"]}
            if args.dry_run or not paths:
                print(json.dumps({"dry_run": args.dry_run, "plan": plan,
                                  **({} if paths else {"skipped": "no assets"})},
                                 indent=2)); return 0
            with McpClient(args.mcplive_command) as c:
                print(json.dumps(c.call("bin_import", plan["arguments"]), indent=2, default=str))
        elif args.cmd == "run":
            wf = RECIPES.get(args.workflow) or json.loads(Path(args.workflow).read_text())
            if not isinstance(wf, dict):
                raise McpError("workflow must be a JSON object")
            wf = json.loads(json.dumps(wf)); wf.setdefault("vars", {})
            if not isinstance(wf["vars"], dict):
                raise McpError("workflow vars must be an object")
            for kv in args.var:
                k, sep, v = kv.partition("=")
                if not sep or not k:
                    raise McpError(f"--var expects name=value, got {kv!r}")
                try: wf["vars"][k] = json.loads(v)
                except json.JSONDecodeError: wf["vars"][k] = v
            orch = Orchestrator.from_installs(tuple(args.mcplive_command.split()))
            if args.dry_run:
                # Recipes may name apps not installed here; a dry-run plan
                # still validates shape/references without spawning them.
                # A real run must fail as "unavailable", never spawn a
                # guessed <server>-cli command.
                steps = wf.get("steps") if isinstance(wf.get("steps"), list) else []
                for s in steps:
                    # slug-like names may plan in dry-run; path-like names never
                    if isinstance(s, dict) and isinstance(s.get("server"), str) and re.fullmatch(r"[a-z0-9][a-z0-9-]*", s["server"]):
                        orch.servers.setdefault(s["server"], [f"{s['server']}-cli", "mcp"])
                    # unknown server: never invented (a11), orchestrator errors
            print(json.dumps(orch.run(wf, dry_run=args.dry_run), indent=2, default=str))
    except (McpError, OSError, ValueError) as e:
        print(json.dumps({"error": str(e)}), file=sys.stderr); return 3
    return 0

if __name__ == "__main__":
    raise SystemExit(main())
