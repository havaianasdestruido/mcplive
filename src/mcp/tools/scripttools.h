/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include "mcp/tools/toolregistry.h"

#include <QJsonObject>
#include <QString>

#include <functional>
#include <optional>

namespace Mcp
{

class ToolRegistry;

/**
 * Editor Python scripts over MCP (Phase 18): the compound `scripts`
 * tool — the same script library the editor UI offers, callable by an
 * agent with the same parameters.
 *
 * Actions:
 * - "list": every discovered script {id, name, description, category,
 *   version, source, has_manifest, parameter_count}. Optional "query"
 *   (substring over id/name/description/category) and "category"
 *   filters. Read-only.
 * - "describe" {script_id}: full documentation for one script —
 *   description, a JSON-Schema object for its parameters
 *   (parameter_schema), the parameter list with defaults/required/
 *   ranges, examples when the manifest carries them, and whether it
 *   is destructive. Read-only. Call this before "run".
 * - "run" {script_id, params?, dry_run?, timeout_seconds?,
 *   confirm_token?}: validate params against the manifest (unknown
 *   parameters are rejected, defaults are applied), then execute.
 *   dry_run only validates and returns the effective parameters plus
 *   the execution plan; it never executes the script. A real run is
 *   asynchronous: it returns a "job:<uuid>" (kind "script") to poll
 *   with the jobs tool, exactly like render/transcribe. The job
 *   result carries {script_id, exit_code, output, stdout_tail,
 *   stderr_tail}; a script that prints a JSON object gets it parsed
 *   into "output", anything else is wrapped as {text: ...}. A
 *   manifest with "destructive": true needs the confirm_token flow.
 *   Read-only permission mode refuses "run" (dry_run included, like
 *   every other mutation).
 *
 * Discovery (first definition of an id wins, in this order):
 * 1. $MCPLIVE_SCRIPTS_DIRS (path-list separated; operator/dev/test
 *    override, source "env").
 * 2. AppDataLocation "scripts/user" (the user's own scripts,
 *    source "user").
 * 3. AppDataLocation "scripts/editor" (the installed library,
 *    source "library").
 * Each directory is scanned non-recursively for two layouts:
 *   flat:    <id>.py  with optional sibling manifest <id>.json
 *   folder:  <id>/manifest.json (or <id>/<id>.json) plus the entry
 *            file the manifest names ("entry"/"script"/"file",
 *            default "script.py", then "<id>.py", then "main.py").
 * A bare .py without a manifest is still listed (id/name from the
 * file name, no declared parameters: params pass through unchecked).
 * There is deliberately NO way to run an arbitrary path or inline
 * code through this tool: only discovered ids run, the entry must be
 * a .py file inside its script directory, and ids may not contain
 * path separators. That keeps "run" from becoming the execute_code
 * escape hatch PLAN.md rejected.
 *
 * Manifest (all fields optional except identity): {id, name/title,
 * description, version, category, entry, destructive,
 * timeout_seconds, examples: [...], parameters: [...] } where each
 * parameter is {name, type (string|number|integer|boolean|array|
 * object), description, default, required, minimum, maximum, enum,
 * items}. "parameters" may also be an object mapping name -> the
 * same fields; both shapes normalize to the schema "describe"
 * returns, so manifest authors (Phase 18 docs) and the GUI share one
 * contract with this tool.
 *
 * Execution contract (subprocess backend): python3 (override with
 * $MCPLIVE_SCRIPTS_PYTHON) runs the entry file with a JSON document
 * on stdin: {"script_id", "params" (effective, defaults applied),
 * "dry_run": false, "context": {"source": "mcp"}} and environment
 * MCPLIVE_SCRIPT_ID set. Timeout defaults to the manifest's
 * timeout_seconds, else 300s; the caller's timeout_seconds may only
 * shorten it (cap 3600s). Cancelling the job kills the process.
 * stdout/stderr tails are capped in the job result; a traceback on
 * stderr with a non-zero exit becomes the job error, so a broken
 * user script fails the job, never the editor.
 *
 * In-editor backend seam: the Phase 18 runner (scripts on the
 * timeline with undo) installs a hook via setScriptRunHook(); when
 * installed, "run" (after validation/confirmation) delegates to it
 * instead of spawning python3, and its ToolResult is returned
 * verbatim. The hook receives the effective parameters. Passing an
 * empty hook restores the subprocess backend. Must be called on the
 * GUI thread, like registration.
 */
struct ScriptRunRequest {
    QString scriptId;
    QJsonObject params; // effective parameters (defaults applied)
    int timeoutSeconds = 300;
};
using ScriptRunHook = std::function<std::optional<ToolResult>(const ScriptRunRequest &request)>;
void setScriptRunHook(ScriptRunHook hook);

void registerScriptTools(ToolRegistry &registry);

} // namespace Mcp
