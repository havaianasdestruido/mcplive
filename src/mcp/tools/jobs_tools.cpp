/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "mcp/tools/jobs_tools.h"

#include "mcp/jobs.h"
#include "mcp/permissions.h"
#include "mcp/tools/toolregistry.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QString>
#include <QStringList>

namespace Mcp
{
namespace
{

ToolResult codedError(const QString &code, const QString &message)
{
    QJsonObject structured;
    structured.insert(QStringLiteral("code"), code);
    return ToolResult::error(message, structured);
}

QString requireJobId(const QJsonObject &args, const QString &action, ToolResult &error)
{
    const QString id = args.value(QStringLiteral("job_id")).toString().trimmed();
    if (id.isEmpty()) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("jobs action \"%1\" needs \"job_id\" (\"job:<uuid>\" from render start or jobs "
                                          "action \"list\"). Call jobs action \"list\" first to discover current ids.")
                               .arg(action));
    }
    return id;
}

bool parseJobState(const QString &name, JobState &state)
{
    if (name == QLatin1String("queued")) {
        state = JobState::Queued;
    } else if (name == QLatin1String("running")) {
        state = JobState::Running;
    } else if (name == QLatin1String("done")) {
        state = JobState::Done;
    } else if (name == QLatin1String("failed")) {
        state = JobState::Failed;
    } else if (name == QLatin1String("cancelled")) {
        state = JobState::Cancelled;
    } else {
        return false;
    }
    return true;
}

ToolResult jobsList(const QJsonObject &args)
{
    const QString kindFilter = args.value(QStringLiteral("kind")).toString().trimmed();
    // Cap the payload: retained terminal jobs carry result/detail
    // objects, and a long session would otherwise return all 200.
    int limit = args.value(QStringLiteral("limit")).toInt(50);
    limit = qBound(1, limit, 200);
    // Parse the state filter once instead of allocating jobStateName()
    // for every job on every poll. An unknown state name matches
    // nothing, as the old string comparison did.
    const QString stateName = args.value(QStringLiteral("state")).toString().trimmed();
    JobState stateFilter = JobState::Queued;
    const bool stateFilterValid = parseJobState(stateName, stateFilter);
    const bool hasStateFilter = !stateName.isEmpty();

    QJsonArray jobs;
    int active = 0;
    int matched = 0;
    for (const Job &job : JobRegistry::instance().list()) {
        if (!jobStateIsTerminal(job.state)) {
            ++active;
        }
        if (!kindFilter.isEmpty() && job.kind != kindFilter) {
            continue;
        }
        if (hasStateFilter && (!stateFilterValid || job.state != stateFilter)) {
            continue;
        }
        ++matched;
        if (int(jobs.size()) < limit) {
            jobs.append(job.toJson());
        }
    }

    QJsonObject out;
    out.insert(QStringLiteral("action"), QStringLiteral("list"));
    out.insert(QStringLiteral("jobs"), jobs);
    out.insert(QStringLiteral("count"), int(jobs.size()));
    out.insert(QStringLiteral("matched_count"), matched);
    out.insert(QStringLiteral("active_count"), active);
    if (matched > int(jobs.size())) {
        out.insert(QStringLiteral("truncated"), true);
        out.insert(QStringLiteral("hint"),
                   QStringLiteral("Only the newest %1 of %2 matching jobs are shown; raise \"limit\" (max 200) "
                                  "or filter by kind/state.")
                       .arg(int(jobs.size()))
                       .arg(matched));
    } else if (jobs.isEmpty()) {
        out.insert(QStringLiteral("hint"),
                   QStringLiteral("No jobs match. Jobs are created by long-running work (render start, proxy, "
                                  "transcription, model download, python-deps install); finished jobs stay "
                                  "listed until pruned."));
    }
    return ToolResult::ok(out);
}

ToolResult jobsStatus(const QJsonObject &args)
{
    ToolResult error;
    const QString id = requireJobId(args, QStringLiteral("status"), error);
    if (id.isEmpty()) {
        return error;
    }
    Job job;
    if (!JobRegistry::instance().get(id, job)) {
        return codedError(QStringLiteral("stale_id"),
                          QStringLiteral("No job with id '%1' exists (it may have been pruned after finishing). "
                                         "Call jobs action \"list\" to see current job ids.")
                              .arg(id));
    }
    QJsonObject out;
    out.insert(QStringLiteral("action"), QStringLiteral("status"));
    out.insert(QStringLiteral("job"), job.toJson());
    return ToolResult::ok(out);
}

ToolResult jobsCancel(const QJsonObject &args)
{
    ToolResult error;
    const QString id = requireJobId(args, QStringLiteral("cancel"), error);
    if (id.isEmpty()) {
        return error;
    }
    QString cancelError;
    if (!JobRegistry::instance().cancel(id, cancelError)) {
        return codedError(QStringLiteral("not_cancellable"), cancelError);
    }
    Job job;
    JobRegistry::instance().get(id, job);
    QJsonObject out;
    out.insert(QStringLiteral("action"), QStringLiteral("cancel"));
    out.insert(QStringLiteral("job"), job.toJson());
    out.insert(QStringLiteral("hint"),
               QStringLiteral("Cancellation requested; the worker stops as soon as it checks in. Poll jobs "
                              "action \"status\" to confirm the final state."));
    return ToolResult::ok(out);
}

ToolResult jobsHandler(const QJsonObject &args)
{
    const QString action = args.value(QStringLiteral("action")).toString();
    if (action == QLatin1String("list")) {
        return jobsList(args);
    }
    if (action == QLatin1String("status")) {
        return jobsStatus(args);
    }
    if (action == QLatin1String("cancel")) {
        return jobsCancel(args);
    }
    return codedError(QStringLiteral("invalid_argument"),
                      QStringLiteral("Unknown jobs action '%1'. Valid actions: \"list\" (all jobs, newest first), "
                                     "\"status\" {job_id}, \"cancel\" {job_id}.")
                          .arg(action));
}

QJsonObject stringProp(const QString &description)
{
    QJsonObject prop;
    prop.insert(QStringLiteral("type"), QStringLiteral("string"));
    prop.insert(QStringLiteral("description"), description);
    return prop;
}

QJsonObject enumProp(const QStringList &values, const QString &description)
{
    QJsonObject prop;
    prop.insert(QStringLiteral("type"), QStringLiteral("string"));
    QJsonArray enumValues;
    for (const QString &value : values) {
        enumValues.append(value);
    }
    prop.insert(QStringLiteral("enum"), enumValues);
    prop.insert(QStringLiteral("description"), description);
    return prop;
}

} // namespace

void registerJobsTools(ToolRegistry &registry)
{
    QJsonObject properties;
    properties.insert(QStringLiteral("action"),
                      enumProp({QStringLiteral("list"), QStringLiteral("status"), QStringLiteral("cancel")},
                               QStringLiteral("list: all jobs newest first (optional kind/state filters). "
                                              "status: one job by job_id. cancel: stop a queued/running job.")));
    properties.insert(QStringLiteral("job_id"),
                      stringProp(QStringLiteral("\"job:<uuid>\" from render start or jobs list; required for status/cancel.")));
    properties.insert(QStringLiteral("kind"),
                      stringProp(QStringLiteral("list filter: only jobs of this kind (render, proxy, transcode, analyze, transcription, "
                                                "model-download, python-deps, model-verify).")));
    QJsonObject limitProp;
    limitProp.insert(QStringLiteral("type"), QStringLiteral("integer"));
    limitProp.insert(QStringLiteral("minimum"), 1);
    limitProp.insert(QStringLiteral("maximum"), 200);
    limitProp.insert(QStringLiteral("description"),
                     QStringLiteral("list: max jobs returned, newest first (default 50). matched_count reports the full match count."));
    properties.insert(QStringLiteral("limit"), limitProp);
    properties.insert(QStringLiteral("state"),
                      enumProp({QStringLiteral("queued"), QStringLiteral("running"), QStringLiteral("done"),
                                QStringLiteral("failed"), QStringLiteral("cancelled")},
                               QStringLiteral("list filter: only jobs in this state.")));

    QJsonObject inputSchema;
    inputSchema.insert(QStringLiteral("type"), QStringLiteral("object"));
    inputSchema.insert(QStringLiteral("properties"), properties);
    inputSchema.insert(QStringLiteral("required"), QJsonArray{QStringLiteral("action")});
    inputSchema.insert(QStringLiteral("additionalProperties"), false);

    QJsonObject outputSchema;
    outputSchema.insert(QStringLiteral("type"), QStringLiteral("object"));
    outputSchema.insert(QStringLiteral("additionalProperties"), true);

    QJsonObject annotations;
    annotations.insert(QStringLiteral("readOnlyHint"), false); // cancel mutates job state
    annotations.insert(QStringLiteral("destructiveHint"), false);
    annotations.insert(QStringLiteral("idempotentHint"), false);
    annotations.insert(QStringLiteral("openWorldHint"), false);

    ToolDef def;
    def.name = QStringLiteral("jobs");
    def.title = QStringLiteral("Async jobs");
    def.description = QStringLiteral("Inspect and cancel asynchronous jobs (render, proxy, transcode, analysis, transcription, "
                                     "model downloads, python-deps installs) "
                                     "that run outside the editing thread. action \"list\" returns {jobs[{id, kind, state, "
                                     "progress 0..1, message, elapsed_ms, bytes_done?/bytes_total?/eta_seconds?, result?}], "
                                     "count, matched_count, active_count} newest first; \"status\" {job_id} "
                                     "returns one job including its result/error; \"cancel\" {job_id} stops queued/running work "
                                     "(not destructive: no project data is lost and the record stays queryable, but read-only "
                                     "permission mode refuses it). Poll status instead of blocking on long work.");
    def.inputSchema = inputSchema;
    def.outputSchema = outputSchema;
    def.annotations = annotations;
    def.handler = [](const QJsonObject &args) {
        ToolResult error;
        if (!checkPermission(QStringLiteral("jobs"), args, error)) { auditLog(QStringLiteral("jobs"), args, false); return error; }
        ToolResult result = jobsHandler(args);
        auditLog(QStringLiteral("jobs"), args, !result.isError);
        return result;
    };
    registry.addTool(def);
}

} // namespace Mcp
