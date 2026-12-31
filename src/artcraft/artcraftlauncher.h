// SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
#pragma once
#include "artcraftdiscovery.h"
#include <QDateTime>
#include <QDir>
#include <QSet>
#include <QFileInfo>
#include <KLocalizedString>
#include <QFileSystemWatcher>
#include <QHash>
#include <QObject>
#include <QProcess>
#include <QTimer>
// Phase 26: launch an ArtCraft app from inside MCPLive with the bin/timeline
// file already open; watch the file so edits return to the project
// automatically (same round-trip pattern as GlaxnimateLauncher).
//
// Watch robustness (A02): the parent directory is watched alongside the
// file, so delete/recreate and atomic-save (write temp + rename over, which
// drops the file watch) keep working; edits are debounced and only reported
// once size+mtime are stable across two checks, so rapid edits coalesce
// into one fileEdited with the final content and a large file still being
// written in chunks is not reported half-written. Deletion reports
// fileRemoved instead of fileEdited. Fingerprint is stat-only (size+mtime),
// never a content read, so large files cost O(1) per check.
class ArtCraftLauncher : public QObject {
    Q_OBJECT
public:
    explicit ArtCraftLauncher(QObject *parent = nullptr) : QObject(parent) {
        connect(&m_watcher, &QFileSystemWatcher::fileChanged, this,
                [this](const QString &p) { scheduleCheck(p); });
        connect(&m_watcher, &QFileSystemWatcher::directoryChanged, this,
                [this](const QString &dir) {
                    for (auto it = m_state.constBegin(); it != m_state.constEnd(); ++it)
                        if (QFileInfo(it.key()).absolutePath() == dir) scheduleCheck(it.key());
                });
    }
    // Quiet period before an edit is reported; the stability re-check adds
    // one more period. Default 250 ms (<= ~500 ms round-trip latency).
    void setDebounceMs(int ms) { m_debounceMs = qMax(0, ms); }
    int debounceMs() const { return m_debounceMs; }
    // Returns error string, empty on success. Picks app by extension when id empty.
    // An explicit unknown id is an error, never a silent fallback to another app.
    QString openFile(const QString &path, const QString &appId = {}) {
        // Resolve by value: artCraftCatalog() returns a temporary, so keeping
        // a pointer into it (the old code) dangles after the loop.
        bool found = false;
        ArtCraftApp app;
        if (!appId.isEmpty()) {
            for (const auto &a : artCraftCatalog())
                if (a.id == appId) { app = a; found = true; }
            if (!found) { QStringList ids; for (const auto &a : artCraftCatalog()) ids << a.id; return i18n("Unknown ArtCraft app '%1'. Use one of: %2 (or leave empty to pick by extension).").arg(appId, ids.join(QStringLiteral(", "))); }
        } else if (const ArtCraftApp *byExt = artCraftAppForExtension(QFileInfo(path).suffix())) {
            app = *byExt;
            found = true;
        }
        if (!found) return i18n("No ArtCraft app handles '.%1' files (%2). Convert/export to a supported format, or choose an app explicitly.").arg(QFileInfo(path).suffix(), path);
        const QString abs = QFileInfo(path).absoluteFilePath();
        if (!QFileInfo::exists(abs)) return i18n("Cannot open %1: the file does not exist. Check the path, or re-export the clip from the bin and retry.").arg(abs);
        const QString cli = findArtCraftCli(app);
        const QString gui = findArtCraftGui(app); // A23 .exe/.app aware
        const QString program = !gui.isEmpty() ? gui : cli;
        if (program.isEmpty()) return i18n("%1 is not installed: neither '%2' nor '%3' was found. Install via the ArtCraft Launcher, or set ART_CRAFT_CLI to the folder containing %3, then retry.").arg(app.name, app.id, app.cli);
        // Detached on purpose (external editor must outlive us): this only
        // proves the process started. An app that exits immediately with an
        // error is not detected here; that needs child-process tracking.
        // Watch BEFORE launching: a fast app can save before startDetached
        // returns, and a baseline taken after that save would swallow the
        // edit. On launch failure the watch is rolled back.
        watchFile(abs);
        // No shell anywhere: program + one absolute-path argument, so a
        // filename with spaces/metacharacters/leading dash can be
        // neither shell syntax nor an option flag (A11). Scrubbed env.
        QProcess proc;
        proc.setProgram(program);
        proc.setArguments({abs});
        proc.setProcessEnvironment(artCraftChildEnvironment());
        if (!proc.startDetached()) {
            unwatchFile(abs);
            return i18n("Failed to launch %1 (%2): check it exists and is executable (chmod +x), or reinstall via the ArtCraft Launcher, then retry.").arg(app.name, program);
        }
        return {};
    }
Q_SIGNALS:
    void fileEdited(const QString &path);
    void fileRemoved(const QString &path);
private:
    struct State {
        qint64 size = -1;
        QDateTime mtime;
        bool exists = false;
        bool pending = false; // a changed fingerprint awaiting stability check
        qint64 pendingSize = -1;
        QDateTime pendingMtime;
        QTimer *timer = nullptr;
    };
    void watchFile(const QString &abs) {
        State &st = m_state[abs];
        const QFileInfo info(abs);
        st.size = info.size();
        st.mtime = info.lastModified();
        st.exists = info.exists();
        st.pending = false;
        if (!st.timer) {
            st.timer = new QTimer(this);
            st.timer->setSingleShot(true);
            connect(st.timer, &QTimer::timeout, this, [this, abs] { check(abs); });
        }
        // Directory watch is what survives delete/recreate and atomic-save.
        const QString dir = info.absolutePath();
        if (!m_watcher.directories().contains(dir)) m_watcher.addPath(dir);
        if (st.exists && !m_watcher.files().contains(abs)) m_watcher.addPath(abs);
    }
    void unwatchFile(const QString &abs) {
        auto it = m_state.find(abs);
        if (it == m_state.end()) return;
        if (it->timer) it->timer->stop();
        m_state.erase(it);
        if (m_watcher.files().contains(abs)) m_watcher.removePath(abs);
        const QString dir = QFileInfo(abs).absolutePath();
        bool dirStillUsed = false;
        for (auto i = m_state.constBegin(); i != m_state.constEnd(); ++i)
            dirStillUsed |= QFileInfo(i.key()).absolutePath() == dir;
        if (!dirStillUsed && m_watcher.directories().contains(dir)) m_watcher.removePath(dir);
    }
    void scheduleCheck(const QString &path) {
        auto it = m_state.find(QFileInfo(path).absoluteFilePath());
        if (it == m_state.end() || !it->timer) return;
        it->timer->start(m_debounceMs); // restart: coalesce rapid edits
    }
    void check(const QString &abs) {
        auto it = m_state.find(abs);
        if (it == m_state.end()) return;
        State &st = it.value();
        const QFileInfo info(abs);
        if (!info.exists()) {
            st.pending = false;
            if (st.exists) {
                st.exists = false;
                Q_EMIT fileRemoved(abs);
            }
            return; // directory watch stays: recreate will be seen
        }
        // Re-arm the file watch atomic-save/delete dropped.
        if (!m_watcher.files().contains(abs)) m_watcher.addPath(abs);
        const bool wasGone = !st.exists;
        const bool changed = wasGone || info.size() != st.size || info.lastModified() != st.mtime;
        if (!changed) { st.pending = false; return; }
        if (!st.pending || st.pendingSize != info.size() || st.pendingMtime != info.lastModified()) {
            // First sight of this fingerprint: wait one more quiet period
            // and only report if it is still identical (writer finished).
            st.pending = true;
            st.pendingSize = info.size();
            st.pendingMtime = info.lastModified();
            st.timer->start(m_debounceMs);
            return;
        }
        st.pending = false;
        st.exists = true;
        st.size = info.size();
        st.mtime = info.lastModified();
        Q_EMIT fileEdited(abs);
    }
    QFileSystemWatcher m_watcher;
    QHash<QString, State> m_state;
    int m_debounceMs = 250;
};
