/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/
#pragma once

namespace Mcp
{

class ToolRegistry;

/** Register the `models` tool (Fase 14): AI model + Python dependency
 *  state/download over the async JobRegistry, headless-safe (no modal
 *  dialogs). Actions: list {feature?}, status {model_id|job_id},
 *  download {model_id, include_deps?} -> {job_id} (resumable .part +
 *  Range, SHA-256 verified when the catalog knows the hash, atomic
 *  rename; idempotent), install_deps {feature} -> {job_id} (venv +
 *  pip as job stages, failure fails the job), cancel {job_id},
 *  remove {model_id} (destructive, confirm_token flow), verify
 *  {model_id} -> {job_id} (hash in a worker, never blocks the GUI),
 *  cache {} (read-only disk report: folders/free/installed/partial/
 *  quarantine bytes) and cache {cleanup, older_than_days?, dry_run?}
 *  (destructive: frees stale .part/.bad-* only, never installed
 *  models or the shared HF cache).
 *  list/status/verify are read actions; download/install_deps/cancel
 *  need Edit+; remove needs confirmation. Model ids are catalog keys
 *  (whisper:<name>, seamless:seamless-m4t-v2-large, sam2:<file>,
 *  vosk:<installed-name>), never URLs or paths. */
void registerModelsTools(ToolRegistry &registry);

} // namespace Mcp
