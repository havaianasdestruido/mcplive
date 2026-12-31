<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# User scripts (Phase 18) — discovery, manifest, permissions, security

Reference implementation: `data/scripts/userscripts/mcplive_userscripts.py`
(stdlib-only Python; the GUI runner and the MCP layer must implement the
same rules — when in doubt, this module's behavior wins). Tests:
`data/scripts/userscripts/test_mcplive_userscripts.py`
(`python3 -m unittest discover -s data/scripts/userscripts`).

## Layout and discovery

One directory per script, named after the script id, containing
`manifest.json` and the entry point it declares (default `main.py`).
The host calls `run(api, params)`; `api` exposes only what the declared
permissions allow, `params` merges UI/MCP values over manifest defaults.

Roots, in increasing priority, each tagged with an **origin**:

| Origin    | Where                                                        | Trust |
|-----------|--------------------------------------------------------------|-------|
| `bundled` | shipped with the editor (`.../scripts/userscripts/bundled`)  | trusted, reviewed with the release |
| `user`    | `$XDG_DATA_HOME/mcplive/scripts` (override: `MCPLIVE_USER_SCRIPTS_DIR`) | installed by the user on purpose |
| `project` | `<project>/.mcplive/scripts`                                 | **untrusted**: may come from someone else |

Discovery rules (`discover()`):

- A `user` script shadows a `bundled` script with the same id (that is
  how you override a built-in); the shadowed one is dropped with a warning.
- A `project` script **never shadows** a bundled/user script — it is
  reported invalid. Opening somebody else's project must not silently
  replace a script you already trust.
- Symlinked script directories are accepted only in the `user` root
  (linking your own checkout is a normal dev workflow); elsewhere a
  symlink could point anywhere on disk.
- Broken scripts are returned with their errors, never silently dropped
  and never crashing discovery, so the UI can show *why* a script is
  unavailable. Missing roots are diagnostics, not failures.
- Caps: manifest ≤ 64 KiB, ≤ 512 scripts per root, hidden directories skipped.

## Manifest (`manifest_version: 1`)

Required: `id` (lowercase slug, **must equal the directory name** — a
copied manifest cannot impersonate another script), `name`,
`description` (shown verbatim in the UI; say what it does), `version`
(semver-like). Optional: `author`, `license`, `homepage` (https only),
`entry` (relative `.py` path that must resolve inside the script
directory — `..`, absolute paths and symlink escapes are rejected),
`api_version` (host-supported set, currently `{1}`), `categories`,
`permissions`, `parameters`.

Validation is strict and **fails closed**: unknown keys, unknown
permissions, unknown parameter types and unsupported
`manifest_version`/`api_version` are hard errors. A typo like
`permisions` must not silently mean "no permissions declared", and a
future capability must not be silently ignored by an older host.
Forward compatibility goes through bumping `manifest_version`.
There are deliberately **no auto-run hooks** (`on_open`, `on_save`, …)
in v1: a script runs when the user (or an agent, via MCP) asks.

### Parameters

Each parameter: `name` (`[a-z][a-z0-9_]*`, unique), `type` (one of
`number`, `integer`, `boolean`, `string`, `enum`, `color`, `time`,
`file`), `label`, `description` (the UI shows it; missing descriptions
warn), `default` (type-checked, must respect `min`/`max`, enum defaults
must be in `choices`), `min`/`max`, `choices` (enum only), `required`.
The same declaration drives the editor UI and the MCP tool schema, so
human and agent get identical parameters (Phase 18 requirement).

## Permissions

Closed vocabulary; default is **none** (pure compute over `params`):

| Permission      | Grants                                              | Risk |
|-----------------|-----------------------------------------------------|------|
| `project.read`  | read project/timeline/clips                         | low  |
| `project.edit`  | edit via the script API, one undo step, rollback on error | medium |
| `bin.import`    | import media into the bin                           | medium |
| `ai.models`     | use locally installed AI models (Phase 15)          | medium |
| `render`        | start renders/exports                               | medium |
| `fs.read`       | read files inside the allowed roots (same roots concept as MCP, `src/mcp/permissions.h`) | high-ish |
| `fs.write`      | write files inside the allowed roots                | **high** |
| `network`       | network access                                      | **high** |
| `process.exec`  | run external programs                               | **high** |

High-risk permissions (`fs.write`, `network`, `process.exec`) are
flagged separately in any consent UI: granting them is granting the
machine, not just the timeline. `network` + `process.exec` together
deserve an extra warning (download-and-run).

### Grants and re-approval

Declared ≠ granted. The host stores grants **outside** the script
directory, keyed by `(id, manifest_fingerprint)` where the fingerprint
hashes id + entry + api_version + sorted permissions. If an update
changes the entry point or asks for more, the fingerprint changes and
the user is asked again (`requires_regrant()`, `permission_diff()`) —
a trusted script cannot silently escalate. Project-origin scripts
additionally need explicit per-project trust and are never auto-run.

## Security model — read this before trusting a script

**Permissions are not a sandbox.** Scripts run in-process as Python;
the permission set gates the mcplive API surface only. A script can
`import os` no matter what it declares. The controls in this module
aim at *informed consent*, not containment:

1. strict, fail-closed manifest validation (above);
2. origin/trust rules so hostile projects cannot shadow or auto-run;
3. fingerprint-bound grants so escalation re-prompts;
4. a static audit (`audit_source()`) that warns when the entry source
   plainly uses a capability it did not declare (`subprocess` without
   `process.exec`, `socket`/`urllib` without `network`, `eval`/`exec`,
   `open()` without `fs.*`, `ctypes` = treat as full machine access).
   Advisory only — it catches honest/careless scripts, not attackers.

Consequences: only install/run scripts you trust, exactly as with any
program. If Phase 20 adds a community marketplace, it needs signing +
review or an out-of-process sandbox before one-click install is honest;
declared permissions alone do not make untrusted code safe.

## CLI

```sh
python3 data/scripts/userscripts/mcplive_userscripts.py validate <script-dir> [--json]
python3 data/scripts/userscripts/mcplive_userscripts.py discover [--json] [root ...]
```

Exit code 0 = everything valid, 1 = something invalid, 2 = usage error.
`validate` also runs the static audit. A bundled example lives in
`data/scripts/userscripts/example/hello-mcplive/`.
