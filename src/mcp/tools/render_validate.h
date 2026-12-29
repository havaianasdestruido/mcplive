/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/
#pragma once

#include <QMap>
#include <QString>
#include <QStringList>

namespace Mcp {

class ToolRegistry;

/** Hardening for render preset parameters (PLAN.md section 8: a preset
 *  is untrusted input). Rejects anything that can redirect output or
 *  escape the render sandbox: output-target keys (target/output/file/
 *  url/...), consumer/service override keys, absolute paths, home or
 *  parent traversal, URL schemes, and shell metacharacters in values.
 *  On failure returns false and @p error teaches exactly which key to
 *  remove. Reusable by the render tool before starting any job. */
bool validatePresetParams(const QMap<QString, QString> &params, QString &error);

/** Same check for the "key=value key=value" preset string form. */
bool validatePresetParams(const QString &params, QString &error);

/** Keys validatePresetParams refuses outright (for docs/tests). */
QStringList forbiddenPresetKeys();

/** Register Phase 6 read tools: render_validate (ffprobe post-render
 *  verification) and render_presets (list/get the real Kdenlive/MLT
 *  preset catalog with sanitized params). Read-only; paths respect
 *  allowed roots for reading. GUI thread. */
void registerRenderValidateTools(ToolRegistry &registry);

} // namespace Mcp
