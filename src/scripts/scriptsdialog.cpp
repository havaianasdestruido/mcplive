/*
    SPDX-FileCopyrightText: 2026 mcplive contributors

    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "scriptsdialog.h"

#include "core.h"
#include "doc/docundostack.hpp"

#include <KConfigGroup>
#include <KLocalizedString>
#include <KMessageBox>
#include <KSharedConfig>
#include <KWindowConfig>

#include <QCheckBox>
#include <QCloseEvent>
#include <QComboBox>
#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QDoubleSpinBox>
#include <QFile>
#include <QFileDialog>
#include <QFontDatabase>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QMap>
#include <QLineEdit>
#include <QLocale>
#include <QPlainTextEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QScrollArea>
#include <QSpinBox>
#include <QSplitter>
#include <QTextBrowser>
#include <QTreeWidget>
#include <QUrl>
#include <QVBoxLayout>
#include <QWidget>
#include <QWindow>

#include <algorithm>
#include <cmath>
#include <limits>
#include <memory>

namespace
{

constexpr int kMaxLogBlocks = 5000;
constexpr int kMaxResultLogChars = 8000;
constexpr qint64 kMaxReadmeBytes = 64 * 1024;

/**
 * Manifest text fields come in two shapes in the wild: a plain string
 * (the runner schema) and a localized object ({"pt-BR": …, "en": …},
 * used by the bundled library manifests). Accept both everywhere the
 * dialog displays text, preferring the current locale, then English,
 * then whatever translation exists.
 */
QString localizedText(const QJsonValue &value, const QString &fallback = QString())
{
    if (value.isString()) {
        return value.toString();
    }
    if (value.isObject()) {
        const QJsonObject obj = value.toObject();
        const QString locale = QLocale().name().replace(QLatin1Char('_'), QLatin1Char('-')); // pt-BR
        const QString language = locale.section(QLatin1Char('-'), 0, 0);                      // pt
        for (const QString &key : {locale, language, QStringLiteral("en")}) {
            const QString text = obj.value(key).toString();
            if (!text.isEmpty()) {
                return text;
            }
        }
        for (auto it = obj.constBegin(); it != obj.constEnd(); ++it) {
            const QString text = it.value().toString();
            if (!text.isEmpty()) {
                return text;
            }
        }
    }
    return fallback;
}

/** Raw parameter object matching @p name in a raw manifest, or empty. */
QJsonObject rawParameter(const QJsonObject &rawManifest, const QString &name)
{
    const QJsonArray params = rawManifest.value(QStringLiteral("parameters")).toArray();
    for (const QJsonValue &value : params) {
        const QJsonObject obj = value.toObject();
        if (obj.value(QStringLiteral("name")).toString() == name) {
            return obj;
        }
    }
    return {};
}

/** Decimals a double spin box needs so @p step stays representable. */
int decimalsForStep(double step)
{
    if (!(step > 0) || step >= 1) {
        return step >= 1 ? 0 : 2;
    }
    int decimals = 0;
    double scaled = step;
    while (decimals < 6 && std::abs(scaled - std::round(scaled)) > 1e-9) {
        scaled *= 10;
        ++decimals;
    }
    return std::max(decimals, 2);
}

} // namespace

ScriptsDialog::ScriptsDialog(QWidget *parent)
    : QDialog(parent)
    , m_runner(new ScriptRunner(this))
{
    setWindowTitle(i18n("Python Scripts"));
    setModal(false);
    buildUi();

    connect(m_runner, &ScriptRunner::outputLine, this, &ScriptsDialog::slotOutputLine);
    connect(m_runner, &ScriptRunner::progress, this, &ScriptsDialog::slotProgress);
    connect(m_runner, &ScriptRunner::finished, this, &ScriptsDialog::slotFinished);

    restoreSettings();
    refresh();
}

ScriptsDialog::~ScriptsDialog() = default;

void ScriptsDialog::setApplyFunction(ApplyFunction applyFunction)
{
    m_applyFunction = std::move(applyFunction);
    updateButtons();
}

void ScriptsDialog::setContextFunction(ContextFunction contextFunction)
{
    m_contextFunction = std::move(contextFunction);
}

void ScriptsDialog::buildUi()
{
    auto *mainLayout = new QVBoxLayout(this);
    m_mainSplitter = new QSplitter(Qt::Horizontal, this);

    // --- Left: search + grouped script list -------------------------------
    auto *leftWidget = new QWidget(m_mainSplitter);
    auto *leftLayout = new QVBoxLayout(leftWidget);
    leftLayout->setContentsMargins(0, 0, 0, 0);
    m_searchEdit = new QLineEdit(leftWidget);
    m_searchEdit->setPlaceholderText(i18n("Search scripts…"));
    m_searchEdit->setClearButtonEnabled(true);
    m_tree = new QTreeWidget(leftWidget);
    m_tree->setHeaderHidden(true);
    m_tree->setRootIsDecorated(true);
    m_tree->setUniformRowHeights(true);
    auto *leftButtons = new QHBoxLayout;
    m_refreshButton = new QPushButton(QIcon::fromTheme(QStringLiteral("view-refresh")), i18n("Refresh"), leftWidget);
    auto *folderButton = new QPushButton(QIcon::fromTheme(QStringLiteral("folder-open")), i18n("My Scripts Folder"), leftWidget);
    folderButton->setToolTip(i18n("Open the folder where your own scripts live:\n%1", ScriptRunner::userScriptsDirectory()));
    leftButtons->addWidget(m_refreshButton);
    leftButtons->addWidget(folderButton);
    leftLayout->addWidget(m_searchEdit);
    leftLayout->addWidget(m_tree, 1);
    leftLayout->addLayout(leftButtons);

    // --- Right: docs + params over log ------------------------------------
    auto *rightWidget = new QWidget(m_mainSplitter);
    auto *rightLayout = new QVBoxLayout(rightWidget);
    rightLayout->setContentsMargins(0, 0, 0, 0);
    m_rightSplitter = new QSplitter(Qt::Vertical, rightWidget);

    auto *topWidget = new QWidget(m_rightSplitter);
    auto *topLayout = new QVBoxLayout(topWidget);
    topLayout->setContentsMargins(0, 0, 0, 0);
    m_titleLabel = new QLabel(topWidget);
    QFont titleFont = m_titleLabel->font();
    titleFont.setBold(true);
    titleFont.setPointSizeF(titleFont.pointSizeF() * 1.2);
    m_titleLabel->setFont(titleFont);
    m_titleLabel->setWordWrap(true);
    m_metaLabel = new QLabel(topWidget);
    m_metaLabel->setWordWrap(true);
    m_metaLabel->setEnabled(false); // muted, theme-aware
    m_docsBrowser = new QTextBrowser(topWidget);
    m_docsBrowser->setOpenExternalLinks(true);
    m_paramsScroll = new QScrollArea(topWidget);
    m_paramsScroll->setWidgetResizable(true);
    m_paramsScroll->setFrameShape(QFrame::NoFrame);
    topLayout->addWidget(m_titleLabel);
    topLayout->addWidget(m_metaLabel);
    topLayout->addWidget(m_docsBrowser, 1);
    topLayout->addWidget(m_paramsScroll, 1);

    auto *bottomWidget = new QWidget(m_rightSplitter);
    auto *bottomLayout = new QVBoxLayout(bottomWidget);
    bottomLayout->setContentsMargins(0, 0, 0, 0);
    m_logEdit = new QPlainTextEdit(bottomWidget);
    m_logEdit->setReadOnly(true);
    m_logEdit->setMaximumBlockCount(kMaxLogBlocks);
    m_logEdit->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    m_logEdit->setPlaceholderText(i18n("Script output, progress and errors appear here."));
    m_progressBar = new QProgressBar(bottomWidget);
    m_progressBar->setRange(0, 100);
    m_progressBar->setValue(0);
    m_progressBar->setVisible(false);
    m_statusLabel = new QLabel(bottomWidget);
    m_statusLabel->setWordWrap(true);
    bottomLayout->addWidget(m_logEdit, 1);
    bottomLayout->addWidget(m_progressBar);
    bottomLayout->addWidget(m_statusLabel);

    m_rightSplitter->addWidget(topWidget);
    m_rightSplitter->addWidget(bottomWidget);
    m_rightSplitter->setStretchFactor(0, 3);
    m_rightSplitter->setStretchFactor(1, 2);
    rightLayout->addWidget(m_rightSplitter);

    m_mainSplitter->addWidget(leftWidget);
    m_mainSplitter->addWidget(rightWidget);
    m_mainSplitter->setStretchFactor(0, 1);
    m_mainSplitter->setStretchFactor(1, 2);
    mainLayout->addWidget(m_mainSplitter, 1);

    // --- Action row ---------------------------------------------------------
    auto *buttonLayout = new QHBoxLayout;
    m_runButton = new QPushButton(QIcon::fromTheme(QStringLiteral("media-playback-start")), i18n("Run"), this);
    m_runButton->setToolTip(i18n("Run the script and show its result plan. Nothing on the timeline changes yet."));
    m_cancelButton = new QPushButton(QIcon::fromTheme(QStringLiteral("process-stop")), i18n("Cancel Run"), this);
    m_applyButton = new QPushButton(QIcon::fromTheme(QStringLiteral("dialog-ok-apply")), i18n("Apply Result"), this);
    m_applyButton->setToolTip(i18n("Apply the last result plan to the timeline as a single undo step (Ctrl+Z undoes it)."));
    m_resetButton = new QPushButton(i18n("Reset Parameters"), this);
    auto *closeButton = new QPushButton(QIcon::fromTheme(QStringLiteral("window-close")), i18n("Close"), this);
    buttonLayout->addWidget(m_runButton);
    buttonLayout->addWidget(m_cancelButton);
    buttonLayout->addWidget(m_applyButton);
    buttonLayout->addWidget(m_resetButton);
    buttonLayout->addStretch(1);
    buttonLayout->addWidget(closeButton);
    mainLayout->addLayout(buttonLayout);

    connect(m_searchEdit, &QLineEdit::textChanged, this, &ScriptsDialog::slotFilterChanged);
    connect(m_tree, &QTreeWidget::currentItemChanged, this, &ScriptsDialog::slotSelectionChanged);
    connect(m_tree, &QTreeWidget::itemDoubleClicked, this, [this](QTreeWidgetItem *item, int) {
        if (item && !item->data(0, Qt::UserRole).toString().isEmpty() && m_runButton->isEnabled()) {
            slotRun();
        }
    });
    connect(m_refreshButton, &QPushButton::clicked, this, &ScriptsDialog::refresh);
    connect(folderButton, &QPushButton::clicked, this, &ScriptsDialog::slotOpenUserScriptsFolder);
    connect(m_runButton, &QPushButton::clicked, this, &ScriptsDialog::slotRun);
    connect(m_cancelButton, &QPushButton::clicked, this, &ScriptsDialog::slotCancel);
    connect(m_applyButton, &QPushButton::clicked, this, &ScriptsDialog::slotApply);
    connect(m_resetButton, &QPushButton::clicked, this, &ScriptsDialog::slotResetDefaults);
    connect(closeButton, &QPushButton::clicked, this, &QDialog::close);

    resize(980, 680);
    updateButtons();
}

QJsonObject ScriptsDialog::rawManifest(const ScriptRunnerNS::ScriptManifest &manifest) const
{
    // The runner struct carries the validated core schema; the raw file
    // additionally holds UI-only hints (category, step, unit, examples,
    // localized strings). Re-reading it is cheap and keeps the runner
    // schema the single source of truth for what may run.
    QFile file(manifest.manifestPath);
    if (!file.open(QIODevice::ReadOnly)) {
        return {};
    }
    return QJsonDocument::fromJson(file.readAll()).object();
}

QString ScriptsDialog::displayName(const ScriptRunnerNS::ScriptManifest &manifest) const
{
    const QString localized = localizedText(rawManifest(manifest).value(QStringLiteral("name")));
    return localized.isEmpty() ? manifest.name : localized;
}

void ScriptsDialog::refresh()
{
    if (!m_activeRunId.isEmpty()) {
        return; // never reshuffle the list under a running script
    }
    const QString previouslySelected = m_currentScriptId;
    const int count = m_runner->discover();
    rebuildList();

    for (const ScriptRunnerNS::ScriptDiscoveryError &error : m_runner->discoveryErrors()) {
        appendLog(i18n("Ignored manifest %1: %2", error.path, error.message));
    }
    if (count == 0) {
        m_statusLabel->setText(
            i18n("No scripts found. Put your own in %1 (one folder per script, with a manifest.json) or check the log.", ScriptRunner::userScriptsDirectory()));
    } else {
        m_statusLabel->setText(i18np("%1 script available.", "%1 scripts available.", count));
    }
    if (!previouslySelected.isEmpty() && m_runner->script(previouslySelected)) {
        selectScript(previouslySelected);
    } else if (!previouslySelected.isEmpty()) {
        showScript(nullptr); // last-used script vanished; don't keep a ghost selection
    }
    if (m_currentScriptId.isEmpty() && count > 0) {
        // Preselect the first script so the form is never a dead end.
        for (int i = 0; i < m_tree->topLevelItemCount(); ++i) {
            QTreeWidgetItem *category = m_tree->topLevelItem(i);
            if (category->childCount() > 0) {
                m_tree->setCurrentItem(category->child(0));
                break;
            }
        }
    }
    slotFilterChanged(m_searchEdit->text());
    updateButtons();
}

void ScriptsDialog::rebuildList()
{
    m_tree->clear();
    QMap<QString, QTreeWidgetItem *> categories;
    for (const ScriptRunnerNS::ScriptManifest &manifest : m_runner->scripts()) {
        const QJsonObject raw = rawManifest(manifest);
        QString category = localizedText(raw.value(QStringLiteral("category")));
        if (category.isEmpty()) {
            category = i18n("General");
        }
        QTreeWidgetItem *categoryItem = categories.value(category, nullptr);
        if (!categoryItem) {
            categoryItem = new QTreeWidgetItem(m_tree, {category});
            categoryItem->setFlags(categoryItem->flags() & ~Qt::ItemIsSelectable);
            categories.insert(category, categoryItem);
        }
        const QString name = displayName(manifest);
        auto *item = new QTreeWidgetItem(categoryItem, {name});
        item->setData(0, Qt::UserRole, manifest.id);
        const QString description = localizedText(raw.value(QStringLiteral("description")), manifest.description);
        item->setToolTip(0, description.isEmpty() ? manifest.id : QStringLiteral("%1\n%2").arg(manifest.id, description));
        // Search haystack: name, id, category and description.
        item->setData(0, Qt::UserRole + 1, QStringLiteral("%1 %2 %3 %4").arg(name, manifest.id, category, description).toLower());
    }
    m_tree->expandAll();
    if (m_runner->scripts().isEmpty()) {
        auto *item = new QTreeWidgetItem(m_tree, {i18n("(no scripts found)")});
        item->setFlags(item->flags() & ~Qt::ItemIsSelectable);
        item->setDisabled(true);
    }
}

void ScriptsDialog::selectScript(const QString &scriptId)
{
    for (int i = 0; i < m_tree->topLevelItemCount(); ++i) {
        QTreeWidgetItem *category = m_tree->topLevelItem(i);
        for (int j = 0; j < category->childCount(); ++j) {
            QTreeWidgetItem *item = category->child(j);
            if (item->data(0, Qt::UserRole).toString() == scriptId) {
                m_tree->setCurrentItem(item);
                return;
            }
        }
    }
}

void ScriptsDialog::slotFilterChanged(const QString &text)
{
    const QString needle = text.trimmed().toLower();
    for (int i = 0; i < m_tree->topLevelItemCount(); ++i) {
        QTreeWidgetItem *category = m_tree->topLevelItem(i);
        bool anyVisible = false;
        for (int j = 0; j < category->childCount(); ++j) {
            QTreeWidgetItem *item = category->child(j);
            const bool visible = needle.isEmpty() || item->data(0, Qt::UserRole + 1).toString().contains(needle);
            item->setHidden(!visible);
            anyVisible = anyVisible || visible;
        }
        category->setHidden(!anyVisible && category->childCount() > 0);
        if (anyVisible) {
            category->setExpanded(true);
        }
    }
}

void ScriptsDialog::slotSelectionChanged()
{
    QTreeWidgetItem *item = m_tree->currentItem();
    const QString id = item ? item->data(0, Qt::UserRole).toString() : QString();
    showScript(id.isEmpty() ? nullptr : m_runner->script(id));
}

void ScriptsDialog::showScript(const ScriptRunnerNS::ScriptManifest *manifest)
{
    m_currentScriptId = manifest ? manifest->id : QString();
    m_lastResult = {};
    m_lastParams = {};
    m_lastResultApplicable = false;
    if (!manifest) {
        m_titleLabel->setText(i18n("Python Scripts"));
        m_metaLabel->clear();
        m_docsBrowser->setMarkdown(
            i18n("Select a script on the left. Scripts run inside the editor, show a result plan first, and only change the timeline when you press **Apply Result** — as a single undo step."));
        m_paramEditors.clear();
        m_paramsScroll->setWidget(new QWidget(m_paramsScroll));
        updateButtons();
        return;
    }

    const QJsonObject raw = rawManifest(*manifest);
    m_titleLabel->setText(displayName(*manifest));

    QStringList meta;
    meta << manifest->id;
    if (!manifest->version.isEmpty()) {
        meta << i18n("version %1", manifest->version);
    }
    if (!manifest->author.isEmpty()) {
        meta << manifest->author;
    }
    meta << (manifest->permissions.isEmpty() ? i18n("no declared permissions") : i18n("permissions: %1", manifest->permissions.join(QStringLiteral(", "))));
    m_metaLabel->setText(meta.join(QStringLiteral("  ·  ")));

    QString docs = localizedText(raw.value(QStringLiteral("description")), manifest->description);
    QString documentation = localizedText(raw.value(QStringLiteral("documentation")), manifest->documentation);
    if (documentation.isEmpty()) {
        QFile readme(QDir(manifest->directory).filePath(QStringLiteral("README.md")));
        if (readme.open(QIODevice::ReadOnly)) {
            documentation = QString::fromUtf8(readme.read(kMaxReadmeBytes));
        }
    }
    if (!documentation.isEmpty() && documentation != docs) {
        docs += QStringLiteral("\n\n") + documentation;
    }
    const QJsonArray examples = raw.value(QStringLiteral("examples")).toArray();
    if (!examples.isEmpty()) {
        docs += QStringLiteral("\n\n### ") + i18n("Examples");
        for (const QJsonValue &value : examples) {
            const QJsonObject example = value.toObject();
            const QString title = localizedText(example.value(QStringLiteral("title")));
            const QString command = example.value(QStringLiteral("command")).toString();
            if (!title.isEmpty()) {
                docs += QStringLiteral("\n\n**") + title + QStringLiteral("**");
            }
            if (!command.isEmpty()) {
                docs += QStringLiteral("\n\n`") + command + QStringLiteral("`");
            }
        }
    }
    m_docsBrowser->setMarkdown(docs);

    rebuildParamForm(*manifest, raw);
    restoreSavedParams(manifest->id);
    updateButtons();
}

void ScriptsDialog::rebuildParamForm(const ScriptRunnerNS::ScriptManifest &manifest, const QJsonObject &rawManifestObj)
{
    m_paramEditors.clear(); // editors die with the old form widget below
    auto *formWidget = new QWidget(m_paramsScroll);
    auto *form = new QFormLayout(formWidget);
    form->setFieldGrowthPolicy(QFormLayout::ExpandingFieldsGrow);

    if (manifest.parameters.isEmpty()) {
        form->addRow(new QLabel(i18n("This script has no configurable parameters."), formWidget));
    }
    for (const ScriptRunnerNS::ScriptParameter &param : manifest.parameters) {
        const QJsonObject rawParam = rawParameter(rawManifestObj, param.name);
        ParamEditor editor;
        QWidget *field = createParamEditor(param, rawParam, &editor);
        field->setParent(formWidget);

        QString label = localizedText(rawParam.value(QStringLiteral("label")), param.label);
        if (label.isEmpty()) {
            label = param.name;
        }
        if (param.required) {
            label += QStringLiteral(" *");
        }
        const QString description = localizedText(rawParam.value(QStringLiteral("description")), param.description);
        field->setToolTip(description);

        auto *labelWidget = new QLabel(label, formWidget);
        labelWidget->setToolTip(description);
        if (description.isEmpty()) {
            form->addRow(labelWidget, field);
        } else {
            // Editor with its documentation right under it: parameters are
            // the product here, nobody should need hover to learn them.
            auto *container = new QWidget(formWidget);
            auto *containerLayout = new QVBoxLayout(container);
            containerLayout->setContentsMargins(0, 0, 0, 0);
            containerLayout->setSpacing(2);
            auto *descLabel = new QLabel(description, container);
            descLabel->setWordWrap(true);
            descLabel->setEnabled(false); // muted, theme-aware
            containerLayout->addWidget(field);
            containerLayout->addWidget(descLabel);
            form->addRow(labelWidget, container);
        }
        m_paramEditors.append(editor);
    }
    m_paramsScroll->setWidget(formWidget); // deletes the previous form
}

QWidget *ScriptsDialog::createParamEditor(const ScriptRunnerNS::ScriptParameter &param, const QJsonObject &rawParam, ParamEditor *out)
{
    out->name = param.name;
    out->type = param.type;
    out->required = param.required;
    const QString unit = rawParam.value(QStringLiteral("unit")).toString();
    const QString suffix = unit.isEmpty() ? QString() : QStringLiteral(" ") + unit;

    if (param.type == QLatin1String("boolean")) {
        auto *check = new QCheckBox(this);
        check->setChecked(param.hasDefault && param.defaultValue.toBool(false));
        out->editor = check;
        out->read = [check] { return QJsonValue(check->isChecked()); };
        out->write = [check](const QJsonValue &value) { check->setChecked(value.toBool(false)); };
        return check;
    }
    if (param.type == QLatin1String("integer")) {
        auto *spin = new QSpinBox(this);
        const int low = param.hasMin ? static_cast<int>(std::ceil(param.minValue)) : std::numeric_limits<int>::min();
        const int high = param.hasMax ? static_cast<int>(std::floor(param.maxValue)) : std::numeric_limits<int>::max();
        spin->setRange(low, std::max(low, high));
        const double step = rawParam.value(QStringLiteral("step")).toDouble(1);
        spin->setSingleStep(std::max(1, static_cast<int>(std::round(step))));
        spin->setSuffix(suffix);
        spin->setValue(param.hasDefault ? param.defaultValue.toInt() : std::clamp(0, low, std::max(low, high)));
        out->editor = spin;
        out->read = [spin] { return QJsonValue(spin->value()); };
        out->write = [spin](const QJsonValue &value) { spin->setValue(value.toInt(spin->value())); };
        return spin;
    }
    if (param.type == QLatin1String("number")) {
        auto *spin = new QDoubleSpinBox(this);
        const double low = param.hasMin ? param.minValue : -1e9;
        const double high = param.hasMax ? param.maxValue : 1e9;
        spin->setRange(low, std::max(low, high));
        double step = rawParam.value(QStringLiteral("step")).toDouble(0);
        if (!(step > 0)) {
            step = (param.hasMin && param.hasMax && high > low) ? (high - low) / 100.0 : 0.01;
        }
        spin->setSingleStep(step);
        int decimals = decimalsForStep(step);
        if (param.hasDefault && std::abs(param.defaultValue.toDouble() - std::round(param.defaultValue.toDouble())) > 1e-9) {
            decimals = std::max(decimals, 2);
        }
        spin->setDecimals(decimals);
        spin->setSuffix(suffix);
        spin->setValue(param.hasDefault ? param.defaultValue.toDouble() : std::clamp(0.0, low, std::max(low, high)));
        out->editor = spin;
        out->read = [spin] { return QJsonValue(spin->value()); };
        out->write = [spin](const QJsonValue &value) { spin->setValue(value.toDouble(spin->value())); };
        return spin;
    }
    if (param.type == QLatin1String("enum")) {
        auto *combo = new QComboBox(this);
        combo->addItems(param.choices);
        if (param.hasDefault) {
            const int index = combo->findText(param.defaultValue.toString());
            if (index >= 0) {
                combo->setCurrentIndex(index);
            }
        }
        out->editor = combo;
        out->read = [combo] { return QJsonValue(combo->currentText()); };
        out->write = [combo](const QJsonValue &value) {
            const int index = combo->findText(value.toString());
            if (index >= 0) {
                combo->setCurrentIndex(index);
            }
        };
        return combo;
    }
    // string | file | directory (the runner rejects anything else)
    auto *edit = new QLineEdit(this);
    if (param.maxLength > 0) {
        edit->setMaxLength(param.maxLength);
    }
    if (param.hasDefault) {
        edit->setText(param.defaultValue.toString());
    }
    if (param.required) {
        edit->setPlaceholderText(i18n("Required"));
    }
    out->editor = edit;
    out->read = [edit] { return QJsonValue(edit->text()); };
    out->write = [edit](const QJsonValue &value) { edit->setText(value.toString()); };
    if (param.type == QLatin1String("string")) {
        return edit;
    }
    auto *container = new QWidget(this);
    auto *layout = new QHBoxLayout(container);
    layout->setContentsMargins(0, 0, 0, 0);
    auto *browse = new QPushButton(QIcon::fromTheme(QStringLiteral("document-open")), i18n("Browse…"), container);
    const bool directory = param.type == QLatin1String("directory");
    connect(browse, &QPushButton::clicked, this, [this, edit, directory] {
        const QString start = edit->text().isEmpty() ? QDir::homePath() : edit->text();
        const QString chosen = directory ? QFileDialog::getExistingDirectory(this, i18n("Choose Folder"), start)
                                         : QFileDialog::getOpenFileName(this, i18n("Choose File"), start);
        if (!chosen.isEmpty()) {
            edit->setText(chosen);
        }
    });
    layout->addWidget(edit, 1);
    layout->addWidget(browse);
    return container;
}

QJsonObject ScriptsDialog::collectParams(QStringList *errors) const
{
    QJsonObject params;
    for (const ParamEditor &editor : m_paramEditors) {
        const QJsonValue value = editor.read();
        const bool stringLike = editor.type == QLatin1String("string") || editor.type == QLatin1String("file") || editor.type == QLatin1String("directory");
        if (stringLike && value.toString().trimmed().isEmpty()) {
            if (editor.required) {
                errors->append(i18n("Parameter '%1' is required.", editor.name));
            }
            continue; // omit: runner fills the default, or none
        }
        params.insert(editor.name, value);
    }
    return params;
}

void ScriptsDialog::restoreSavedParams(const QString &scriptId)
{
    KSharedConfig::Ptr config = KSharedConfig::openConfig();
    const KConfigGroup group(config, QStringLiteral("ScriptsDialogParams"));
    const QString saved = group.readEntry(scriptId, QString());
    if (saved.isEmpty()) {
        return;
    }
    const QJsonObject params = QJsonDocument::fromJson(saved.toUtf8()).object();
    for (const ParamEditor &editor : m_paramEditors) {
        if (params.contains(editor.name)) {
            editor.write(params.value(editor.name));
        }
    }
}

void ScriptsDialog::saveParams(const QString &scriptId, const QJsonObject &params) const
{
    KSharedConfig::Ptr config = KSharedConfig::openConfig();
    KConfigGroup group(config, QStringLiteral("ScriptsDialogParams"));
    group.writeEntry(scriptId, QString::fromUtf8(QJsonDocument(params).toJson(QJsonDocument::Compact)));
    config->sync();
}

void ScriptsDialog::slotResetDefaults()
{
    const ScriptRunnerNS::ScriptManifest *manifest = m_currentScriptId.isEmpty() ? nullptr : m_runner->script(m_currentScriptId);
    if (!manifest) {
        return;
    }
    for (const ParamEditor &editor : m_paramEditors) {
        const ScriptRunnerNS::ScriptParameter *param = manifest->parameter(editor.name);
        if (!param) {
            continue;
        }
        if (param->hasDefault) {
            editor.write(param->defaultValue);
        } else if (editor.type == QLatin1String("boolean")) {
            editor.write(QJsonValue(false));
        } else if (editor.type == QLatin1String("enum")) {
            editor.write(QJsonValue(param->choices.value(0)));
        } else if (editor.type == QLatin1String("integer") || editor.type == QLatin1String("number")) {
            editor.write(QJsonValue(param->hasMin ? param->minValue : 0.0));
        } else {
            editor.write(QJsonValue(QString()));
        }
    }
    m_statusLabel->setText(i18n("Parameters reset to the manifest defaults."));
}

void ScriptsDialog::slotRun()
{
    const ScriptRunnerNS::ScriptManifest *manifest = m_currentScriptId.isEmpty() ? nullptr : m_runner->script(m_currentScriptId);
    if (!manifest || !m_activeRunId.isEmpty()) {
        return;
    }
    QStringList errors;
    const QJsonObject params = collectParams(&errors);
    QJsonObject effective;
    QStringList validationErrors;
    if (errors.isEmpty() && !ScriptRunner::validateParams(*manifest, params, &effective, &validationErrors)) {
        errors += validationErrors;
    }
    if (!errors.isEmpty()) {
        for (const QString &error : errors) {
            appendLog(i18n("Cannot run: %1", error));
        }
        m_statusLabel->setText(i18n("Fix the parameters above and run again."));
        return;
    }
    if (!manifest->permissions.isEmpty()) {
        // Declared permissions are the script asking for trust: it runs
        // as a Python process with the user's account, manifest or not.
        const QString text = i18n("'%1' declares these permissions:\n%2\n\nIt will run as a Python process with your user account. Run it?",
                                  displayName(*manifest),
                                  manifest->permissions.join(QStringLiteral("\n")));
        if (KMessageBox::warningContinueCancel(this, text, i18n("Run Script")) != KMessageBox::Continue) {
            return;
        }
    }

    saveParams(manifest->id, params);
    m_lastResult = {};
    m_lastParams = effective;
    m_lastResultApplicable = false;

    ScriptRunner::RunOptions options;
    options.context = m_contextFunction ? m_contextFunction(*manifest) : QJsonObject();
    options.context.insert(QStringLiteral("source"), QStringLiteral("scripts-dialog"));

    appendLog(i18n("Running '%1' (%2)…", displayName(*manifest), manifest->id));
    setRunningUi(true);
    ScriptRunnerNS::ScriptRunResult immediate;
    m_activeRunId = m_runner->run(manifest->id, params, options, &immediate);
    if (m_activeRunId.isEmpty()) {
        // Validation/lookup failure: finished() still arrives queued and
        // slotFinished does the reporting; just keep the UI consistent.
        m_activeRunId = immediate.runId;
    }
    updateButtons();
}

void ScriptsDialog::slotCancel()
{
    if (!m_activeRunId.isEmpty() && m_runner->cancel(m_activeRunId)) {
        appendLog(i18n("Cancelling…"));
        m_cancelButton->setEnabled(false);
    }
}

void ScriptsDialog::slotOutputLine(const QString &runId, bool isStderr, const QString &line)
{
    if (runId != m_activeRunId) {
        return;
    }
    appendLog(isStderr ? QStringLiteral("stderr: ") + line : line);
}

void ScriptsDialog::slotProgress(const QString &runId, int percent, const QString &message)
{
    if (runId != m_activeRunId) {
        return;
    }
    m_progressBar->setVisible(true);
    m_progressBar->setRange(0, 100);
    m_progressBar->setValue(std::clamp(percent, 0, 100));
    if (!message.isEmpty()) {
        m_statusLabel->setText(message);
    }
}

void ScriptsDialog::slotFinished(const QString &runId, const ScriptRunnerNS::ScriptRunResult &result)
{
    if (runId != m_activeRunId && !m_activeRunId.isEmpty()) {
        return;
    }
    m_activeRunId.clear();
    setRunningUi(false);
    m_progressBar->setVisible(false);

    for (const QString &error : result.validationErrors) {
        appendLog(i18n("Invalid parameters: %1", error));
    }
    const QJsonArray warnings = result.result.value(QStringLiteral("warnings")).toArray();
    for (const QJsonValue &warning : warnings) {
        if (warning.isString()) {
            appendLog(i18n("Warning: %1", warning.toString()));
        }
    }
    if (!result.traceback.isEmpty()) {
        appendLog(i18n("Python traceback:"));
        appendLogLines(QString(), result.traceback);
    }

    if (result.succeeded()) {
        m_lastParams = result.effectiveParams;
        m_lastResult = result.result;
        const bool alreadyApplied = result.result.value(QStringLiteral("applied")).toBool(false);
        m_lastResultApplicable = !result.result.isEmpty() && !alreadyApplied;
        appendLog(i18n("Finished in %1 ms.", result.durationMs));
        if (result.result.isEmpty()) {
            appendLog(i18n("The script returned no result plan (MCPLIVE_RESULT), so there is nothing to apply."));
        } else {
            QString pretty = QString::fromUtf8(QJsonDocument(result.result).toJson(QJsonDocument::Indented));
            if (pretty.size() > kMaxResultLogChars) {
                pretty = pretty.left(kMaxResultLogChars) + QStringLiteral("\n…");
            }
            appendLog(i18n("Result plan:"));
            appendLogLines(QString(), pretty);
            if (alreadyApplied) {
                appendLog(i18n("The script reports it already applied its changes; Apply stays disabled."));
            } else if (!m_applyFunction) {
                appendLog(
                    i18n("Review the plan above. Applying it from here is not wired up yet, so Apply stays disabled — nothing on the timeline changed."));
            } else {
                appendLog(i18n("Review the plan above, then press Apply Result to put it on the timeline as one undo step."));
            }
        }
        m_statusLabel->setText(i18n("Script finished. Nothing on the timeline changed yet."));
    } else {
        m_lastResult = {};
        m_lastResultApplicable = false;
        const QString summary = result.errorMessage.isEmpty() ? result.statusString() : result.errorMessage;
        appendLog(i18n("Script failed (%1): %2", result.statusString(), summary));
        m_statusLabel->setText(i18n("Script failed: %1", summary));
    }
    if (result.outputTruncated) {
        appendLog(i18n("(Output was truncated; the script printed more than the capture limit.)"));
    }
    updateButtons();
    Q_EMIT scriptFinished(result.scriptId, result.succeeded());
}

void ScriptsDialog::slotApply()
{
    const ScriptRunnerNS::ScriptManifest *manifest = m_currentScriptId.isEmpty() ? nullptr : m_runner->script(m_currentScriptId);
    if (!manifest || !m_lastResultApplicable || !m_applyFunction || !m_activeRunId.isEmpty()) {
        return;
    }
    const QString name = displayName(*manifest);
    const QString text = i18n("Apply the result of '%1' to the timeline?\n\nIt lands as a single undo step: Ctrl+Z undoes the whole script.", name);
    if (KMessageBox::warningContinueCancel(this, text, i18n("Apply Script Result")) != KMessageBox::Continue) {
        return;
    }

    // Same shape as Mcp::runMutation: one named macro on the document
    // undo stack, rolled back as one step if the applier fails midway.
    std::shared_ptr<DocUndoStack> stack = pCore ? pCore->undoStack() : nullptr;
    const int indexBefore = stack ? stack->index() : -1;
    if (stack) {
        stack->beginMacro(i18n("Script: %1", name));
    }
    QString error;
    // No try/catch: the project builds with -fno-exceptions, so the
    // applier reports failure through its return value and @p error.
    const bool ok = m_applyFunction(*manifest, m_lastParams, m_lastResult, &error);
    if (stack) {
        stack->endMacro();
    }

    if (!ok) {
        bool rolledBack = false;
        if (stack && stack->index() > indexBefore) {
            stack->undo();
            rolledBack = stack->index() == indexBefore;
        }
        if (error.isEmpty()) {
            error = i18n("The applier reported failure without a message.");
        }
        appendLog(i18n("Apply failed: %1%2", error, rolledBack ? i18n(" (partial changes were rolled back)") : QString()));
        KMessageBox::error(this, i18n("Could not apply '%1':\n%2", name, error));
        updateButtons();
        return;
    }
    if (stack && stack->index() == indexBefore) {
        appendLog(i18n("Apply reported success but pushed no undo step — the timeline may not have changed."));
    } else {
        appendLog(i18n("Applied '%1' as one undo step. Ctrl+Z undoes it.", name));
    }
    m_statusLabel->setText(i18n("Applied. Ctrl+Z undoes the whole script."));
    m_lastResultApplicable = false; // a plan applies once, not per click
    updateButtons();
    Q_EMIT applied(manifest->id);
}

void ScriptsDialog::setRunningUi(bool running)
{
    m_tree->setEnabled(!running);
    m_searchEdit->setEnabled(!running);
    m_refreshButton->setEnabled(!running);
    m_paramsScroll->setEnabled(!running);
    m_resetButton->setEnabled(!running);
    m_progressBar->setVisible(running);
    if (running) {
        m_progressBar->setRange(0, 0); // indeterminate until progress arrives
        m_statusLabel->setText(i18n("Running…"));
    }
}

void ScriptsDialog::updateButtons()
{
    const bool running = !m_activeRunId.isEmpty();
    const bool hasScript = !m_currentScriptId.isEmpty();
    m_runButton->setEnabled(hasScript && !running);
    m_cancelButton->setEnabled(running);
    m_resetButton->setEnabled(hasScript && !running);
    m_applyButton->setEnabled(hasScript && !running && m_lastResultApplicable && static_cast<bool>(m_applyFunction));
    if (!m_applyFunction) {
        m_applyButton->setToolTip(i18n("Applying result plans from here is not wired up yet."));
    } else if (!m_lastResultApplicable) {
        m_applyButton->setToolTip(i18n("Run a script first; its result plan can then be applied as a single undo step."));
    } else {
        m_applyButton->setToolTip(i18n("Apply the last result plan to the timeline as a single undo step (Ctrl+Z undoes it)."));
    }
}

void ScriptsDialog::appendLog(const QString &line)
{
    const QString stamp = QDateTime::currentDateTime().toString(QStringLiteral("hh:mm:ss"));
    m_logEdit->appendPlainText(QStringLiteral("[%1] %2").arg(stamp, line));
    m_logEdit->ensureCursorVisible();
}

void ScriptsDialog::appendLogLines(const QString &prefix, const QString &text)
{
    const QStringList lines = text.split(QLatin1Char('\n'));
    for (const QString &line : lines) {
        m_logEdit->appendPlainText(prefix + line);
    }
    m_logEdit->ensureCursorVisible();
}

void ScriptsDialog::slotOpenUserScriptsFolder()
{
    const QString folder = ScriptRunner::userScriptsDirectory();
    QDir().mkpath(folder);
    if (!QDesktopServices::openUrl(QUrl::fromLocalFile(folder))) {
        appendLog(i18n("Could not open %1 — create it and put one folder per script inside, each with a manifest.json.", folder));
    }
}

void ScriptsDialog::closeEvent(QCloseEvent *event)
{
    if (!m_activeRunId.isEmpty()) {
        // A plan is cheap to recompute; never leave a child process
        // running against a dialog nobody is watching.
        m_runner->cancel(m_activeRunId);
        appendLog(i18n("Dialog closed: cancelling the running script."));
    }
    saveSettings();
    QDialog::closeEvent(event);
}

void ScriptsDialog::saveSettings()
{
    KSharedConfig::Ptr config = KSharedConfig::openConfig();
    KConfigGroup group(config, QStringLiteral("ScriptsDialog"));
    group.writeEntry("LastScript", m_currentScriptId);
    group.writeEntry("MainSplitter", m_mainSplitter->saveState());
    group.writeEntry("RightSplitter", m_rightSplitter->saveState());
    winId(); // make sure the window exists before asking for its handle
    if (QWindow *handle = windowHandle()) {
        KWindowConfig::saveWindowSize(handle, group);
    }
    config->sync();
}

void ScriptsDialog::restoreSettings()
{
    KSharedConfig::Ptr config = KSharedConfig::openConfig();
    const KConfigGroup group(config, QStringLiteral("ScriptsDialog"));
    const QByteArray mainState = group.readEntry("MainSplitter", QByteArray());
    if (!mainState.isEmpty()) {
        m_mainSplitter->restoreState(mainState);
    }
    const QByteArray rightState = group.readEntry("RightSplitter", QByteArray());
    if (!rightState.isEmpty()) {
        m_rightSplitter->restoreState(rightState);
    }
    winId();
    QWindow *handle = windowHandle();
    if (handle && config->hasGroup(QStringLiteral("ScriptsDialog"))) {
        KWindowConfig::restoreWindowSize(handle, group);
        resize(handle->size());
    }
    m_currentScriptId = group.readEntry("LastScript", QString());
}
