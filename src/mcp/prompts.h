/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QString>

#include <vector>

namespace Mcp
{

/**
 * MCP prompts (PLAN.md section 7): user-invoked workflow templates.
 *
 * QtCore only, no editor dependency: a prompt is static text that
 * encodes the safe editing workflow (inspect -> dry-run plan ->
 * confirm -> apply -> preview -> QC) against the real tool names.
 * Both protocol eras share this catalog; the server only adds the
 * modern cache fields around it.
 */
struct PromptArgument {
    QString name;
    QString description;
    bool required = false;
};

struct PromptDef {
    QString name;
    QString title;
    QString description;
    std::vector<PromptArgument> arguments;
};

/** The full prompt catalog, in prompts/list order. */
const std::vector<PromptDef> &allPrompts();

/** prompts/list entry for one prompt (name/title/description/arguments). */
QJsonObject promptDefinitionJson(const PromptDef &def);

/**
 * Builds the prompts/get result ({description, messages}) for @p name,
 * substituting @p arguments into the template. Unknown prompt or a
 * missing required argument returns false and fills @p error with an
 * actionable message (valid names / the missing argument).
 */
bool promptGetResult(const QString &name, const QJsonObject &arguments, QJsonObject &result, QString &error);

} // namespace Mcp
