/*
    SPDX-FileCopyrightText: 2011 Jean-Baptiste Mardelle <jb@kdenlive.org>

SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "proxytask.h"
#include "bin/bin.h"
#include "bin/projectclip.h"
#include "bin/projectitemmodel.h"
#include "core.h"
#include "doc/kdenlivedoc.h"
#include "kdenlivesettings.h"
#include "utils/uiutils.h"

#include <QImageReader>
#include <QProcess>
#include <QTemporaryFile>
#include <QThread>

#include <KLocalizedString>

namespace {
// A proxy file that exists and is non-empty is not necessarily usable: a
// truncated/garbage cache file was previously reused and installed as the
// timeline producer, after which melt renders black+silent with exit 0.
// Decode a single video frame with ffmpeg (already a ProxyTask dependency)
// before trusting the file. Image proxies are checked by QImageReader.
bool isUsableProxyFile(const QString &dest, bool isImage, bool hasVideo)
{
    if (QFileInfo(dest).size() == 0) {
        return false;
    }
    if (isImage) {
        QImageReader reader(dest);
        return reader.canRead();
    }
    const QString ffmpeg = KdenliveSettings::ffmpegpath();
    if (!QFileInfo(ffmpeg).isFile()) {
        return true; // cannot validate; keep previous size-only behaviour
    }
    QProcess probe;
    probe.start(ffmpeg,
                {QStringLiteral("-hide_banner"), QStringLiteral("-v"), QStringLiteral("error"), QStringLiteral("-protocol_whitelist"),
                 QStringLiteral("file,pipe"), QStringLiteral("-i"), dest, QStringLiteral("-map"),
                 hasVideo ? QStringLiteral("0:v:0") : QStringLiteral("0:a:0"), QStringLiteral("-frames:v"), QStringLiteral("1"),
                 QStringLiteral("-frames:a"), QStringLiteral("1"), QStringLiteral("-f"), QStringLiteral("null"), QStringLiteral("-")},
                QIODevice::ReadOnly);
    if (!probe.waitForFinished(30000)) {
        probe.kill();
        return false;
    }
    return probe.exitStatus() == QProcess::NormalExit && probe.exitCode() == 0;
}

// proxyresize is a free-form document property: odd values break x264-family
// profiles (width not divisible by 2) and values above the source width
// upscale small clips into proxies larger than the original.
int clampedProxyWidth(int requested, int sourceWidth)
{
    int width = requested > 0 ? requested : 640;
    if (sourceWidth > 0) {
        width = qMin(width, sourceWidth);
    }
    width -= width % 2;
    return qMax(width, 16);
}
} // namespace

ProxyTask::ProxyTask(const ObjectId &owner, QObject *object)
    : AbstractTask(owner, AbstractTask::PROXYJOB, object)
    , m_jobDuration(0)
    , m_isFfmpegJob(true)
{
    m_description = i18n("Creating proxy");
}

void ProxyTask::start(const ObjectId &owner, QObject *object, bool force)
{
    // See if there is already a task for this MLT service and resource.
    if (pCore->taskManager.hasPendingJob(owner, AbstractTask::PROXYJOB)) {
        return;
    }
    ProxyTask *task = new ProxyTask(owner, object);
    // Otherwise, start a new proxy generation thread.
    task->m_isForce = force;
    pCore->taskManager.startTask(owner.itemId, task);
}

void ProxyTask::run()
{
    AbstractTaskDone whenFinished(m_owner.itemId, this);
    if (m_isCanceled || pCore->taskManager.isBlocked()) {
        return;
    }
    QMutexLocker lock(&m_runMutex);
    m_progress = 0;
    m_running = true;
    auto binClip = pCore->projectItemModel()->getClipByBinID(QString::number(m_owner.itemId));
    if (binClip == nullptr) {
        return;
    }
    const QString dest = binClip->getProducerProperty(QStringLiteral("kdenlive:proxy"));
    QFileInfo fInfo(dest);
    const bool isImageClip = binClip->clipType() == ClipType::Image;
    if (binClip->getProducerIntProperty(QStringLiteral("_overwriteproxy")) == 0 && fInfo.exists() && fInfo.size() > 0 &&
        isUsableProxyFile(dest, isImageClip, binClip->hasVideo())) {
        // Proxy clip already created and decodable
        m_progress = 100;
        QMetaObject::invokeMethod(m_object, "updateJobProgress");
        QMetaObject::invokeMethod(binClip.get(), "updateProxyProducer", Qt::QueuedConnection, Q_ARG(QString, dest));
        return;
    }
    if (fInfo.exists() && fInfo.size() > 0 && binClip->getProducerIntProperty(QStringLiteral("_overwriteproxy")) == 0) {
        // Existing proxy is corrupt/undecodable: drop it and regenerate below
        // instead of installing it as the timeline producer.
        QFile::remove(dest);
    }

    ClipType::ProducerType type = binClip->clipType();
    m_progress = 0;
    bool result = false;
    QString source = binClip->getProducerProperty(QStringLiteral("kdenlive:originalurl"));
    bool disable_exif = binClip->getProducerIntProperty(QStringLiteral("disable_exif")) == 1;

    if (type == ClipType::Playlist || type == ClipType::SlideShow) {
        // change FFmpeg params to MLT format
        m_isFfmpegJob = false;
        QStringList mltParameters = {QStringLiteral("-loglevel"), QStringLiteral("error")};
        QTemporaryFile *playlist = nullptr;
        bool hasAudio = binClip->hasAudio();
        bool hasVideo = binClip->hasVideo();
        // set clip origin
        if (type == ClipType::Playlist) {
            // Special case: playlists use the special 'consumer' producer to support resizing
            source.prepend(QStringLiteral("consumer:"));
        } else {
            // create temporary playlist to generate proxy
            // we save a temporary .mlt clip for rendering
            QDomDocument doc;
            QDomElement xml = binClip->toXml(doc, false);
            playlist = new QTemporaryFile();
            playlist->setFileTemplate(playlist->fileTemplate() + QStringLiteral(".mlt"));
            if (playlist->open()) {
                source = playlist->fileName();
                QTextStream out(playlist);
                out << doc.toString();
                playlist->close();
            }
        }
        mltParameters << QStringLiteral("-profile") << pCore->getCurrentProfilePath();
        mltParameters << source;
        // set destination
        mltParameters << QStringLiteral("-consumer") << QStringLiteral("avformat:%1").arg(dest) << QStringLiteral("out=%1").arg(binClip->frameDuration());
        QString parameter;
        if (binClip->hasAlpha()) {
            // check if this is a VP8/VP9 clip and enforce libvpx codec
            parameter = KdenliveSettings::proxyalphaparams().simplified();
            if (parameter.isEmpty()) {
                // Automatic setting, decide based on hw support
                parameter = pCore->currentDoc()->getAutoProxyAlphaProfile();
            }
        } else {
            parameter = pCore->currentDoc()->getDocumentProperty(QStringLiteral("proxyparams")).simplified();
            if (parameter.isEmpty()) {
                // Automatic setting, decide based on hw support
                parameter = pCore->currentDoc()->getAutoProxyProfile();
                bool nvenc = parameter.contains(QStringLiteral("%nvcodec"));
                if (nvenc) {
                    parameter = parameter.section(QStringLiteral("-i"), 1);
                    parameter.replace(QStringLiteral("scale_cuda"), QStringLiteral("scale"));
                    parameter.replace(QStringLiteral("scale_npp"), QStringLiteral("scale"));
                    parameter.prepend(QStringLiteral("-pix_fmt yuv420p"));
                }
            }
        }
        int proxyResize = clampedProxyWidth(pCore->currentDoc()->getDocumentProperty(QStringLiteral("proxyresize")).toInt(),
                                            binClip->getProducerProperty(QStringLiteral("meta.media.width")).toInt());
        parameter.replace(QStringLiteral("%width"), QString::number(proxyResize));
        if (parameter.contains(QLatin1String("-i "))) {
            // Remove the source input if any
            parameter.remove(QLatin1String("-i "));
        }

        QStringList params = parameter.split(QLatin1Char('-'), Qt::SkipEmptyParts);
        double display_ratio;
        if (source.startsWith(QLatin1String("consumer:"))) {
            display_ratio = KdenliveDoc::getDisplayRatio(source.section(QLatin1Char(':'), 1));
        } else {
            display_ratio = KdenliveDoc::getDisplayRatio(source);
        }
        if (display_ratio < 1e-6) {
            display_ratio = 1;
        }

        bool skipNext = false;
        for (const QString &s : std::as_const(params)) {
            QString t = s.simplified();
            if (skipNext) {
                skipNext = false;
                continue;
            }
            if (t.count(QLatin1Char(' ')) == 0) {
                t.append(QLatin1String("=1"));
            } else if (t.startsWith(QLatin1String("vf "))) {
                skipNext = true;
                bool ok = false;
                int width = t.section(QLatin1Char('='), 1, 1).section(QLatin1Char(':'), 0, 0).toInt(&ok);
                if (!ok) {
                    width = 640;
                }
                int height = int(width / display_ratio);
                // Make sure we get an even height
                height += height % 2;
                mltParameters << QStringLiteral("s=%1x%2").arg(width).arg(height);
                if (t.contains(QStringLiteral("yadif"))) {
                    mltParameters << QStringLiteral("progressive=1");
                }
                continue;
            } else {
                t.replace(QLatin1Char(' '), QLatin1String("="));
                if (t == QLatin1String("acodec=copy") && type == ClipType::Playlist) {
                    // drop this for playlists, otherwise we have no sound in proxies
                    continue;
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
        // real_time parameter seems to cause rendering artifacts with playlist clips
        // mltParameters.append(QStringLiteral("real_time=-%1").arg(threadCount));
        mltParameters.append(QStringLiteral("threads=%1").arg(threadCount));
        mltParameters.append(QStringLiteral("terminate_on_pause=1"));

        // TODO: currently, when rendering an xml file through melt, the display ration is lost, so we enforce it manually
        mltParameters << QStringLiteral("aspect=") + QString::number(display_ratio, 'f');

        // Ask for progress reporting
        mltParameters << QStringLiteral("progress=1");
        if (!hasAudio) {
            mltParameters << QStringLiteral("audio_off=1");
            mltParameters << QStringLiteral("an=1");
        }
        if (!hasVideo) {
            mltParameters << QStringLiteral("video_off=1");
            mltParameters << QStringLiteral("vn=1");
        }
        qDebug() << "::: STARTING MLT PROXY TASK:\n" << mltParameters << "\n..................................";

        m_jobProcess = new QProcess();
        QObject::connect(this, &ProxyTask::jobCanceled, m_jobProcess, &QProcess::kill, Qt::DirectConnection);
        QObject::connect(m_jobProcess, &QProcess::readyReadStandardError, this, &ProxyTask::processLogInfo, Qt::DirectConnection);
        m_jobProcess->start(KdenliveSettings::meltpath(), mltParameters);
        AbstractTask::setPreferredPriority(m_jobProcess->processId());
        m_jobProcess->waitForFinished(-1);
        // Was NormalExit only: melt exiting nonzero with a partial,
        // non-empty dest was reported as success and the corrupt proxy
        // installed via updateProxyProducer(). Match the ffmpeg branch.
        result = m_jobProcess->exitStatus() == QProcess::NormalExit && m_jobProcess->exitCode() == 0;
        if (!result && !m_isCanceled) {
            AbstractTask::appendJobLogTail(m_logDetails, QString::fromUtf8(m_jobProcess->readAllStandardError()));
        }
        QObject::disconnect(m_jobProcess, nullptr, this, nullptr);
        delete m_jobProcess;
        m_jobProcess = nullptr;
        delete playlist;
    } else if (type == ClipType::Image) {
        m_isFfmpegJob = false;
        // Image proxy
        QImageReader imgReader(source);
        imgReader.setAutoTransform(!disable_exif);
        imgReader.setAllocationLimit(256); // MB; decompression-bomb guard
        // Ask the decoder for the proxy size up front instead of decoding a
        // possibly gigantic image in full only to scale it down. Plugins
        // that cannot scale while decoding simply ignore this.
        const QSize sourceSize = imgReader.size();
        const int proxySize = KdenliveSettings::proxyimagesize();
        if (proxySize > 0 && sourceSize.isValid() && qMax(sourceSize.width(), sourceSize.height()) > proxySize &&
            imgReader.supportsOption(QImageIOHandler::ScaledSize)) {
            // Dimensions are pre-transform; swap for 90/270-degree
            // EXIF rotation (only when auto-transform will apply it)
            // so the scaled decode target matches the oriented image
            // (a14). The exact scale below still runs on the result.
            const auto transformation = imgReader.transformation();
            const bool rotated = imgReader.autoTransform() &&
                                 (transformation == QImageIOHandler::TransformationRotate90 ||
                                  transformation == QImageIOHandler::TransformationRotate270 ||
                                  transformation == QImageIOHandler::TransformationMirrorAndRotate90 ||
                                  // Qt has no MirrorAndRotate270; FlipAndRotate90
                                  // is the remaining dimension-swapping transform.
                                  transformation == QImageIOHandler::TransformationFlipAndRotate90);
            const QSize orientedSize = rotated ? sourceSize.transposed() : sourceSize;
            const QSize targetSize = orientedSize.scaled(proxySize, proxySize, Qt::KeepAspectRatio);
            imgReader.setScaledSize(rotated ? targetSize.transposed() : targetSize);
        }
        QImage i = imgReader.read();
        if (i.isNull()) {
            result = false;
            QMetaObject::invokeMethod(pCore.get(), "displayBinMessage", Qt::QueuedConnection, Q_ARG(QString, i18n("Cannot load image %1.", source)),
                                      Q_ARG(int, int(KMessageWidget::Warning)));
            m_progress = 100;
            QMetaObject::invokeMethod(m_object, "updateJobProgress");
            return;
        }

        QImage proxy;
        // Images are scaled to predefined size. Decide from the source
        // size: the decoded image may already be at proxy size.
        const int maxSize = sourceSize.isValid() ? qMax(sourceSize.width(), sourceSize.height()) : qMax(i.width(), i.height());
        if (proxySize > 0 && proxySize < maxSize) {
            if (qMax(i.width(), i.height()) > proxySize) {
                proxy = i.width() > i.height() ? i.scaledToWidth(proxySize) : i.scaledToHeight(proxySize);
            } else {
                proxy = i;
            }
            result = !proxy.isNull() && proxy.save(dest);
        } else {
            // Image is too small to be proxied
            m_logDetails = i18n("Image too small to be proxied.");
            result = false;
        }
    } else {
        m_isFfmpegJob = true;
        if (!QFileInfo(KdenliveSettings::ffmpegpath()).isFile()) {
            // FFmpeg not detected, cannot process the Job
            QMetaObject::invokeMethod(pCore.get(), "displayBinMessage", Qt::QueuedConnection,
                                      Q_ARG(QString, i18n("FFmpeg not found, please set path in Kdenlive's settings Environment")),
                                      Q_ARG(int, int(KMessageWidget::Warning)));
            result = true;
            m_progress = 100;
            QMetaObject::invokeMethod(m_object, "updateJobProgress");
            return;
        }
        // Only output error data, make sure we don't block when proxy file already exists
        QStringList parameters = {QStringLiteral("-hide_banner"), QStringLiteral("-y"),    QStringLiteral("-stats"),
                                  QStringLiteral("-v"),           QStringLiteral("error"), QStringLiteral("-protocol_whitelist"),
                                  QStringLiteral("file,pipe")};

        m_jobDuration = int(binClip->duration().seconds());
        if (binClip->hasProducerProperty(QStringLiteral("kdenlive:camcorderproxy"))) {
            // ffmpeg -an -i proxy.mp4 -vn -i original.MXF -map 0:v -map 1:a -c:v copy out.MP4
            // Create a new proxy file with video from camcorder proxy and audio from source clip
            const QString proxyPath = binClip->getProducerProperty(QStringLiteral("kdenlive:camcorderproxy"));
            parameters << QStringLiteral("-an") << QStringLiteral("-i") << proxyPath;
            if (binClip->audioStreamsCount() > 0) {
                parameters << QStringLiteral("-vn") << QStringLiteral("-i") << source;
                parameters << QStringLiteral("-map") << QStringLiteral("0:v") << QStringLiteral("-map") << QStringLiteral("1:a");
            }
            parameters << QStringLiteral("-c:v") << QStringLiteral("copy") << dest;
        } else {
            QString proxyParams;
            if (binClip->hasAlpha()) {
                // check if this is a VP8/VP9 clip and enforce libvpx codec
                proxyParams = KdenliveSettings::proxyalphaparams().simplified();
                if (proxyParams.isEmpty()) {
                    // Automatic setting, decide based on hw support
                    proxyParams = pCore->currentDoc()->getAutoProxyAlphaProfile();
                }
                if ((binClip->clipType() == ClipType::AV || binClip->clipType() == ClipType::Video)) {
                    const QString codec = binClip->videoCodecProperty(QStringLiteral("name"));
                    if (codec == QLatin1String("libvpx-vp9")) {
                        proxyParams.prepend(QStringLiteral("-c:v libvpx-vp9 -i "));
                    } else if (codec == QLatin1String("libvpx")) {
                        proxyParams.prepend(QStringLiteral("-c:v libvpx -i "));
                    }
                }
            } else {
                proxyParams = pCore->currentDoc()->getDocumentProperty(QStringLiteral("proxyparams")).simplified();
                if (proxyParams.isEmpty()) {
                    // Automatic setting, decide based on hw support
                    proxyParams = pCore->currentDoc()->getAutoProxyProfile();
                } else {
                    // Sanitize parameters
                    const QString sanitized = proxyParams.remove(QLatin1Char('\\'));
                    const QString proxyExtension = pCore->currentDoc()->getDocumentProperty(QStringLiteral("proxyextension"));
                    if (!UiUtils::isTrustedProxyProfile(sanitized, proxyExtension, nullptr)) {
                        proxyParams = pCore->currentDoc()->getAutoProxyProfile();
                    }
                    const QStringList forbiddenArgs = UiUtils::getProxyForbiddenParams();
                    for (auto &f : forbiddenArgs) {
                        if (sanitized.contains(f)) {
                            // Unwanted param found, discard parameters
                            proxyParams = pCore->currentDoc()->getAutoProxyProfile();
                            break;
                        }
                    }
                }
            }
            int proxyResize = clampedProxyWidth(pCore->currentDoc()->getDocumentProperty(QStringLiteral("proxyresize")).toInt(),
                                            binClip->getProducerProperty(QStringLiteral("meta.media.width")).toInt());
            if (!proxyParams.contains(QLatin1String("mjpeg")) && !proxyParams.contains(QLatin1String("mpeg2video"))) {
                parameters << QStringLiteral("-noautorotate");
            }
            // Check if source is interlaced
            bool interlacedSource = false;
            // TODO: should proxy clips keep interlacing ?
            /*if (binClip->getProducerIntProperty(QStringLiteral("meta.media.progressive")) == 0) {
                // Interlaced
                interlacedSource = true;
                qDebug() << "::: Interlaced content disabling nvidia codecs";
            } else {
                qDebug() << "::: Found progressive content";
            }*/
            bool vaapi = proxyParams.contains(QStringLiteral("vaapi"));
            if (vaapi && interlacedSource) {
                // Disable vaapi if source is interlaced
                proxyParams = proxyParams.section(QStringLiteral("-i "), 1);
                proxyParams.replace(QStringLiteral(",format=nv12,hwupload"), QString());
                proxyParams.replace(QStringLiteral("h264_vaapi"), QStringLiteral("libx264"));
            }
            bool nvenc = proxyParams.contains(QStringLiteral("%nvcodec"));
            if (nvenc) {
                QString pix_fmt = binClip->videoCodecProperty(QStringLiteral("pix_fmt"));
                QString codec = binClip->videoCodecProperty(QStringLiteral("name"));
                QStringList supportedCodecs{QStringLiteral("hevc"),  QStringLiteral("h264"),  QStringLiteral("mjpeg"),
                                            QStringLiteral("mpeg1"), QStringLiteral("mpeg2"), QStringLiteral("mpeg4"),
                                            QStringLiteral("vc1"),   QStringLiteral("vp8"),   QStringLiteral("vp9")};
                QStringList supportedPixFmts{QStringLiteral("yuv420p"), QStringLiteral("yuyv422"), QStringLiteral("rgb24"),
                                             QStringLiteral("bgr24"),   QStringLiteral("yuv422p"), QStringLiteral("yuv444p"),
                                             QStringLiteral("rgb32"),   QStringLiteral("yuv410p"), QStringLiteral("yuv411p")};

                // Check if the transcoded file uses a cuda supported codec (we don't check for specific cards so not 100% exact)
                bool supported = !interlacedSource && supportedCodecs.contains(codec) && supportedPixFmts.contains(pix_fmt);
                if (supported && proxyParams.contains(QStringLiteral("scale_npp")) && !KdenliveSettings::nvScalingEnabled()) {
                    supported = false;
                }
                if (supported && proxyParams.contains(QStringLiteral("%frameSize"))) {
                    int w = proxyResize;
                    int h = 0;
                    int oW = binClip->getProducerProperty(QStringLiteral("meta.media.width")).toInt();
                    int oH = binClip->getProducerProperty(QStringLiteral("meta.media.height")).toInt();
                    if (oH > 0 && oW > 0) { // oW==0: integer div-by-zero crash
                        h = w * oH / oW;
                    } else {
                        h = int(w / pCore->getCurrentDar());
                    }
                    h += h % 2;
                    proxyParams.replace(QStringLiteral("%frameSize"), QStringLiteral("%1x%2").arg(w).arg(h));
                }
                if (supported) {
                    // Full hardware decoding supported
                    codec.append(QStringLiteral("_cuvid"));
                    proxyParams.replace(QStringLiteral("%nvcodec"), codec);
                } else {
                    proxyParams = proxyParams.section(QStringLiteral("-i "), 1);
                    if (!supportedPixFmts.contains(pix_fmt)) {
                        proxyParams.prepend(QStringLiteral("-pix_fmt yuv420p "));
                    }
                    proxyParams.replace(QStringLiteral("scale_cuda"), QStringLiteral("scale"));
                    proxyParams.replace(QStringLiteral("scale_npp"), QStringLiteral("scale"));
                    if (interlacedSource) {
                        // nVidia does not support interlaced encoding
                        proxyParams.replace(QStringLiteral("h264_nvenc"), QStringLiteral("libx264"));
                    }
                }
            }
            proxyParams.replace(QStringLiteral("%width"), QString::number(proxyResize));
            // Bound FFmpeg's thread use per proxy job. Without an explicit
            // limit, decoding, filtering and encoding each default to roughly
            // one thread per core, so the concurrent jobs allowed by the
            // transcode pool (proxythreads, default 2) oversubscribe the CPU
            // several times over and compete with monitor playback, which the
            // lowered process priority alone does not prevent (cache and
            // memory-bandwidth contention, thread wakeups). Split the cores
            // between the concurrent jobs instead, capped at 8: a proxy is
            // downscaled (640px by default), so more threads than that buy
            // little and only add frame-buffer memory. A profile that sets
            // its own -threads, and hardware-decoding profiles (-hwaccel /
            // cuvid), are left untouched.
            int threadBudget = 0;
            if (!proxyParams.contains(QStringLiteral("-threads")) && !proxyParams.contains(QStringLiteral("-hwaccel")) &&
                !proxyParams.contains(QStringLiteral("_cuvid"))) {
                const int concurrentJobs = qMax(1, KdenliveSettings::proxythreads());
                const int idealThreads = qMax(1, QThread::idealThreadCount());
                threadBudget = qBound(1, idealThreads / concurrentJobs, 8);
                // Input option: limits decoder threads. It must precede -i,
                // which is only appended below / inside proxyParams.
                parameters << QStringLiteral("-threads") << QString::number(threadBudget);
            }
            bool disableAutorotate = binClip->getProducerProperty(QStringLiteral("autorotate")) == QLatin1String("0");
            if (disableAutorotate || proxyParams.contains(QStringLiteral("-noautorotate"))) {
                // The noautorotate flag must be passed before input source
                parameters << QStringLiteral("-noautorotate");
                proxyParams.replace(QStringLiteral("-noautorotate"), QString());
            }
            if (proxyParams.contains(QLatin1String("-i "))) {
                // we have some pre-filename parameters, filename will be inserted later
            } else {
                parameters << QStringLiteral("-i") << source;
            }
            const QStringList params = proxyParams.split(QLatin1Char(' '), Qt::SkipEmptyParts);
            for (const QString &s : params) {
                QString t = s.simplified();
                parameters << t;
                if (t == QLatin1String("-i")) {
                    parameters << source;
                }
            }
            if (interlacedSource) {
                // Keep interlacing
                parameters << QStringLiteral("-flags") << QStringLiteral("+ildct+ilme") << QStringLiteral("-top") << QStringLiteral("-1");
            }
            if (threadBudget > 0) {
                // Output options: limit encoder and filter-graph threads to
                // the same per-job budget as the decoder (see above).
                parameters << QStringLiteral("-threads") << QString::number(threadBudget) << QStringLiteral("-filter_threads")
                           << QString::number(threadBudget);
            }

            // Make sure we keep the stream order
            parameters << QStringLiteral("-sn") << QStringLiteral("-dn");
            if (binClip->hasProducerProperty(QStringLiteral("kdenlive:coverartstream"))) {
                // Use 0:V to drop cover art streams
                // TODO: this might change the streams index
                parameters << QStringLiteral("-map") << QStringLiteral("0:V");
                if (binClip->clipType() == ClipType::AV || binClip->clipType() == ClipType::Audio) {
                    // Only add audio transcoding if source has audio
                    parameters << QStringLiteral("-map") << QStringLiteral("0:a");
                }
            } else {
                parameters << QStringLiteral("-map") << QStringLiteral("0");
            }
            // Drop unknown streams instead of aborting
            parameters << QStringLiteral("-ignore_unknown");
            parameters << dest;
            qDebug() << "/// FULL PROXY PARAMS:\n" << parameters << "\n------";
        }
        m_jobProcess = new QProcess();
        QObject::connect(m_jobProcess, &QProcess::readyReadStandardError, this, &ProxyTask::processLogInfo, Qt::DirectConnection);
        QObject::connect(this, &ProxyTask::jobCanceled, m_jobProcess, &QProcess::kill, Qt::DirectConnection);
        m_jobProcess->start(KdenliveSettings::ffmpegpath(), parameters, QIODevice::ReadOnly);
        AbstractTask::setPreferredPriority(m_jobProcess->processId());
        m_jobProcess->waitForFinished(-1);
        result = m_jobProcess->exitStatus() == QProcess::NormalExit && m_jobProcess->exitCode() == 0;
        if (!result && !m_isCanceled) {
            AbstractTask::appendJobLogTail(m_logDetails, QString::fromUtf8(m_jobProcess->readAllStandardError()));
        }
        QObject::disconnect(m_jobProcess, nullptr, this, nullptr);
        delete m_jobProcess;
        m_jobProcess = nullptr;
    }
    // remove temporary playlist if it exists
    m_progress = 100;
    if (result && !m_isCanceled) {
        if (!isUsableProxyFile(dest, type == ClipType::Image, binClip && binClip->hasVideo())) {
            QFile::remove(dest);
            // File was not created, or was created corrupt/undecodable
            result = false;
            QMetaObject::invokeMethod(pCore.get(), "displayBinLogMessage", Qt::QueuedConnection, Q_ARG(QString, i18n("Failed to create proxy clip.")),
                                      Q_ARG(int, int(KMessageWidget::Warning)), Q_ARG(QString, m_logDetails));
            if (binClip) {
                stringMap proxyValue = {{QStringLiteral("kdenlive:proxy"), QStringLiteral("-")}};
                QMetaObject::invokeMethod(binClip.get(), "setProperties", Qt::BlockingQueuedConnection, Q_ARG(stringMap, proxyValue), Q_ARG(bool, true));
            }
        } else if (binClip) {
            // Job successful
            QMetaObject::invokeMethod(binClip.get(), "updateProxyProducer", Qt::BlockingQueuedConnection, Q_ARG(QString, dest));
        }
    } else {
        // Proxy process crashed of failed
        QFile::remove(dest);
        if (!m_isCanceled) {
            QMetaObject::invokeMethod(pCore.get(), "displayBinLogMessage", Qt::QueuedConnection, Q_ARG(QString, i18n("Failed to create proxy clip.")),
                                      Q_ARG(int, int(KMessageWidget::Warning)), Q_ARG(QString, m_logDetails));
            if (binClip) {
                stringMap proxyValue = {{QStringLiteral("kdenlive:proxy"), QStringLiteral("-")}};
                QMetaObject::invokeMethod(binClip.get(), "setProperties", Qt::BlockingQueuedConnection, Q_ARG(stringMap, proxyValue), Q_ARG(bool, true));
            }
        }
    }
    QMetaObject::invokeMethod(m_object, "updateJobProgress");
    return;
}

void ProxyTask::processLogInfo()
{
    const QString buffer = QString::fromUtf8(m_jobProcess->readAllStandardError());
    // Bounded tail + shared progress parsers (a14): ffmpeg -stats / a
    // spewing melt could otherwise grow the log without bound and
    // re-scan/split the whole chunk per progress line.
    AbstractTask::appendJobLogTail(m_logDetails, buffer);
    const int val = m_isFfmpegJob ? AbstractTask::ffmpegProgressPercent(buffer, m_jobDuration) : AbstractTask::mltProgressPercent(buffer);
    if (val >= 0) {
        const int clamped = qBound(0, val, 100);
        if (m_progress != clamped) {
            m_progress = clamped;
            QMetaObject::invokeMethod(m_object, "updateJobProgress");
        }
    }
}
