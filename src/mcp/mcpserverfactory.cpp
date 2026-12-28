/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "mcp/mcpserverfactory.h"

#include "core.h"
#include "doc/kdenlivedoc.h"
#include "mcp/ids.h"
#include "mcp/mcpserver.h"
#include "mcp/tools/readtools_media.h"
#include "mcp/tools/readtools_project.h"
#include "mcp/tools/readtools_timeline.h"
#include "mcp/tools/toolregistry.h"
#include "mcp/tools/writetools_bin.h"
#include "mcp/tools/writetools_clips.h"
#include "mcp/tools/writetools_project.h"
#include "mcp/tools/writetools_tracks.h"

#include <config-kdenlive.h>

#include <QJsonObject>

namespace Mcp {

std::unique_ptr<Server> makeMcpServer(const QString &mode, std::function<int()> clientCount)
{
    auto server = std::make_unique<Server>();
    server->setAppStatusProvider([mode, clientCount]() {
        QJsonObject status;
        status.insert(QStringLiteral("version"), QStringLiteral(KDENLIVE_VERSION));
        status.insert(QStringLiteral("mode"), mode);
        status.insert(QStringLiteral("clients"), clientCount ? clientCount() : 1);
        status.insert(QStringLiteral("revision"), static_cast<qint64>(currentRevision()));
        KdenliveDoc *doc = pCore ? pCore->currentDoc() : nullptr;
        status.insert(QStringLiteral("projectOpen"), doc != nullptr);
        status.insert(QStringLiteral("projectPath"), doc ? doc->url().toLocalFile() : QString());
        return status;
    });
    registerProjectReadTools(server->registry());
    registerTimelineReadTools(server->registry());
    registerMediaReadTools(server->registry());
    // Write tools after read tools: they supersede project/sequences/
    // history definitions with read+write supersets.
    registerProjectWriteTools(server->registry());
    registerBinWriteTools(server->registry());
    registerTrackWriteTools(server->registry());
    registerClipWriteTools(server->registry());
    return server;
}

} // namespace Mcp
