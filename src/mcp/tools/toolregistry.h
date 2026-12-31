/*
    SPDX-FileCopyrightText: 2026 The mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include <QJsonObject>
#include <QString>

#include <functional>
#include <optional>
#include <unordered_map>
#include <vector>

namespace Mcp
{

/**
 * Outcome of one tool call (or resource read).
 *
 * On success, @c structured becomes the MCP @c structuredContent and is
 * mirrored as a JSON text block. On failure, @c isError is true and
 * @c errorText carries an actionable message (what failed and how to fix
 * it); @c structured may still accompany it with machine-readable detail.
 * Tool-level failures are results with isError, not JSON-RPC errors.
 */
struct ToolResult {
    QJsonObject structured; // vira structuredContent + texto JSON
    bool isError = false;
    QString errorText; // se isError, mensagem acionável (structured pode acompanhar)
    static ToolResult ok(QJsonObject s);
    static ToolResult error(QString message, QJsonObject s = {});
};

/** One callable MCP tool: metadata for tools/list plus its handler. */
struct ToolDef {
    QString name;
    QString title;
    QString description;
    QJsonObject inputSchema; // JSON Schema object
    QJsonObject outputSchema; // pode ser vazio
    QJsonObject annotations; // readOnlyHint etc.
    std::function<ToolResult(const QJsonObject &args)> handler;
};

/** One templated MCP resource (Phase 7): uriTemplate with {vars},
 *  matches() decides if a concrete URI belongs to it, read(uri)
 *  returns structured content; a "blob" field is emitted as blob
 *  contents instead of text. */
struct ResourceTemplateDef {
    QString uriTemplate;
    QJsonObject definition; // resources/templates/list entry
    std::function<bool(const QString &uri)> matches;
    std::function<ToolResult(const QString &uri)> read;
};

/** One readable MCP resource (fixed URI). */
struct ResourceDef {
    QString uri; // ex.: mcplive://project/info
    QString name;
    QString title;
    QString description;
    QString mimeType; // application/json
    std::function<ToolResult()> read; // structured = conteúdo JSON
};

/**
 * Registry of tools and resources exposed by the MCP server.
 *
 * QtCore only, no editor dependency: handlers capture whatever host state
 * they need. Registration is expected once at startup on the main thread;
 * lookups and calls happen on that same thread, so no locking is done.
 *
 * Registering a tool (or resource) whose name (or URI) already exists
 * replaces the previous definition in place, keeping its position in the
 * list; this makes re-registration idempotent instead of duplicating
 * entries in tools/list.
 *
 * Pointers returned by findTool()/findResource() point into the internal
 * vectors and are invalidated by the next addTool()/addResource() call;
 * use them immediately, do not store them.
 */
class ToolRegistry
{
public:
    void addTool(ToolDef def);
    void addResource(ResourceDef def);
    void addResourceTemplate(ResourceTemplateDef def);
    const std::vector<ResourceTemplateDef> &resourceTemplates() const;
    const ResourceTemplateDef *findResourceTemplate(const QString &uri) const;
    const std::vector<ToolDef> &tools() const;
    const ToolDef *findTool(const QString &name) const;
    const std::vector<ResourceDef> &resources() const;
    const ResourceDef *findResource(const QString &uri) const;
    // Valida args contra inputSchema (required, tipos básicos, additionalProperties,
    // enum, minimum/maximum quando presentes) e chama o handler.
    // Retorna nullopt se a tool não existe; erro de validação vira ToolResult isError.
    std::optional<ToolResult> callTool(const QString &name, const QJsonObject &args) const;
    // Validation only (hostile-argument caps + inputSchema), no handler
    // call. Returns nullopt when the tool exists and args are valid, or
    // the isError ToolResult callTool would have returned. The MRTR
    // confirmation path uses this so consent is never requested for a
    // call that schema validation would reject anyway.
    std::optional<ToolResult> validateArguments(const QString &name, const QJsonObject &args) const;

private:
    std::vector<ToolDef> m_tools;
    std::unordered_map<QString, std::size_t> m_toolIndex; // name -> m_tools slot
    std::vector<ResourceDef> m_resources;
    std::vector<ResourceTemplateDef> m_resourceTemplates;
};

} // namespace Mcp
