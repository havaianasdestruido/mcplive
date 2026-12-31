/*
    SPDX-FileCopyrightText: 2026 mcplive contributors

    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include "scripts/scriptrunner.h"

#include <QDialog>
#include <QJsonObject>
#include <QString>
#include <QVector>

#include <functional>

class QCloseEvent;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QProgressBar;
class QPushButton;
class QScrollArea;
class QSplitter;
class QTextBrowser;
class QTreeWidget;
class QTreeWidgetItem;
class QWidget;

/**
 * @class ScriptsDialog
 * @brief GUI for the Python scripts that live inside the editor (Fase 18).
 *
 * Three panes, one window:
 *  - left: every script the ScriptRunner discovered, grouped by the
 *    manifest's optional "category", with a search filter. Manifests the
 *    runner rejected are not hidden: their discovery errors are printed
 *    in the log so a broken user script teaches its own fix.
 *  - right, top: the selected script's documentation (description,
 *    "documentation"/README.md, examples, declared permissions) and a
 *    parameter form generated from the manifest schema — one editor per
 *    declared type (boolean/integer/number/string/enum/file/directory),
 *    honouring min/max, required, defaults and the optional UI hints
 *    "step"/"unit". Localized manifest strings ({"pt-BR": …, "en": …})
 *    are resolved against the current locale, plain strings pass through.
 *  - right, bottom: live log (stdout/stderr/progress/traceback from the
 *    runner), progress bar and the Run/Cancel/Apply actions.
 *
 * Running never mutates the timeline by itself: the script runs in the
 * runner's child python3 process and is expected to answer with a plan
 * in its MCPLIVE_RESULT payload ({"applied": false, …}). Applying that
 * plan is a separate, explicit step: the dialog wraps the caller's
 * ApplyFunction in ONE named QUndoStack macro on the document undo
 * stack — the same contract Mcp::runMutation gives MCP tools — so the
 * whole script lands as a single undo step the user can Ctrl+Z, and an
 * applier that reports failure after partially mutating is rolled back
 * with one undo(). Contract for the applier: every mutation must go
 * through the undo stack (Core::pushUndo / model Fun lambdas); changes
 * made outside it cannot be rolled back.
 *
 * Until integration registers an ApplyFunction (setApplyFunction), the
 * Apply button stays disabled and the log says why — the dialog never
 * pretends a plan was applied when nothing applied it.
 *
 * The dialog owns its ScriptRunner. It is meant to be shown non-modal
 * from the main window; closing it while a script runs cancels the run
 * (a plan is cheap to recompute, a half-applied one is not a state this
 * dialog ever creates). Last-used parameters per script, window
 * geometry and splitter positions persist in KSharedConfig
 * ("ScriptsDialog" group).
 */
class ScriptsDialog : public QDialog
{
    Q_OBJECT

public:
    /**
     * Apply a finished script's result plan to the document. Called
     * inside one named undo macro; return false (and fill @p error) to
     * have the macro rolled back. Must mutate only via the undo stack.
     */
    using ApplyFunction =
        std::function<bool(const ScriptRunnerNS::ScriptManifest &manifest, const QJsonObject &params, const QJsonObject &result, QString *error)>;
    /** Extra context forwarded to the script's stdin (project, selection…). */
    using ContextFunction = std::function<QJsonObject(const ScriptRunnerNS::ScriptManifest &manifest)>;

    explicit ScriptsDialog(QWidget *parent = nullptr);
    ~ScriptsDialog() override;

    void setApplyFunction(ApplyFunction applyFunction);
    void setContextFunction(ContextFunction contextFunction);

    /** Re-scan the runner's search paths and rebuild the list. */
    void refresh();
    /** Select a script by id if it was discovered; no-op otherwise. */
    void selectScript(const QString &scriptId);

    ScriptRunner *runner() const { return m_runner; }

Q_SIGNALS:
    void scriptFinished(const QString &scriptId, bool success);
    void applied(const QString &scriptId);

protected:
    void closeEvent(QCloseEvent *event) override;

private Q_SLOTS:
    void slotSelectionChanged();
    void slotFilterChanged(const QString &text);
    void slotRun();
    void slotCancel();
    void slotApply();
    void slotResetDefaults();
    void slotOpenUserScriptsFolder();
    void slotOutputLine(const QString &runId, bool isStderr, const QString &line);
    void slotProgress(const QString &runId, int percent, const QString &message);
    void slotFinished(const QString &runId, const ScriptRunnerNS::ScriptRunResult &result);

private:
    struct ParamEditor
    {
        QString name;
        QString type;
        bool required = false;
        QWidget *editor = nullptr;
        std::function<QJsonValue()> read;
        std::function<void(const QJsonValue &)> write;
    };

    void buildUi();
    void rebuildList();
    void showScript(const ScriptRunnerNS::ScriptManifest *manifest);
    void rebuildParamForm(const ScriptRunnerNS::ScriptManifest &manifest, const QJsonObject &rawManifest);
    QWidget *createParamEditor(const ScriptRunnerNS::ScriptParameter &param, const QJsonObject &rawParam, ParamEditor *out);
    QJsonObject collectParams(QStringList *errors) const;
    void restoreSavedParams(const QString &scriptId);
    void saveParams(const QString &scriptId, const QJsonObject &params) const;
    void updateButtons();
    void setRunningUi(bool running);
    void appendLog(const QString &line);
    void appendLogLines(const QString &prefix, const QString &text);
    QString displayName(const ScriptRunnerNS::ScriptManifest &manifest) const;
    QJsonObject rawManifest(const ScriptRunnerNS::ScriptManifest &manifest) const;
    void saveSettings();
    void restoreSettings();

    ScriptRunner *m_runner = nullptr;
    ApplyFunction m_applyFunction;
    ContextFunction m_contextFunction;

    QLineEdit *m_searchEdit = nullptr;
    QTreeWidget *m_tree = nullptr;
    QLabel *m_titleLabel = nullptr;
    QLabel *m_metaLabel = nullptr;
    QTextBrowser *m_docsBrowser = nullptr;
    QScrollArea *m_paramsScroll = nullptr;
    QPlainTextEdit *m_logEdit = nullptr;
    QProgressBar *m_progressBar = nullptr;
    QLabel *m_statusLabel = nullptr;
    QPushButton *m_refreshButton = nullptr;
    QPushButton *m_runButton = nullptr;
    QPushButton *m_cancelButton = nullptr;
    QPushButton *m_applyButton = nullptr;
    QPushButton *m_resetButton = nullptr;
    QSplitter *m_mainSplitter = nullptr;
    QSplitter *m_rightSplitter = nullptr;

    QVector<ParamEditor> m_paramEditors;
    QString m_currentScriptId;
    QString m_activeRunId;
    QJsonObject m_lastParams;
    QJsonObject m_lastResult;
    bool m_lastResultApplicable = false;
};
