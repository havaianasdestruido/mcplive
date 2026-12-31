"""Cross-app automation: one task, MCPLive + ArtCraft apps (Phase 32).

Workflow = ordered steps {server, tool, arguments}; ``${step.field}``
references pull values from earlier results, ``${var.name}`` from vars.
Dry-run validates and prints the plan without spawning any server, so
applets/agentic mode can show exactly what will happen first.

Validation is static and total: workflow shape, duplicate/unsafe step
ids, unknown servers, and every reference (missing, forward/self --
i.e. circular -- malformed, or a var cycle) are rejected before any
server is spawned, in dry-run and real runs alike. Only the *fields*
inside an earlier step's result can fail at runtime; that failure is
reported with the failed step id and the partial results, and no later
step runs.
"""
from __future__ import annotations
import copy, json, re
from .catalog import discover
from .mcp import McpClient, McpError

REF = re.compile(r"\$\{(step|var)\.([A-Za-z0-9_-]+(?:\.[A-Za-z0-9_-]+)*)\}")
STEP_ID = re.compile(r"[A-Za-z0-9_-]+\Z")

def _refs_in(value):
    """All references in a JSON-ish value, as (kind, dotted-path).

    Any ``${`` that is not a well-formed reference is an error, never a
    literal passed through to a tool.
    """
    if isinstance(value, str):
        found, pos = [], 0
        while True:
            i = value.find("${", pos)
            if i < 0: return found
            m = REF.match(value, i)
            if not m: raise McpError(f"malformed reference in {value!r}")
            found.append((m.group(1), m.group(2)))
            pos = m.end()
    if isinstance(value, dict):
        out = []
        for k, v in value.items(): out += _refs_in(k) + _refs_in(v)
        return out
    if isinstance(value, (list, tuple)):
        out = []
        for v in value: out += _refs_in(v)
        return out
    return []

def _lookup_path(cur, path, full):
    for part in path.split("."):
        if isinstance(cur, dict) and part in cur: cur = cur[part]
        elif isinstance(cur, list) and part.isdigit() and int(part) < len(cur):
            cur = cur[int(part)]
        else: raise McpError(f"unresolved reference {full}")
    return cur

def _lookup(kind, path, results, variables):
    return _lookup_path(results if kind == "step" else variables,
                        path, f"${{{kind}.{path}}}")

def _resolve(value, results, variables):
    if isinstance(value, str):
        whole = REF.fullmatch(value)
        if whole:  # keep native type for a lone reference
            return _lookup(whole.group(1), whole.group(2), results, variables)
        def sub(m):
            cur = _lookup(m.group(1), m.group(2), results, variables)
            return cur if isinstance(cur, str) else json.dumps(cur)
        return REF.sub(sub, value)
    if isinstance(value, dict):
        return {_resolve(k, results, variables): _resolve(v, results, variables)
                for k, v in value.items()}
    if isinstance(value, list): return [_resolve(v, results, variables) for v in value]
    return value

def _resolve_vars(variables):
    """Resolve var->var references; a cycle is an McpError, not a hang."""
    resolved, visiting = {}, []
    def resolve(name):
        if name in resolved: return resolved[name]
        if name in visiting:
            raise McpError("circular var reference: " + " -> ".join(visiting + [name]))
        visiting.append(name)
        raw = variables[name]
        whole = REF.fullmatch(raw) if isinstance(raw, str) else None
        if whole and whole.group(1) == "var":
            head, _, rest = whole.group(2).partition(".")
            value = resolve(head)  # whole-value ref keeps the native type
            if rest: value = _lookup_path(value, rest, f"${{var.{whole.group(2)}}}")
        else:
            for kind, path in _refs_in(raw):
                if kind == "var": resolve(path.split(".")[0])
            value = _resolve(raw, {}, resolved)
        visiting.pop()
        resolved[name] = value
        return value
    for name in variables: resolve(name)
    return resolved

class Orchestrator:
    def __init__(self, servers: dict[str, list[str] | str], *, timeout=60.0):
        self.servers, self.timeout = servers, timeout
    @classmethod
    def from_installs(cls, mcplive_command=("mcplive", "--mcp"), **kw):
        servers = {"mcplive": list(mcplive_command)}
        for app in discover():
            if app.available: servers[app.slug] = app.mcp_command()
        return cls(servers, **kw)
    def validate(self, workflow) -> list[dict]:
        if not isinstance(workflow, dict):
            raise McpError(f"workflow must be a JSON object, got {type(workflow).__name__}")
        variables = workflow.get("vars", {})
        if not isinstance(variables, dict) or not all(
                isinstance(k, str) and STEP_ID.match(k) for k in variables):
            raise McpError("workflow var names must match [A-Za-z0-9_-]+")
        steps = workflow.get("steps")
        if not isinstance(steps, list) or not steps:
            raise McpError("workflow has no steps")
        seen = set()
        for s in steps:
            if not isinstance(s, dict):
                raise McpError(f"step must be an object: {s!r}")
            for key in ("id", "server", "tool"):
                if not isinstance(s.get(key), str) or not s[key]:
                    raise McpError(f"step {key} must be a non-empty string: {s!r}")
            if not STEP_ID.match(s["id"]):
                raise McpError(f"step id {s['id']!r} must match [A-Za-z0-9_-]+ "
                               "(dots would make ${step.<id>.field} ambiguous)")
            if s["id"] in seen: raise McpError(f"duplicate step id {s['id']}")
            if s["server"] not in self.servers:
                raise McpError(f"server {s['server']!r} unavailable (not installed?); have {sorted(self.servers)}")
            if not isinstance(s.get("arguments", {}), dict):
                raise McpError(f"step {s['id']!r} arguments must be an object")
            for kind, path in _refs_in(s.get("arguments", {})):
                head = path.split(".")[0]
                if kind == "var" and head not in variables:
                    raise McpError(f"step {s['id']!r}: unresolved reference ${{var.{path}}}")
                if kind == "step" and head not in seen:
                    why = "itself" if head == s["id"] else "a later or unknown step"
                    raise McpError(f"step {s['id']!r}: reference ${{step.{path}}} "
                                   f"points at {why}")
            seen.add(s["id"])
        # Vars may reference other vars only; reject missing/step/circular.
        for name, raw in variables.items():
            for kind, path in _refs_in(raw):
                if kind == "step":
                    raise McpError(f"var {name!r} may not reference a step result")
                if path.split(".")[0] not in variables:
                    raise McpError(f"var {name!r}: unresolved reference ${{var.{path}}}")
        _resolve_vars(variables)  # raises on a cycle
        return steps
    def run(self, workflow, *, dry_run=False, on_step=None) -> dict:
        steps = self.validate(workflow)
        variables = _resolve_vars(dict(workflow.get("vars", {})))
        plan = [{"id": s["id"], "server": s["server"], "tool": s["tool"],
                 "arguments": copy.deepcopy(s.get("arguments", {}))} for s in steps]
        if dry_run: return {"dry_run": True, "plan": plan, "servers": sorted(self.servers)}
        results, clients = {}, {}
        try:
            for s in steps:
                try:
                    args = _resolve(s.get("arguments", {}), results, variables)
                    if on_step: on_step(s, args)
                    client = clients.get(s["server"])
                    if client is None:
                        client = clients[s["server"]] = McpClient(
                            self.servers[s["server"]], timeout=self.timeout)
                        client.start()
                    results[s["id"]] = client.call(s["tool"], args)
                except Exception as e:
                    err = McpError(f"step {s['id']!r} ({s['server']}/{s['tool']}) "
                                   f"failed: {e}")
                    err.failed_step = s["id"]
                    err.partial_results = dict(results)
                    err.completed = list(results)
                    raise err from e
        finally:
            for c in clients.values():
                try: c.close()
                except Exception: pass  # never mask the step failure
        return {"dry_run": False, "results": results}

# Built-in cross-app recipes. Argument names mirror MCPLive's real tool
# schemas (bin_import: paths + folder_id "folder:<id>"/"folder:root";
# effect_edit: action + clip_id/track_id + catalog_id + params, ids from
# timeline_get/effects_catalog; render: action + output_path). There is
# no "folder"/"effect"/"lut_path"/"output" argument -- those were silently
# ignored. Craft tool names are verified at runtime via tools/list;
# command_list/list_commands in Craft apps is the source of truth, so the
# LightCraft step only proves the server surface: the caller supplies
# var.paths (e.g. from `assets --manifest`), it is not read from LightCraft.
RECIPES = {
    "lightcraft-photos-to-bin": {
        "vars": {"folder_id": "folder:root"},
        "steps": [
            {"id": "photos", "server": "lightcraft", "tool": "command_list", "arguments": {}},
            {"id": "import", "server": "mcplive", "tool": "bin_import",
             "arguments": {"paths": "${var.paths}", "folder_id": "${var.folder_id}"}},
        ]},
    "lut-grade-export": {
        "vars": {},
        "steps": [
            {"id": "grade", "server": "mcplive", "tool": "effect_edit",
             "arguments": {"action": "add", "clip_id": "${var.clip_id}",
                           "catalog_id": "${var.catalog_id}",
                           "params": "${var.effect_params}"}},
            {"id": "render", "server": "mcplive", "tool": "render",
             "arguments": {"action": "start", "output_path": "${var.output}"}},
        ]},
}
