/*
    SPDX-FileCopyrightText: 2012 Simon Andreas Eugster <simon.eu@gmail.com>
    This file is part of kdenlive. See www.kdenlive.org.

SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "audioEnvelope.h"
#include "audioStreamInfo.h"
#include "bin/bin.h"
#include "bin/projectclip.h"
#include "core.h"
#include "kdenlive_debug.h"
#include <KLocalizedString>
#include <QElapsedTimer>
#include <QImage>
#include <QtConcurrent/QtConcurrentRun>
#include <algorithm>
#include <cmath>

AudioEnvelope::AudioEnvelope(const QString &binId, int clipId, std::pair<int, int> stream, size_t offset, size_t length, size_t startPos)
    : m_offset(offset)
    , m_clipId(clipId)
    , m_startpos(startPos)
{
    std::shared_ptr<ProjectClip> clip = (pCore && pCore->bin()) ? pCore->bin()->getBinClip(binId) : nullptr;
    if (!clip) {
        qCDebug(KDENLIVE_LOG) << "// Cannot create envelope, unknown bin clip: " << binId;
        connect(&m_watcher, &QFutureWatcherBase::finished, this, [this] { Q_EMIT envelopeReady(this); });
        return;
    }
    m_producer = clip->cloneProducer();
    if (!m_producer) {
        connect(&m_watcher, &QFutureWatcherBase::finished, this, [this] { Q_EMIT envelopeReady(this); });
        return;
    }
    if (length > 2000) {
        // Analyze on timeline clip zone only
        m_offset = 0;
        // set_in_and_out is inclusive: length frames end at offset+length-1
        const qint64 end = qMin<qint64>(qint64(offset) + qint64(length) - 1, 2147483647LL);
        m_producer->set_in_and_out(int(qMin<size_t>(offset, 2147483647)), int(end));
    }
    const int playtime = m_producer->get_playtime();
    m_envelopeSize = playtime > 0 ? size_t(playtime) : 0;

    m_producer->set("set.test_image", 1);
    if (stream.first > -1) {
        m_producer->set("audio_index", stream.first);
        m_producer->set("astream", stream.second);
    }
    connect(&m_watcher, &QFutureWatcherBase::finished, this, [this] { Q_EMIT envelopeReady(this); });
    if (!m_producer || !m_producer->is_valid()) {
        qCDebug(KDENLIVE_LOG) << "// Cannot create envelope for producer: " << binId;
    } else {
        m_info = std::make_unique<AudioInfo>(m_producer);
    }
}

AudioEnvelope::~AudioEnvelope()
{
    if (hasComputationStarted()) {
        // This is better than nothing, but does not seem enough to
        // guarantee safe deletion of the AudioEnvelope while the
        // computations are running: if the computations have just
        // finished, m_watcher might be finished, but the signal
        // 'envelopeReady' might still be pending while AudioEnvelope is
        // being deleted, which can cause a crash according to
        // https://doc.qt.io/qt-5/qobject.html#dtor.QObject.
        m_audioSummary.waitForFinished();
        m_watcher.waitForFinished();
    }
}

void AudioEnvelope::startComputeEnvelope()
{
    if (hasComputationStarted()) {
        // A second run would orphan the first future; the destructor
        // only waits for the stored one (use-after-free in the worker).
        return;
    }
    m_audioSummary = QtConcurrent::run(&AudioEnvelope::loadAndNormalizeEnvelope, this);
    m_watcher.setFuture(m_audioSummary);
}

bool AudioEnvelope::hasComputationStarted() const
{
    // An empty qFuture is canceled. QtConcurrent::run() returns a
    // future that does not support cancellation, so this is a good way
    // to check whether the computations have started.
    return !m_audioSummary.isCanceled();
}

const AudioEnvelope::AudioSummary &AudioEnvelope::audioSummary()
{
    Q_ASSERT(hasComputationStarted());
    m_audioSummary.waitForFinished();
    Q_ASSERT(m_audioSummary.constBegin() != m_audioSummary.constEnd());
    // We use this instead of m_audioSummary.result() in order to return
    // a const reference instead of a copy.
    return *m_audioSummary.constBegin();
}

size_t AudioEnvelope::offset()
{
    return m_offset;
}

const std::vector<qint64> &AudioEnvelope::envelope()
{
    // Blocks until the summary is available.
    return audioSummary().audioAmplitudes;
}

AudioEnvelope::AudioSummary AudioEnvelope::loadAndNormalizeEnvelope() const
{
    qCDebug(KDENLIVE_LOG) << "Loading envelope …";
    AudioSummary summary(m_envelopeSize);
    if (!m_info || m_info->size() < 1 || m_envelopeSize == 0 || !m_producer) {
        return summary;
    }
    int samplingRate = m_info->info(0)->samplingRate();
    mlt_audio_format format_s16 = mlt_audio_s16;
    int channels = 1;

    QElapsedTimer t;
    t.start();
    m_producer->seek(0);
    size_t max = summary.audioAmplitudes.size();
    const float fps = float(m_producer->get_fps());
    int lastPercent = -1;
    for (size_t i = 0; i < max; ++i) {
        std::unique_ptr<Mlt::Frame> frame(m_producer->get_frame(int(i)));
        summary.audioAmplitudes[i] = 0;
        if (!frame || !frame->is_valid()) {
            continue;
        }
        qint64 position = mlt_frame_get_position(frame->get_frame());
        int samples = mlt_audio_calculate_frame_samples(fps, samplingRate, position);
        auto *data = static_cast<qint16 *>(frame->get_audio(format_s16, samplingRate, channels, samples));
        if (data == nullptr || samples < 0) {
            continue;
        }

        // Accumulate in a local instead of read-modify-writing the
        // envelope entry (memory) for every sample.
        qint64 amplitude = 0;
        for (int k = 0; k < samples; ++k) {
            amplitude += std::abs(int(data[k]));
        }
        summary.audioAmplitudes[i] = amplitude;
        // This used to post a (translated, signal-emitting) progress
        // message for every frame -- 108000 of them for a 1h track,
        // from a worker thread. The percentage only changes 100 times.
        const int percent = int(100 * i / max);
        if (percent != lastPercent) {
            lastPercent = percent;
            pCore->displayMessage(i18n("Processing data analysis"), ProcessingJobMessage, percent);
        }
    }
    qCDebug(KDENLIVE_LOG) << "Calculating the envelope (" << m_envelopeSize << " frames) took " << t.elapsed() << " ms.";
    qCDebug(KDENLIVE_LOG) << "Normalizing envelope …";
    const qint64 meanBeforeNormalization =
        summary.audioAmplitudes.empty()
            ? 0
            : std::accumulate(summary.audioAmplitudes.begin(), summary.audioAmplitudes.end(), 0LL) / qint64(summary.audioAmplitudes.size());

    // Normalize the envelope.
    summary.amplitudeMax = 0;
    for (size_t i = 0; i < max; ++i) {
        summary.audioAmplitudes[i] -= meanBeforeNormalization;
        summary.amplitudeMax = std::max(summary.amplitudeMax, qAbs(summary.audioAmplitudes[i]));
    }
    pCore->displayMessage(i18n("Audio analysis finished"), OperationCompletedMessage, 300);
    return summary;
}

int AudioEnvelope::clipId() const
{
    return m_clipId;
}

size_t AudioEnvelope::startPos() const
{
    return m_startpos;
}

QImage AudioEnvelope::drawEnvelope()
{
    const AudioSummary &summary = audioSummary();

    QImage img(int(m_envelopeSize), 400, QImage::Format_ARGB32);
    img.fill(qRgb(255, 255, 255));

    if (summary.amplitudeMax == 0) {
        return img;
    }

    const QRgb barColor = qRgb(50, 50, 50);
    for (int x = 0; x < img.width(); ++x) {
        double fy = double(summary.audioAmplitudes[size_t(x)]) / summary.amplitudeMax * img.height();
        for (int y = img.height() - 1; y > img.height() - 1 - fy; --y) {
            reinterpret_cast<QRgb *>(img.scanLine(y))[x] = barColor;
        }
    }
    return img;
}

void AudioEnvelope::dumpInfo()
{
    if (!m_audioSummary.isFinished()) {
        qCDebug(KDENLIVE_LOG) << "Envelope not yet generated, no information available.";
    } else {
        const AudioSummary &summary = audioSummary();
        qCDebug(KDENLIVE_LOG) << "Envelope info"
                              << "\n* size = " << summary.audioAmplitudes.size() << "\n* max = " << summary.amplitudeMax;
    }
}
