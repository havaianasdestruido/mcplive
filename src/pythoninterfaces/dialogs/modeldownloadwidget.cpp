/*
    SPDX-FileCopyrightText: 2024 Jean-Baptiste Mardelle <jb@kdenlive.org>

    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "modeldownloadwidget.h"

#include <KLocalizedString>

#include <QApplication>
#include <QDebug>
#include <QHBoxLayout>
#include <QLabel>
#include <QProcess>
#include <QProgressBar>
#include <QPushButton>
#include <QToolButton>
#include <QtConcurrent/QtConcurrentRun>

ModelDownloadWidget::ModelDownloadWidget(SpeechToText *engine, const QString &scriptPath, const QStringList &args, QWidget *parent)
    : QWidget(parent)
    , m_engine(engine)
    , m_scriptPath(scriptPath)
    , m_args(args)
{
    auto *l = new QHBoxLayout;
    setLayout(l);
    m_tb = new QToolButton(this);
    m_tb->setAutoRaise(true);
    m_tb->setIcon(QIcon::fromTheme(QStringLiteral("dialog-close")));
    m_tb->setToolTip(i18n("Cancel download"));
    l->addWidget(m_tb);
    // The cancel button was never wired up: clicking it did nothing while
    // a multi-GB download ran. It now aborts the script process.
    connect(m_tb, &QToolButton::clicked, this, [this]() {
        if (!m_running) {
            return;
        }
        m_cancelRequested = true;
        m_tb->setEnabled(false);
        m_status->setText(i18n("Cancelling…"));
        Q_EMIT abortScript();
    });
    m_pb = new QProgressBar(this);
    l->addWidget(m_pb);
    // Indeterminate until the script reports a real percentage; never
    // invent progress (Fase 14: honest progress).
    m_pb->setRange(0, 0);
    m_status = new QLabel(this);
    l->addWidget(m_status);
}

ModelDownloadWidget::~ModelDownloadWidget()
{
    // The worker dereferences this/m_pb/m_tb/m_status/m_engine for the whole
    // download. Killing the script is not enough: without waiting, closing
    // the settings dialog during a download freed the widget under the
    // still-running thread (UAF). The worker only posts queued calls back
    // to the GUI, so waiting here cannot deadlock.
    Q_EMIT abortScript();
    m_downloadJob.waitForFinished();
}

void ModelDownloadWidget::startDownload()
{
    if (m_running) {
        return; // one download per widget; a second click must not spawn a second process
    }
    m_running = true;
    m_cancelRequested = false;
    m_downloadProgress = -1;
    {
        QMutexLocker locker(&m_logMutex);
        m_logTail.clear();
    }
    m_tb->setEnabled(true);
    m_tb->setIcon(QIcon::fromTheme(QStringLiteral("dialog-close")));
    m_pb->setRange(0, 0);
    m_pb->setVisible(true);
    m_status->setText(i18n("Downloading…"));
    m_downloadJob = QtConcurrent::run(&ModelDownloadWidget::processDownload, this);
}

void ModelDownloadWidget::processDownload()
{
    // Local copy: prepending into m_args mutated shared state from the
    // worker and accumulated a duplicate script path on every restart.
    QStringList args = m_args;
    args.prepend(m_scriptPath);
    QProcess scriptJob;

    connect(this, &ModelDownloadWidget::abortScript, &scriptJob, &QProcess::kill, Qt::DirectConnection);
    scriptJob.setProcessChannelMode(QProcess::MergedChannels);
    QMetaObject::Connection readConnection = connect(&scriptJob, &QProcess::readyReadStandardOutput, this, [this, &scriptJob]() {
        if (scriptJob.state() == QProcess::NotRunning) {
            return;
        }
        const QString processData = QString::fromUtf8(scriptJob.readAllStandardOutput());
        {
            QMutexLocker locker(&m_logMutex);
            m_logTail = QString(m_logTail + processData).right(4000);
        }
        Q_EMIT installFeedback(processData);
        // tqdm/HF lines look like "model.safetensors:  45%|####  | 1.2G/2.7G":
        // take the last valid "<n>%" in the chunk, clamp to 0..100 and
        // never move backwards (a new file restarting at 0% must not make
        // the bar jump back and look broken).
        int progress = -1;
        for (int ix = processData.indexOf(QLatin1Char('%')); ix >= 0; ix = processData.indexOf(QLatin1Char('%'), ix + 1)) {
            const QString before = processData.left(ix);
            bool ok = false;
            const int value = before.section(QLatin1Char(' '), -1).section(QLatin1Char('\t'), -1).section(QLatin1Char(':'), -1).simplified().toInt(&ok);
            if (ok) {
                progress = qBound(0, value, 100);
            }
        }
        if (progress > m_downloadProgress) {
            if (m_downloadProgress == -1) {
                QMetaObject::invokeMethod(m_pb, "setRange", Q_ARG(int, 0), Q_ARG(int, 100));
            }
            m_downloadProgress = progress;
            QMetaObject::invokeMethod(m_pb, "setValue", Q_ARG(int, m_downloadProgress));
            QMetaObject::invokeMethod(m_status, "setText", Q_ARG(QString, i18n("Downloading… %1%", m_downloadProgress)));
        }
    });
    scriptJob.start(m_engine->venvPythonExecs().python, args);
    // Don't timeout
    scriptJob.waitForFinished(-1);
    // Disconnect read
    QObject::disconnect(readConnection);
    QMetaObject::invokeMethod(m_pb, "setVisible", Q_ARG(bool, false));
    QMetaObject::invokeMethod(m_tb, "setEnabled", Q_ARG(bool, false));
    m_running = false;
    if (scriptJob.exitStatus() != QProcess::NormalExit || scriptJob.exitCode() != 0) {
        // readAllStandardOutput() here was usually empty (readyRead already
        // consumed it), so failures reported no reason at all. Use the tail.
        QString errorMessage;
        {
            QMutexLocker locker(&m_logMutex);
            errorMessage = m_logTail;
        }
        if (m_cancelRequested) {
            QMetaObject::invokeMethod(m_status, "setText", Q_ARG(QString, i18n("Download cancelled")));
            Q_EMIT installFeedback(i18n("Model download cancelled. Partial data may remain in the model cache; starting again resumes/reuses it where the downloader supports it."));
        } else {
            QMetaObject::invokeMethod(m_status, "setText", Q_ARG(QString, i18n("Download failed — see log")));
            Q_EMIT installFeedback(i18n("Error downloading model:\n %1\n%2\nCheck your internet connection and free disk space, then try again.", m_scriptPath, errorMessage));
        }
        Q_EMIT jobDone(false);
        return;
    }
    QMetaObject::invokeMethod(m_status, "setText", Q_ARG(QString, i18n("Download complete")));
    QMetaObject::invokeMethod(this, "jobSuccess");
    Q_EMIT jobDone(true);
}

void ModelDownloadWidget::jobSuccess()
{
    m_tb->setIcon(QIcon::fromTheme(QStringLiteral("dialog-ok-apply")));
}
