/*
    SPDX-FileCopyrightText: 2011 Jean-Baptiste Mardelle <jb@kdenlive.org>

SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "transcodetask.h"
#include "bin/bin.h"
#include "bin/projectclip.h"
#include "bin/projectfolder.h"
#include "bin/projectitemmodel.h"
#include "core.h"
#include "doc/kdenlivedoc.h"
#include "kdenlivesettings.h"
#include "mainwindow.h"

#include <QProcess>
#include <QTemporaryFile>
#include <QThread>

#include <KLocalizedString>

TranscodeTask::TranscodeTask(const ObjectId &owner, const QString &suffix, const QString &preParams, const QString &params, TranscodeSeek::TranscodeInfo info,
                             int in, int out, bool replaceProducer, QObject *object, bool checkProfile)
    : AbstractTask(owner, AbstractTask::TRANSCODEJOB, object)
    , m_jobDuration(0)
    , m_isFfmpegJob(true)
    , m_suffix(suffix)
    , m_transcodeParams(params)
    , m_transcodePreParams(preParams)
    , m_replaceProducer(replaceProducer)
    , m_inPoint(in)
    , m_outPoint(out)
    , m_checkProfile(checkProfile)
    , m_transcodeInfo(info)
{
    m_description = i18n("Transcoding");
}

void TranscodeTask::start(const ObjectId &owner, const QString &suffix, const QString &preParams, const QString &params, TranscodeSeek::TranscodeInfo info,
                          int in, int out, bool replaceProducer, QObject *object, bool force, bool checkProfile)
{
    // See if there is already a task for this MLT service and resource.
    if (pCore->taskManager.hasPendingJob(owner, AbstractTask::TRANSCODEJOB)) {
        // return;
    }
    TranscodeTask *task = new TranscodeTask(owner, suffix, preParams, params, info, in, out, replaceProducer, object, checkProfile);
    if (task) {
        // Otherwise, start a new audio levels generation thread.
        task->m_isForce = force;
        pCore->taskManager.startTask(owner.itemId, task);
    }
}

void TranscodeTask::run()
{
    AbstractTaskDone whenFinished(m_owner.itemId, this);
    if (m_isCanceled || pCore->taskManager.isBlocked()) {
        return;
    }
    QMutexLocker lock(&m_runMutex);
    m_progress = 0;
    m_running = true;
    auto binClip = pCore->projectItemModel()->getClipByBinID(QString::number(m_owner.itemId));
    QTemporaryFile src;
    if (m_transcodeInfo.type == ClipType::Text || m_transcodeInfo.type == ClipType::Timeline) {
        src.setFileTemplate(QDir::temp().absoluteFilePath(QStringLiteral("XXXXXX.mlt")));
        if (src.open()) {
            m_transcodeInfo.url = src.fileName();
            QDomDocument doc;
            binClip->getProducerXML(doc, false, true);
            QTextStream out(&src);
            out << doc.toString();
            src.close();
        }
    }
    if (m_transcodeInfo.url.isEmpty()) {
        qDebug() << "::: URL TO TRANSCODE IS EMPTY...";
        return;
    }

    QString transcoderExt = m_transcodeParams.section(QLatin1String("%1"), 1).section(QLatin1Char(' '), 0, 0);
    if (transcoderExt.isEmpty()) {
        qDebug() << "// INVALID TRANSCODING PROFILE";
        m_progress = 100;
        return;
    }
    QFileInfo finfo(m_transcodeInfo.url);
    QString fileName;
    QDir dir;
    if (m_transcodeInfo.type == ClipType::Text) {
        fileName = binClip->name();
        dir = QDir(pCore->currentDoc()->url().isValid() ? pCore->currentDoc()->url().adjusted(QUrl::RemoveFilename).toLocalFile()
                                                        : KdenliveSettings::defaultprojectfolder());
    } else {
        fileName = finfo.completeBaseName();
        dir = finfo.absoluteDir();
    }
    int fileCount = 1;
    QString num = QString::number(fileCount).rightJustified(4, '0', false);
    QString path;
    if (m_suffix.isEmpty()) {
        path = fileName + num + transcoderExt;
    } else {
        path = fileName + m_suffix + transcoderExt;
        fileCount = 0;
    }
    while (dir.exists(path)) {
        ++fileCount;
        num = QString::number(fileCount).rightJustified(4, '0', false);
        path = fileName + num + m_suffix + transcoderExt;
    }
    QString destUrl = dir.absoluteFilePath(path.section(QLatin1Char('.'), 0, -2));

    bool result;
    if (m_transcodeInfo.type == ClipType::Playlist || m_transcodeInfo.type == ClipType::SlideShow || m_transcodeInfo.type == ClipType::Text ||
        m_transcodeInfo.type == ClipType::Timeline) {
        // change FFmpeg params to MLT format
        m_isFfmpegJob = false;
        // insert transcoded filename
        m_transcodeParams.replace(QStringLiteral("%1"), QStringLiteral("-consumer %1"));
        // Convert param style
        QStringList params = m_transcodeParams.split(QLatin1Char('-'), Qt::SkipEmptyParts);
        QStringList mltParameters;
        for (const QString &s : std::as_const(params)) {
            QString t = s.simplified();
            if (t.count(QLatin1Char(' ')) == 0) {
                t.append(QLatin1String("=1"));
            } else {
                if (t.contains(QLatin1String("%1"))) {
                    // file name
                    mltParameters.prepend(t.section(QLatin1Char(' '), 1).replace(QLatin1String("%1"), QStringLiteral("avformat:%1").arg(destUrl)));
                    mltParameters.prepend(QStringLiteral("-consumer"));
                    continue;
                }
                if (t.startsWith(QLatin1String("aspect "))) {
                    // Fix aspect ratio calculation
                    t.replace(QLatin1Char(' '), QLatin1String("=@"));
                    t.replace(QLatin1Char(':'), QLatin1String("/"));
                } else {
                    t.replace(QLatin1Char(' '), QLatin1String("="));
                }
            }
            mltParameters << t;
        }
        int threadCount = QThread::idealThreadCount();
        if (threadCount > 2) {
            threadCount = qMin(threadCount - 1, 4);
        } else {
            threadCount = 1;
        }
        // Single-clip transcode: the MLT consumer thread pool
        // (real_time=-N, N>1) spin-waits and measured slower in both wall
        // and user CPU than real_time=-1 even on a 14-filter stack
        // (phase21 profile: heavy 16.88s/-1 vs 20.41s/-4 wall). Keep one
        // consumer thread and give the parallelism to the encoder, which
        // scales without spinning. Same choice proxytask already makes.
        mltParameters.append(QStringLiteral("real_time=-1"));
        mltParameters.append(QStringLiteral("threads=%1").arg(threadCount));

        // Ask for progress reporting
        mltParameters << QStringLiteral("progress=1");
        if (m_outPoint > 0) {
            mltParameters.prepend(QStringLiteral("out=%1").arg(m_outPoint));
            mltParameters.prepend(QStringLiteral("in=%1").arg(m_inPoint));
        }
        mltParameters.prepend(m_transcodeInfo.url);
        mltParameters.prepend(QStringLiteral("error"));
        mltParameters.prepend(QStringLiteral("-loglevel"));
        mltParameters.prepend(QStringLiteral("file,pipe"));
        mltParameters.prepend(QStringLiteral("-protocol_whitelist"));
        m_jobProcess = new QProcess();
        // m_jobProcess->setProcessChannelMode(QProcess::MergedChannels);
        QObject::connect(this, &TranscodeTask::jobCanceled, m_jobProcess, &QProcess::kill, Qt::DirectConnection);
        QObject::connect(m_jobProcess, &QProcess::readyReadStandardError, this, &TranscodeTask::processLogInfo, Qt::DirectConnection);
        m_jobProcess->start(KdenliveSettings::meltpath(), mltParameters);
        AbstractTask::setPreferredPriority(m_jobProcess->processId());
        m_jobProcess->waitForFinished(-1);
        result = m_jobProcess->exitStatus() == QProcess::NormalExit;
        QObject::disconnect(m_jobProcess, nullptr, this, nullptr);
        delete m_jobProcess;
        m_jobProcess = nullptr;
    } else {
        m_isFfmpegJob = true;
        QStringList parameters;
        if (KdenliveSettings::ffmpegpath().isEmpty()) {
            // FFmpeg not detected, cannot process the Job
            QMetaObject::invokeMethod(pCore.get(), "displayBinMessage", Qt::QueuedConnection,
                                      Q_ARG(QString, i18n("FFmpeg not found, please set path in Kdenlive's settings Environment")),
                                      Q_ARG(int, int(KMessageWidget::Warning)));
            return;
        }
        if (binClip) {
            m_jobDuration = int(binClip->duration().seconds());
        } else {
            m_jobDuration = -1;
        }
        parameters << QStringLiteral("-y");
        if (m_inPoint > -1) {
            parameters << QStringLiteral("-ss") << QString::number(GenTime(m_inPoint, pCore->getCurrentFps()).seconds());
        }
        parameters << QStringLiteral("-stats");
        // Bound FFmpeg's thread use per transcode job, as ProxyTask
        // already does: transcodes share the transcode pool
        // (proxythreads concurrent jobs), and without an explicit
        // limit each job's decoder, filter graph and encoder default
        // to roughly one thread per core, oversubscribing the CPU
        // several times over and competing with monitor playback.
        // Split the cores between the concurrent jobs, capped at 8.
        // A profile that sets its own -threads (pre- or post-params),
        // and hardware-decoding profiles (-hwaccel / cuvid), are left
        // untouched.
        int threadBudget = 0;
        if (!m_transcodeParams.contains(QStringLiteral("-threads")) && !m_transcodePreParams.contains(QStringLiteral("-threads")) &&
            !m_transcodeParams.contains(QStringLiteral("-hwaccel")) && !m_transcodePreParams.contains(QStringLiteral("-hwaccel")) &&
            !m_transcodeParams.contains(QStringLiteral("_cuvid")) && !m_transcodePreParams.contains(QStringLiteral("_cuvid"))) {
            const int concurrentJobs = qMax(1, KdenliveSettings::proxythreads());
            const int idealThreads = qMax(1, QThread::idealThreadCount());
            threadBudget = qBound(1, idealThreads / concurrentJobs, 8);
            // Input option: limits decoder threads; must precede -i.
            parameters << QStringLiteral("-threads") << QString::number(threadBudget);
        }
        if (!m_transcodePreParams.isEmpty()) {
            parameters << m_transcodePreParams.split(QStringLiteral(" "));
        }
        parameters << QStringLiteral("-i") << m_transcodeInfo.url;
        if (m_outPoint > -1) {
            parameters << QStringLiteral("-to") << QString::number(GenTime(m_outPoint - m_inPoint, pCore->getCurrentFps()).seconds());
        }
        // Only output error data
        parameters << QStringLiteral("-v") << QStringLiteral("error");
        // Make sure we keep the stream order
        parameters << QStringLiteral("-sn") << QStringLiteral("-dn");
        if (!m_transcodeParams.contains(QStringLiteral("-map ")) && !m_transcodeParams.contains(QStringLiteral(" amerge="))) {
            if (!m_transcodeParams.contains(QStringLiteral("-vn "))) {
                // Use 0:V to drop cover art streams
                parameters << QStringLiteral("-map") << QStringLiteral("0:V");
            }
            if (!m_transcodeParams.contains(QStringLiteral("-an "))) {
                parameters << QStringLiteral("-map") << QStringLiteral("0:a");
            }
        }
        QStringList params = m_transcodeParams.split(QLatin1Char(' '));
        for (const QString &s : std::as_const(params)) {
            QString t = s.simplified();
            if (t.startsWith(QLatin1String("%1"))) {
                parameters << t.replace(QLatin1String("%1"), destUrl);
            } else {
                parameters << t;
            }
        }
        if (threadBudget > 0) {
            // Output options: limit encoder and filter-graph threads to
            // the same per-job budget as the decoder (see above). They
            // must follow the profile params (a later -threads would
            // win, and profiles with their own were excluded above) and
            // precede the output file, which the profile's %1 token
            // already placed: FFmpeg accepts output options after the
            // output URL only as global options, so insert before the
            // destination instead of appending.
            // The profile token is "%1.<ext>", so the destination
            // parameter starts with destUrl rather than equalling it.
            int destIndex = -1;
            for (int i = parameters.size() - 1; i >= 0; --i) {
                if (parameters.at(i).startsWith(destUrl)) {
                    destIndex = i;
                    break;
                }
            }
            const QStringList threadOptions{QStringLiteral("-threads"), QString::number(threadBudget), QStringLiteral("-filter_threads"),
                                            QString::number(threadBudget)};
            if (destIndex >= 0) {
                for (int i = threadOptions.size() - 1; i >= 0; --i) {
                    parameters.insert(destIndex, threadOptions.at(i));
                }
            } else {
                parameters << threadOptions;
            }
        }
        qDebug() << "/// FULL TRANSCODE PARAMS:\n" << parameters << "\n------";
        m_jobProcess = new QProcess();
        QObject::connect(this, &TranscodeTask::jobCanceled, m_jobProcess, &QProcess::kill, Qt::DirectConnection);
        QObject::connect(m_jobProcess, &QProcess::readyReadStandardError, this, &TranscodeTask::processLogInfo, Qt::DirectConnection);
        m_jobProcess->start(KdenliveSettings::ffmpegpath(), parameters, QIODevice::ReadOnly);
        AbstractTask::setPreferredPriority(m_jobProcess->processId());
        m_jobProcess->waitForFinished(-1);
        result = m_jobProcess->exitStatus() == QProcess::NormalExit;
        QObject::disconnect(m_jobProcess, nullptr, this, nullptr);
        delete m_jobProcess;
        m_jobProcess = nullptr;
    }
    destUrl.append(transcoderExt);
    // remove temporary playlist if it exists
    m_progress = 100;
    QMetaObject::invokeMethod(m_object, "updateJobProgress");
    if (result) {
        if (QFileInfo(destUrl).size() == 0) {
            QFile::remove(destUrl);
            // File was not created
            QMetaObject::invokeMethod(pCore.get(), "displayBinLogMessage", Qt::QueuedConnection, Q_ARG(QString, i18n("Failed to create file.")),
                                      Q_ARG(int, int(KMessageWidget::Warning)), Q_ARG(QString, m_logDetails));
        } else {
            if (m_replaceProducer && binClip && binClip->clipType() != ClipType::Timeline) {
                QMap<QString, QString> sourceProps;
                QMap<QString, QString> newProps;
                sourceProps.insert(QStringLiteral("resource"), binClip->url());
                sourceProps.insert(QStringLiteral("kdenlive:originalurl"), binClip->url());
                sourceProps.insert(QStringLiteral("kdenlive:proxy"), binClip->getProducerProperty(QStringLiteral("kdenlive:proxy")));
                sourceProps.insert(QStringLiteral("kdenlive:clipname"), binClip->clipName());
                sourceProps.insert(QStringLiteral("_fullreload"), QStringLiteral("1"));
                newProps.insert(QStringLiteral("resource"), destUrl);
                newProps.insert(QStringLiteral("kdenlive:originalurl"), destUrl);
                newProps.insert(QStringLiteral("kdenlive:clipname"), QFileInfo(destUrl).fileName());
                newProps.insert(QStringLiteral("kdenlive:proxy"), QString());
                newProps.insert(QStringLiteral("_fullreload"), QStringLiteral("1"));
                if (m_checkProfile) {
                    pCore->bin()->shouldCheckProfile = true;
                }
                pCore->bin()->slotEditClipCommand(binClip->clipId(), sourceProps, newProps);
            } else {
                QString folder = QStringLiteral("-1");
                if (binClip) {
                    auto containingFolder = std::static_pointer_cast<ProjectFolder>(binClip->parent());
                    if (containingFolder) {
                        folder = containingFolder->clipId();
                    }
                }
                QMetaObject::invokeMethod(pCore->window(), "addProjectClip", Qt::QueuedConnection, Q_ARG(QString, destUrl), Q_ARG(QString, folder));
                // id = ClipCreator::createClipFromFile(destUrl, folderId, pCore->projectItemModel());
            }
        }
    } else {
        // Proxy process crashed
        QFile::remove(destUrl);
        if (!m_isCanceled) {
            QMetaObject::invokeMethod(pCore.get(), "displayBinLogMessage", Qt::QueuedConnection, Q_ARG(QString, i18n("Failed to create file.")),
                                      Q_ARG(int, int(KMessageWidget::Warning)), Q_ARG(QString, m_logDetails));
        }
    }
}

void TranscodeTask::processLogInfo()
{
    const QString buffer = QString::fromUtf8(m_jobProcess->readAllStandardError());
    AbstractTask::appendJobLogTail(m_logDetails, buffer);
    const int val = m_isFfmpegJob ? AbstractTask::ffmpegProgressPercent(buffer, m_jobDuration) : AbstractTask::mltProgressPercent(buffer);
    if (val >= 0 && m_progress != val) {
        m_progress = val;
        QMetaObject::invokeMethod(m_object, "updateJobProgress");
    }
}
