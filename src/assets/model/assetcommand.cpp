/*
    SPDX-FileCopyrightText: 2017 Jean-Baptiste Mardelle
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "assetcommand.hpp"
#include "assets/keyframes/model/keyframemodellist.hpp"
#include "effects/effectsrepository.hpp"
#include "transitions/transitionsrepository.hpp"
#include "undohelper.hpp"
#include <memory>
#include <utility>

// mcplive perf notes for this file (undo area audit):
// - Command labels go through undoCommandText() (cached "hh:mm " prefix, one
//   allocation) instead of QTime::currentTime().toString("hh:mm") + QString::arg
//   per construction. These commands are constructed per slider/keyframe-drag
//   tick and most are merged away and deleted by QUndoStack::push().
// - Merge-window stamps are monotonic milliseconds (undoNowMs()) instead of
//   QTime: no local-time conversion per command and no wrap at midnight
//   (QTime::msecsTo() goes negative there, merging forever).
// - mergeWith() binds the casted pointer once and checks model identity:
//   AssetCommand and AssetMultiCommand used to share id() == 1, so
//   QUndoStack could hand an AssetMultiCommand to AssetCommand::mergeWith()
//   (and vice versa), which static_cast it and read m_index/m_stamp at the
//   wrong offsets -- undefined behaviour on a plain slider-then-multi edit.
namespace {
// Command label for an asset, or an empty string when the asset is in
// neither repository (previous behaviour: setText() was not called then).
// The i18n() strings are unchanged from the per-class code this replaces.
enum class AssetLabel { Edit, EditKeyframe, Update };
QString assetCommandLabel(const std::shared_ptr<AssetParameterModel> &model, AssetLabel kind)
{
    const QString id = model->getAssetId();
    QString name;
    if (EffectsRepository::get()->exists(id)) {
        name = EffectsRepository::get()->getName(id);
    } else if (TransitionsRepository::get()->exists(id)) {
        name = TransitionsRepository::get()->getName(id);
    } else {
        return {};
    }
    switch (kind) {
    case AssetLabel::Edit:
        return undoCommandText(i18n("Edit %1", name));
    case AssetLabel::EditKeyframe:
        return undoCommandText(i18n("Edit %1 keyframe", name));
    case AssetLabel::Update:
        return undoCommandText(i18n("Update %1", name));
    }
    return {};
}
} // namespace

AssetCommand::AssetCommand(const std::shared_ptr<AssetParameterModel> &model, const QModelIndex &index, QString value, QUndoCommand *parent)
    : QUndoCommand(parent)
    , m_model(model)
    , m_index(index)
    , m_value(std::move(value))
    , m_updateView(false)
    , m_stamp(undoNowMs())
{
    m_name = m_model->data(index, AssetParameterModel::NameRole).toString();
    if (const QString label = assetCommandLabel(model, AssetLabel::Edit); !label.isEmpty()) {
        setText(label);
    }
    m_oldValue = m_model->data(index, AssetParameterModel::ValueRole).toString();
}

void AssetCommand::undo()
{
    m_model->setParameter(m_name, m_oldValue, true, m_index);
    QUndoCommand::undo();
}

void AssetCommand::redo()
{
    m_model->setParameter(m_name, m_value, m_updateView, m_index);
    m_updateView = true;
    QUndoCommand::redo();
}

int AssetCommand::id() const
{
    return 1;
}

ObjectId AssetCommand::owner() const
{
    return m_model->getOwnerId();
}

bool AssetCommand::mergeWith(const QUndoCommand *other)
{
    if (other->id() != id()) {
        return false;
    }
    const auto *otherCommand = static_cast<const AssetCommand *>(other);
    if (otherCommand->m_model != m_model || otherCommand->m_index != m_index || otherCommand->m_stamp - m_stamp > 3000) {
        return false;
    }
    m_value = otherCommand->m_value;
    m_stamp = otherCommand->m_stamp;
    return true;
}

AssetMultiCommand::AssetMultiCommand(const std::shared_ptr<AssetParameterModel> &model, const QList<QModelIndex> &indexes, const QStringList &values,
                                     QUndoCommand *parent)
    : QUndoCommand(parent)
    , m_model(model)
    , m_indexes(indexes)
    , m_values(values)
    , m_updateView(false)
    , m_stamp(undoNowMs())
{
    // No qDebug() here: it streamed the whole QStringList on every
    // construction, i.e. per multi-parameter slider tick, merged or not.
    if (const QString label = assetCommandLabel(model, AssetLabel::Edit); !label.isEmpty()) {
        setText(label);
    }
    m_names.reserve(m_indexes.size());
    m_oldValues.reserve(m_indexes.size());
    for (const QModelIndex &ix : std::as_const(m_indexes)) {
        m_names << m_model->data(ix, AssetParameterModel::NameRole).toString();
        m_oldValues << m_model->data(ix, AssetParameterModel::ValueRole).toString();
    }
}

void AssetMultiCommand::undo()
{
    const int max = int(m_indexes.size()) - 1;
    for (int indx = 0; indx <= max; ++indx) {
        m_model->setParameter(m_names.at(indx), m_oldValues.at(indx), indx == max, m_indexes.at(indx));
    }
    QUndoCommand::undo();
}
// virtual
void AssetMultiCommand::redo()
{
    const int max = int(m_indexes.size()) - 1;
    for (int indx = 0; indx <= max; ++indx) {
        m_model->setParameter(m_names.at(indx), m_values.at(indx), m_updateView && indx == max, m_indexes.at(indx));
    }
    m_updateView = true;
    QUndoCommand::redo();
}

// virtual
int AssetMultiCommand::id() const
{
    // Was 1, the same as AssetCommand: QUndoStack merges by id() and then
    // mergeWith() static_casts to the wrong class. Ids in use: 1 AssetCommand,
    // 2 AssetKeyframeCommand, 3 AssetUpdateCommand, 4 AssetMultiKeyframeCommand,
    // 100 EditClipCommand.
    return 5;
}
// virtual
bool AssetMultiCommand::mergeWith(const QUndoCommand *other)
{
    if (other->id() != id()) {
        return false;
    }
    const auto *otherCommand = static_cast<const AssetMultiCommand *>(other);
    if (otherCommand->m_model != m_model || otherCommand->m_indexes != m_indexes || otherCommand->m_stamp - m_stamp > 3000) {
        return false;
    }
    m_values = otherCommand->m_values;
    m_stamp = otherCommand->m_stamp;
    return true;
}

AssetKeyframeCommand::AssetKeyframeCommand(const std::shared_ptr<AssetParameterModel> &model, const QModelIndex &index, QVariant value, GenTime pos,
                                           QUndoCommand *parent)
    : QUndoCommand(parent)
    , m_model(model)
    , m_pos(pos)
    , m_updateView(false)
    , m_stamp(undoNowMs())
{
    if (const QString label = assetCommandLabel(model, AssetLabel::EditKeyframe); !label.isEmpty()) {
        setText(label);
    }
    const QVariant oldValue = m_model->getKeyframeModel()->getKeyModel(index)->getInterpolatedValue(m_pos);
    m_indexedValues.insert(index, {oldValue, std::move(value)});
}

void AssetKeyframeCommand::undo()
{
    const auto keyframeModel = m_model->getKeyframeModel();
    for (auto it = m_indexedValues.constBegin(); it != m_indexedValues.constEnd(); ++it) {
        keyframeModel->getKeyModel(it.key())->directUpdateKeyframe(m_pos, it.value().first);
    }
    QUndoCommand::undo();
}
// virtual
void AssetKeyframeCommand::redo()
{
    const auto keyframeModel = m_model->getKeyframeModel();
    for (auto it = m_indexedValues.constBegin(); it != m_indexedValues.constEnd(); ++it) {
        keyframeModel->getKeyModel(it.key())->directUpdateKeyframe(m_pos, it.value().second);
    }
    m_updateView = true;
    QUndoCommand::redo();
}

// virtual
int AssetKeyframeCommand::id() const
{
    return 2;
}
// virtual
bool AssetKeyframeCommand::mergeWith(const QUndoCommand *other)
{
    if (other->id() != id()) {
        return false;
    }
    const auto *otherCommand = static_cast<const AssetKeyframeCommand *>(other);
    // m_model check added: without it, keyframe edits on two different assets
    // at the same position within 1s merged, and the other asset's indexes
    // were then applied through this command's model.
    if (otherCommand->m_model != m_model || otherCommand->m_pos != m_pos || otherCommand->m_stamp - m_stamp > 1000) {
        return false;
    }
    for (auto it = otherCommand->m_indexedValues.constBegin(); it != otherCommand->m_indexedValues.constEnd(); ++it) {
        auto existing = m_indexedValues.find(it.key());
        if (existing != m_indexedValues.end()) {
            existing.value().second = it.value().second;
        } else {
            m_indexedValues.insert(it.key(), it.value());
        }
    }
    m_stamp = otherCommand->m_stamp;
    return true;
}

AssetMultiKeyframeCommand::AssetMultiKeyframeCommand(const std::shared_ptr<AssetParameterModel> &model, const QList<QModelIndex> &indexes,
                                                     const QStringList &sourceValues, const QStringList &values, GenTime pos, QUndoCommand *parent)
    : QUndoCommand(parent)
    , m_model(model)
    , m_indexes(indexes)
    , m_values(values)
    , m_oldValues(sourceValues)
    , m_pos(pos)
    , m_stamp(undoNowMs())
{
    if (const QString label = assetCommandLabel(model, AssetLabel::EditKeyframe); !label.isEmpty()) {
        setText(label);
    }
}

void AssetMultiKeyframeCommand::undo()
{
    // Hoist getKeyframeModel() and call getKeyModel() once per index instead
    // of twice; sendModification() still fires per index, modelChanged() once.
    const auto keyframeModel = m_model->getKeyframeModel();
    for (int indx = 0; indx < m_indexes.size(); ++indx) {
        const auto keyModel = keyframeModel->getKeyModel(m_indexes.at(indx));
        keyModel->directUpdateKeyframe(m_pos, m_oldValues.at(indx), false);
        keyModel->sendModification();
    }
    Q_EMIT keyframeModel->modelChanged();
    QUndoCommand::undo();
}

// virtual
void AssetMultiKeyframeCommand::redo()
{
    const auto keyframeModel = m_model->getKeyframeModel();
    for (int indx = 0; indx < m_indexes.size(); ++indx) {
        const auto keyModel = keyframeModel->getKeyModel(m_indexes.at(indx));
        keyModel->directUpdateKeyframe(m_pos, m_values.at(indx), false);
        keyModel->sendModification();
    }
    Q_EMIT keyframeModel->modelChanged();
    QUndoCommand::redo();
}

// virtual
int AssetMultiKeyframeCommand::id() const
{
    return 4;
}
// virtual
bool AssetMultiKeyframeCommand::mergeWith(const QUndoCommand *other)
{
    if (other->id() != id()) {
        return false;
    }
    const auto *otherCommand = static_cast<const AssetMultiKeyframeCommand *>(other);
    // m_indexes/m_pos checks added: merging a different index set replaced
    // m_values with a list of a different length than m_indexes/m_oldValues,
    // and undo()/redo() then indexed it out of range.
    if (otherCommand->m_model != m_model || otherCommand->m_indexes != m_indexes || otherCommand->m_pos != m_pos ||
        otherCommand->m_stamp - m_stamp > 3000) {
        return false;
    }
    m_values = otherCommand->m_values;
    m_stamp = otherCommand->m_stamp;
    return true;
}

AssetUpdateCommand::AssetUpdateCommand(const std::shared_ptr<AssetParameterModel> &model, QVector<QPair<QString, QVariant>> parameters, QUndoCommand *parent)
    : QUndoCommand(parent)
    , m_model(model)
    , m_value(std::move(parameters))
{
    if (const QString label = assetCommandLabel(model, AssetLabel::Update); !label.isEmpty()) {
        setText(label);
    }
    m_oldValue = m_model->getAllParameters();
}

void AssetUpdateCommand::undo()
{
    m_model->setParameters(m_oldValue);
    QUndoCommand::undo();
}
// virtual
void AssetUpdateCommand::redo()
{
    m_model->setParameters(m_value);
    QUndoCommand::redo();
}

// virtual
int AssetUpdateCommand::id() const
{
    return 3;
}
