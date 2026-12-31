/*
    SPDX-FileCopyrightText: 2017 Nicolas Carion
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "keyframemodel.hpp"
#include "../../bpoint.h"
#include "core.h"
#include "doc/docundostack.hpp"
#include "kdenlivesettings.h"
#include "macros.hpp"
#include "rotoscoping/rotohelper.hpp"
#include "utils/qcolorutils.h"

#include <QDebug>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLineF>
#include <QSet>
#include <QSize>
#include <algorithm>
#include <cmath>
#include <limits>
#include <mlt++/Mlt.h>
#include <utility>

static QMap<mlt_keyframe_type, QString> typeMap = {
    // Map keyframe type to any single character except numeric values.
    {mlt_keyframe_discrete, "|"},
    {mlt_keyframe_linear, ""},
    {mlt_keyframe_smooth, "~"},
    {mlt_keyframe_smooth_loose, "~"},
    {mlt_keyframe_smooth_natural, "$"},
    {mlt_keyframe_smooth_tight, "-"},
    {mlt_keyframe_sinusoidal_in, "a"},
    {mlt_keyframe_sinusoidal_out, "b"},
    {mlt_keyframe_sinusoidal_in_out, "c"},
    {mlt_keyframe_quadratic_in, "d"},
    {mlt_keyframe_quadratic_out, "e"},
    {mlt_keyframe_quadratic_in_out, "f"},
    {mlt_keyframe_cubic_in, "g"},
    {mlt_keyframe_cubic_out, "h"},
    {mlt_keyframe_cubic_in_out, "i"},
    {mlt_keyframe_quartic_in, "j"},
    {mlt_keyframe_quartic_out, "k"},
    {mlt_keyframe_quartic_in_out, "l"},
    {mlt_keyframe_quintic_in, "m"},
    {mlt_keyframe_quintic_out, "n"},
    {mlt_keyframe_quintic_in_out, "o"},
    {mlt_keyframe_exponential_in, "p"},
    {mlt_keyframe_exponential_out, "q"},
    {mlt_keyframe_exponential_in_out, "r"},
    {mlt_keyframe_circular_in, "s"},
    {mlt_keyframe_circular_out, "t"},
    {mlt_keyframe_circular_in_out, "u"},
    {mlt_keyframe_back_in, "v"},
    {mlt_keyframe_back_out, "w"},
    {mlt_keyframe_back_in_out, "x"},
    {mlt_keyframe_elastic_in, "y"},
    {mlt_keyframe_elastic_out, "z"},
    {mlt_keyframe_elastic_in_out, "A"},
    {mlt_keyframe_bounce_in, "B"},
    {mlt_keyframe_bounce_out, "C"},
    {mlt_keyframe_bounce_in_out, "D"},
};

// std::unordered_map and QHash could not be used here
static QMap<KeyframeType::KeyframeEnum, QString> KeyframeTypeName;

mlt_keyframe_type convertToMltType(KeyframeType::KeyframeEnum type)
{
    return static_cast<mlt_keyframe_type>(static_cast<int>(type));
}

bool KeyframeModel::loadParamMeta() const
{
    if (m_meta.loaded) {
        return true;
    }
    auto ptr = m_model.lock();
    if (!ptr || !m_index.isValid()) {
        return false;
    }
    m_meta.name = ptr->data(m_index, AssetParameterModel::NameRole).toString();
    m_meta.nameUtf8 = m_meta.name.toUtf8();
    m_meta.min = ptr->data(m_index, AssetParameterModel::VisualMinRole).toDouble();
    m_meta.max = ptr->data(m_index, AssetParameterModel::VisualMaxRole).toDouble();
    if (qFuzzyIsNull(m_meta.min) && qFuzzyIsNull(m_meta.max)) {
        m_meta.min = ptr->data(m_index, AssetParameterModel::MinRole).toDouble();
        m_meta.max = ptr->data(m_index, AssetParameterModel::MaxRole).toDouble();
    }
    m_meta.factor = ptr->data(m_index, AssetParameterModel::FactorRole).toDouble();
    m_meta.norm = ptr->data(m_index, AssetParameterModel::DefaultRole).toDouble();
    m_meta.logRole = ptr->data(m_index, AssetParameterModel::ScaleRole).toInt();
    m_meta.decimals = ptr->data(m_index, AssetParameterModel::DecimalsRole).toInt();
    m_meta.suffix = ptr->data(m_index, AssetParameterModel::SuffixRole).toString();
    m_meta.opacity = ptr->data(m_index, AssetParameterModel::OpacityRole).toBool();
    m_meta.hasPercentage = -1;
    m_meta.loaded = true;
    return true;
}

std::map<GenTime, std::pair<KeyframeType::KeyframeEnum, QVariant>>::const_iterator KeyframeModel::iteratorAtRow(int row) const
{
    if (m_cachedRow >= 0 && row >= m_cachedRow) {
        std::advance(m_cachedIt, row - m_cachedRow);
    } else {
        m_cachedIt = m_keyframeList.cbegin();
        std::advance(m_cachedIt, row);
    }
    m_cachedRow = row;
    return m_cachedIt;
}

KeyframeModel::KeyframeModel(std::weak_ptr<AssetParameterModel> model, const QModelIndex &index, std::weak_ptr<DocUndoStack> undo_stack, int in, int out,
                             QObject *parent)
    : QAbstractListModel(parent)
    , m_model(std::move(model))
    , m_undoStack(std::move(undo_stack))
    , m_index(index)
    , m_lock(QReadWriteLock::Recursive)
{
    qDebug() << "Construct keyframemodel. Checking model:" << m_model.expired();
    setup();
    if (auto ptr = m_model.lock()) {
        m_paramType = ptr->data(m_index, AssetParameterModel::TypeRole).value<ParamType>();
        if (m_paramType == ParamType::AnimatedFakePoint) {
            // TODO: move elsewhere
            QString animData = ptr->data(m_index, AssetParameterModel::ValueRole).toString();
            if (animData.isEmpty()) {
                // Build default value
                const QString defaultVal = ptr->data(m_index, AssetParameterModel::DefaultRole).toString();
                animData = QStringLiteral("%1=%2").arg(qMax(0, in)).arg(defaultVal);
                const QString name = ptr->data(m_index, AssetParameterModel::NameRole).toString();
                ptr->internalSetParameter(name, animData, index);
            }
        }
    }
    refresh(in, out);
}

// static
void KeyframeModel::initKeyframeTypes()
{
    KeyframeTypeName = {
        {KeyframeType::Linear, i18n("Linear")},
        {KeyframeType::Discrete, i18n("Discrete")},
        {KeyframeType::CurveSmooth, i18n("Smooth")},
        {KeyframeType::BounceIn, i18n("Bounce In")},
        {KeyframeType::BounceOut, i18n("Bounce Out")},
        {KeyframeType::CubicIn, i18n("Cubic In")},
        {KeyframeType::CubicOut, i18n("Cubic Out")},
        {KeyframeType::ExponentialIn, i18n("Exponential In")},
        {KeyframeType::ExponentialOut, i18n("Exponential Out")},
        {KeyframeType::CircularIn, i18n("Circular In")},
        {KeyframeType::CircularOut, i18n("Circular Out")},
        {KeyframeType::ElasticIn, i18n("Elastic In")},
        {KeyframeType::ElasticOut, i18n("Elastic Out")},
        {KeyframeType::Curve, i18n("Smooth (deprecated)")},
    };
}

// static
const QMap<KeyframeType::KeyframeEnum, QString> KeyframeModel::getKeyframeTypes()
{
    // std::unordered_map and QHash could not be used here
    return KeyframeTypeName;
}

void KeyframeModel::setup()
{
    // We connect the signals of the abstractitemmodel to a more generic one.
    connect(this, &KeyframeModel::columnsMoved, this, &KeyframeModel::modelChanged);
    connect(this, &KeyframeModel::columnsRemoved, this, &KeyframeModel::modelChanged);
    connect(this, &KeyframeModel::columnsInserted, this, &KeyframeModel::modelChanged);
    connect(this, &KeyframeModel::rowsMoved, this, &KeyframeModel::modelChanged);
    connect(this, &KeyframeModel::rowsRemoved, this, &KeyframeModel::modelChanged);
    connect(this, &KeyframeModel::rowsInserted, this, &KeyframeModel::modelChanged);
    connect(this, &KeyframeModel::modelReset, this, &KeyframeModel::modelChanged);
    connect(this, &KeyframeModel::dataChanged, this, [this](const QModelIndex &, const QModelIndex &, const QVector<int> &roles) {
        QVector<int> notParamRoles = {SelectedRole, ActiveRole};
        if (roles.size() == 1 && notParamRoles.contains(roles.first())) {
            // Selection role changed, no need to update the keyframe parameters
            return;
        }
        // First modify the param value
        sendModification();
        // Then trigger a refresh of the keyframe view
        Q_EMIT refreshModel();

    });
    connect(this, &KeyframeModel::modelChanged, this, &KeyframeModel::sendModification);
}

bool KeyframeModel::addKeyframe(GenTime pos, KeyframeType::KeyframeEnum type, QVariant value, bool notify, Fun &undo, Fun &redo)
{
    QWriteLocker locker(&m_lock);
    Fun local_undo = []() { return true; };
    Fun local_redo = []() { return true; };
    if (m_keyframeList.count(pos) > 0) {
        qDebug() << "already there";
        if (std::pair<KeyframeType::KeyframeEnum, QVariant>({type, value}) == m_keyframeList.at(pos)) {
            qDebug() << "nothing to do";
            return true; // nothing to do
        }
        // In this case we simply change the type and value
        KeyframeType::KeyframeEnum oldType = m_keyframeList[pos].first;
        QVariant oldValue = m_keyframeList[pos].second;
        local_undo = updateKeyframe_lambda(pos, oldType, oldValue, notify, true);
        local_redo = updateKeyframe_lambda(pos, type, value, notify, true);
        if (local_redo()) {
            UPDATE_UNDO_REDO(local_redo, local_undo, undo, redo);
            return true;
        }
    } else {
        Fun redo_first = addKeyframe_lambda(pos, type, value, notify);
        if (redo_first()) {
            local_redo = addKeyframe_lambda(pos, type, value, true);
            local_undo = deleteKeyframe_lambda(pos, true);
            UPDATE_UNDO_REDO(local_redo, local_undo, undo, redo);
            return true;
        }
    }
    return false;
}

bool KeyframeModel::addKeyframe(int frame, double normalizedValue)
{
    QVariant result = getNormalizedValue(normalizedValue);
    if (result.isValid()) {
        const GenTime pos = GenTime(frame, pCore->getCurrentFps());
        KeyframeType::KeyframeEnum kfrType = getKeyframeTypeForPos(pos);
        return addKeyframe(pos, kfrType, result);
    }
    return false;
}

bool KeyframeModel::addKeyframe(GenTime pos, KeyframeType::KeyframeEnum type, QVariant value)
{
    QWriteLocker locker(&m_lock);
    Fun undo = []() { return true; };
    Fun redo = []() { return true; };
    bool update = (m_keyframeList.count(pos) > 0);
    bool res = addKeyframe(pos, type, std::move(value), true, undo, redo);
    if (res) {
        PUSH_UNDO(undo, redo, update ? i18n("Change keyframe type") : i18n("Add keyframe"));
    }
    return res;
}

bool KeyframeModel::removeKeyframe(GenTime pos, Fun &undo, Fun &redo, bool notify, bool updateSelection, bool allowedToFail)
{
    qDebug() << "Going to remove keyframe at " << pos.frames(pCore->getCurrentFps()) << " NOTIFY: " << notify;
    QWriteLocker locker(&m_lock);
    if (m_keyframeList.count(pos) == 0) {
        // Nothing to remove. allowedToFail means "skip parameters that do
        // not have this keyframe" (inconsistent multi-parameter effects).
        return allowedToFail;
    }
    KeyframeType::KeyframeEnum oldType = m_keyframeList[pos].first;
    QVariant oldValue = m_keyframeList[pos].second;
    Fun select_undo = []() { return true; };
    Fun select_redo = []() { return true; };
    if (updateSelection) {
        if (auto ptr = m_model.lock()) {
            if (!ptr->m_selectedKeyframes.isEmpty()) {
                int ix = getIndexForPos(pos);
                QVector<int> selection;
                QVector<int> prevSelection = ptr->m_selectedKeyframes;
                for (auto &kf : prevSelection) {
                    if (kf == ix) {
                        continue;
                    }
                    if (kf < ix) {
                        selection << kf;
                    } else {
                        selection << (kf - 1);
                    }
                }
                setActiveKeyframe(-1);
                std::sort(selection.begin(), selection.end());
                select_redo = [this, selection]() {
                    setSelectedKeyframes(selection);
                    return true;
                };
                select_undo = [this, prevSelection]() {
                    setSelectedKeyframes(prevSelection);
                    return true;
                };
            }
        }
    }
    Fun redo_first = deleteKeyframe_lambda(pos, notify);
    if (redo_first()) {
        Fun local_undo = addKeyframe_lambda(pos, oldType, oldValue, notify);
        select_redo();
        UPDATE_UNDO_REDO(redo_first, local_undo, undo, redo);
        UPDATE_UNDO_REDO(select_redo, select_undo, undo, redo);
        return true;
    }
    return false;
}

bool KeyframeModel::duplicateKeyframe(GenTime srcPos, GenTime dstPos, Fun &undo, Fun &redo)
{
    QWriteLocker locker(&m_lock);
    if (m_keyframeList.count(srcPos) == 0 || m_keyframeList.count(dstPos) > 0) {
        return false;
    }
    KeyframeType::KeyframeEnum oldType = m_keyframeList[srcPos].first;
    QVariant oldValue = m_keyframeList[srcPos].second;
    Fun local_redo = addKeyframe_lambda(dstPos, oldType, oldValue, true);
    Fun local_undo = deleteKeyframe_lambda(dstPos, true);
    if (local_redo()) {
        UPDATE_UNDO_REDO(local_redo, local_undo, undo, redo);
        return true;
    }
    return false;
}

bool KeyframeModel::removeKeyframe(int frame)
{
    GenTime pos(frame, pCore->getCurrentFps());
    return removeKeyframe(pos);
}

bool KeyframeModel::removeKeyframe(GenTime pos)
{
    QWriteLocker locker(&m_lock);
    Fun undo = []() { return true; };
    Fun redo = []() { return true; };

    if (m_keyframeList.count(pos) > 0 && m_keyframeList.find(pos) == m_keyframeList.begin()) {
        return false; // initial point must stay
    }

    bool res = removeKeyframe(pos, undo, redo);
    if (res) {
        PUSH_UNDO(undo, redo, i18n("Delete keyframe"));
    }
    return res;
}

GenTime KeyframeModel::getPosAtIndex(int ix) const
{
    READ_LOCK();
    if (ix < 0 || ix >= static_cast<int>(m_keyframeList.size())) {
        return GenTime();
    }
    // m_keyframeList is a std::map: already sorted, no list copy + sort needed.
    return iteratorAtRow(ix)->first;
}

int KeyframeModel::getKeyframeTypeAtPos(GenTime pos) const
{
    auto it = pos < GenTime() ? m_keyframeList.cend() : m_keyframeList.find(pos);
    if (it == m_keyframeList.cend()) {
        // Not on a keyframe
        return KdenliveSettings::defaultkeyframeinterp();
    }
    return it->second.first;
}

int KeyframeModel::getKeyframeTypeAtFrame(int frame) const
{
    const GenTime pos(frame, pCore->getCurrentFps());
    return getKeyframeTypeAtPos(pos);
}

bool KeyframeModel::moveKeyframeByIndex(int ix, int pos, Fun &undo, Fun &redo, bool logUndo, bool updateView, bool allowedToFail)
{
    if (ix < 0 || ix >= static_cast<int>(m_keyframeList.size())) {
        return allowedToFail;
    }
    GenTime oPos = getPosAtIndex(ix);
    GenTime nPos(pos, pCore->getCurrentFps());
    return moveOneKeyframe(oPos, nPos, QVariant(), logUndo, undo, redo, updateView);
}

bool KeyframeModel::moveKeyframe(GenTime oldPos, GenTime pos, const QVariant &newVal, bool logUndo, Fun &undo, Fun &redo, bool updateView, bool allowedToFail)
{
    QWriteLocker locker(&m_lock);
    if (m_keyframeList.count(oldPos) == 0) {
        return allowedToFail;
    }
    // Check if we have several selected keyframes
    if (oldPos == pos) {
        if (!newVal.isValid()) {
            // no change
            return true;
        }
    }
    if (auto ptr = m_model.lock()) {
        if (ptr->m_selectedKeyframes.size() > 1) {
            // We have several selected keyframes, move them all
            double offset = 0.;
            if (newVal.isValid() && newVal.typeId() == QMetaType::Double) {
                int row = static_cast<int>(std::distance(m_keyframeList.begin(), m_keyframeList.find(oldPos)));
                double oldVal = data(index(row), NormalizedValueRole).toDouble();
                offset = newVal.toDouble() - oldVal;
            }
            QVector<GenTime> positions;
            for (auto &kf : ptr->m_selectedKeyframes) {
                if (kf > 0) {
                    positions << getPosAtIndex(kf);
                }
            }
            if (positions.isEmpty()) {
                return false; // selection held only index 0 / stale entries
            }
            GenTime delta = pos - oldPos;
            if (pos > oldPos) {
                // Moving right, reverse sort
                std::sort(positions.rbegin(), positions.rend());
                // Check max pos
                bool ok = false;
                GenTime test = positions.first();
                auto next = getNextKeyframe(test, &ok);
                if (ok) {
                    delta = qMin(delta, next.first - GenTime(1, pCore->getCurrentFps()) - test);
                }
            } else {
                // Moving left
                std::sort(positions.begin(), positions.end());
                // Check min pos
                bool ok = false;
                GenTime test = positions.first();
                auto next = getPrevKeyframe(test, &ok);
                if (ok) {
                    delta = qMax(delta, (next.first + GenTime(1, pCore->getCurrentFps())) - test);
                }
            }
            if (delta == GenTime()) {
                if (!newVal.isValid()) {
                    // no change
                    return true;
                }
            }
            bool res = true;
            for (auto &p : positions) {
                if (p == oldPos) {
                    res = res && moveOneKeyframe(oldPos, oldPos + delta, newVal, logUndo, undo, redo, updateView);
                } else {
                    if (!qFuzzyIsNull(offset)) {
                        // Calculate new value
                        int row = static_cast<int>(std::distance(m_keyframeList.begin(), m_keyframeList.find(p)));
                        double newVal2 = qBound(0., data(index(row), NormalizedValueRole).toDouble() + offset, 1.);
                        res = res && moveOneKeyframe(p, p + delta, newVal2, logUndo, undo, redo, updateView);
                    } else {
                        res = res && moveOneKeyframe(p, p + delta, QVariant(), logUndo, undo, redo, updateView);
                    }
                }
            }
            return res;
        } else {
            // We have only one selected keyframe
            if (pos > oldPos) {
                // Moving right
                bool ok = false;
                auto next = getNextKeyframe(oldPos, &ok);
                if (ok) {
                    pos = qMin(pos, next.first - GenTime(1, pCore->getCurrentFps()));
                }
            } else {
                // Moving left
                bool ok = false;
                auto next = getPrevKeyframe(oldPos, &ok);
                if (ok) {
                    pos = qMax(pos, next.first + GenTime(1, pCore->getCurrentFps()));
                }
            }
            return moveOneKeyframe(oldPos, pos, newVal, logUndo, undo, redo, updateView, allowedToFail);
        }
    }
    return false;
}

KeyframeType::KeyframeEnum KeyframeModel::getKeyframeTypeForPos(const GenTime pos)
{
    KeyframeType::KeyframeEnum kfrType = convertFromMltType(mlt_keyframe_type(KdenliveSettings::defaultkeyframeinterp()));
    if (KdenliveSettings::usepreviouskeyframeinterp()) {
        // Check if we have a previous keyframe
        bool ok;
        Keyframe previous = getPrevKeyframe(pos, &ok);
        if (ok) {
            kfrType = previous.second;
        }
    }
    return kfrType;
}

bool KeyframeModel::moveOneKeyframe(GenTime oldPos, GenTime pos, QVariant newVal, bool logUndo, Fun &undo, Fun &redo, bool updateView, bool allowedToFail)
{
    QWriteLocker locker(&m_lock);
    if (m_keyframeList.count(oldPos) == 0) {
        return allowedToFail;
    }
    if (oldPos == pos) {
        if (!newVal.isValid()) {
            // no change
            return true;
        }
        if (m_paramType == ParamType::AnimatedRect || m_paramType == ParamType::AnimatedFakeRect || m_paramType == ParamType::AnimatedFakePoint ||
            m_paramType == ParamType::AnimatedPoint) {
            return updateKeyframe(pos, newVal, logUndo);
        }
        // Calculate real value from normalized
        QVariant result = getNormalizedValue(newVal.toDouble());
        return updateKeyframe(pos, result, logUndo);
    }
    if (oldPos != pos && hasKeyframe(pos)) {
        // Move rejected, another keyframe is here
        qDebug() << "==== MOVE REJECTED!!";
        return false;
    }
    auto originalKf = m_keyframeList.at(oldPos);
    auto finalKf = originalKf;
    bool updatedValue = false;

    if (newVal.isValid()) {
        // Calculate updated keyframe value
        if (m_paramType == ParamType::AnimatedRect || m_paramType == ParamType::AnimatedFakeRect || m_paramType == ParamType::AnimatedFakePoint ||
            m_paramType == ParamType::AnimatedPoint) {
            finalKf.second = newVal;
        } else {
            finalKf.second = getNormalizedValue(newVal.toDouble());
        }
        updatedValue = true;
    }

    // Now, move the keyframe using MLT
    int row = static_cast<int>(std::distance(m_keyframeList.begin(), m_keyframeList.find(oldPos)));
    Fun local_undo = []() { return true; };
    if (logUndo) {
        local_undo = [this, row, pos, oldPos, originalKf, updatedValue, logUndo]() {
            bool res = false;
            if (auto ptr = m_model.lock()) {
                const QString name = ptr->data(m_index, AssetParameterModel::NameRole).toString();
                // fake query to force animation parsing
                (void)ptr->getAsset()->anim_get_double(name.toUtf8().constData(), 0, -1);
                Mlt::Animation anim = ptr->getAsset()->get_animation(name.toUtf8().constData());
                if (anim.key_get_frame(row) != pos.frames(pCore->getCurrentFps())) {
                    return false;
                }
                res = anim.key_set_frame(row, oldPos.frames(pCore->getCurrentFps())) == 0;
                if (res) {
                    if (updatedValue) {
                        updateMltKeyframeValue(ptr, name, oldPos, originalKf.second, originalKf.first);
                    }
                    m_keyframeList.erase(pos);
                    m_keyframeList[oldPos] = originalKf;
                    invalidateRowCache();
                    m_meta.hasPercentage = -1;
                    if (updatedValue) {
                        Q_EMIT dataChanged(index(row), index(row), {PosRole, FrameRole, PercentPositionRole, NormalizedValueRole});
                    } else {
                        Q_EMIT dataChanged(index(row), index(row), {PosRole, FrameRole, PercentPositionRole});
                    }
                    if (!ptr->m_isAudio) {
                        // Trigger monitor refresh
                        pCore->refreshProjectItem(ptr->getOwnerId());
                    }
                    if (logUndo) {
                        if (!ptr->m_isAudio) {
                            pCore->invalidateItem(ptr->getOwnerId());
                        } else {
                            pCore->invalidateAudio(ptr->getOwnerId());
                        }
                    }
                } else {
                    qDebug() << "KF MOVE UNDO OP FAILED";
                }
            }
            return res;
        };
    }
    Fun local_redo = [this, row, pos, oldPos, finalKf, updateView, updatedValue, logUndo]() {
        bool res = false;
        // qDebug() << "PROCESSING MLT MOVE FROM: " << oldPos.frames(25) << " TO " << pos.frames(25) << " AT ROW: " << row;
        if (auto ptr = m_model.lock()) {
            const QString name = ptr->data(m_index, AssetParameterModel::NameRole).toString();
            // fake query to force animation parsing
            (void)ptr->getAsset()->anim_get_double(name.toUtf8().constData(), 0, -1);
            Mlt::Animation anim = ptr->getAsset()->get_animation(name.toUtf8().constData());
            if (anim.key_get_frame(row) != oldPos.frames(pCore->getCurrentFps())) {
                return false;
            }
            res = anim.key_set_frame(row, pos.frames(pCore->getCurrentFps())) == 0;
            if (res) {
                if (updatedValue) {
                    updateMltKeyframeValue(ptr, name, pos, finalKf.second, finalKf.first);
                }
                m_keyframeList.erase(oldPos);
                m_keyframeList[pos] = finalKf;
                invalidateRowCache();
                m_meta.hasPercentage = -1;
                if (updateView) {
                    if (updatedValue) {
                        Q_EMIT dataChanged(index(row), index(row), {PosRole, FrameRole, PercentPositionRole, ValueRole, NormalizedValueRole, DescriptionRole});
                    } else {
                        Q_EMIT dataChanged(index(row), index(row), {PosRole, FrameRole, PercentPositionRole});
                    }
                    if (!ptr->m_isAudio) {
                        // Trigger monitor refresh
                        pCore->refreshProjectItem(ptr->getOwnerId());
                    }
                }
                if (logUndo) {
                    if (!ptr->m_isAudio) {
                        pCore->invalidateItem(ptr->getOwnerId());
                    } else {
                        pCore->invalidateAudio(ptr->getOwnerId());
                    }
                }
            } else {
                qDebug() << "KF MOVE OP FAILED";
            }
        }
        return res;
    };
    bool res = local_redo();
    if (res) {
        UPDATE_UNDO_REDO(local_redo, local_undo, undo, redo);
    }
    return res;
}

bool KeyframeModel::moveKeyframe(int oldPos, int pos, bool logUndo)
{
    GenTime oPos(oldPos, pCore->getCurrentFps());
    GenTime nPos(pos, pCore->getCurrentFps());
    return moveKeyframe(oPos, nPos, QVariant(), logUndo);
}

bool KeyframeModel::offsetKeyframes(int oldPos, int pos, bool logUndo)
{
    if (oldPos == pos) return true;
    GenTime oldFrame(oldPos, pCore->getCurrentFps());
    if (m_keyframeList.count(oldFrame) == 0) {
        return false;
    }
    GenTime diff(pos - oldPos, pCore->getCurrentFps());
    QWriteLocker locker(&m_lock);
    Fun undo = []() { return true; };
    Fun redo = []() { return true; };
    QList<GenTime> times;
    for (const auto &m : m_keyframeList) {
        if (m.first < oldFrame) continue;
        times << m.first;
    }
    bool res = true;
    if (diff > GenTime()) {
        // Move to the right, start with last one to avoid collisions
        std::sort(times.rbegin(), times.rend());
    }
    for (const auto &t : std::as_const(times)) {
        // moveOneKeyframe, not the selection-aware moveKeyframe: with a
        // multi-selection the latter moved every selected keyframe on
        // each iteration.
        res = moveOneKeyframe(t, t + diff, QVariant(), logUndo, undo, redo) && res;
    }
    if (res && logUndo) {
        PUSH_UNDO(undo, redo, i18nc("@action", "Move keyframes"));
    }
    return res;
}

bool KeyframeModel::moveKeyframe(int oldPos, int pos, QVariant newVal, bool logUndo)
{
    GenTime oPos(oldPos, pCore->getCurrentFps());
    GenTime nPos(pos, pCore->getCurrentFps());
    return moveKeyframe(oPos, nPos, std::move(newVal), logUndo);
}

bool KeyframeModel::moveKeyframe(GenTime oldPos, GenTime pos, QVariant newVal, bool logUndo)
{
    QWriteLocker locker(&m_lock);
    if (m_keyframeList.count(oldPos) == 0) {
        return false;
    }
    if (oldPos == pos && !newVal.isValid()) return true;
    bool res = true;
    if (oldPos == pos) {
        if (m_paramType == ParamType::AnimatedRect || m_paramType == ParamType::AnimatedFakeRect || m_paramType == ParamType::AnimatedFakePoint ||
            m_paramType == ParamType::AnimatedPoint) {
            res = updateKeyframe(pos, newVal, logUndo);
        } else {
            // Calculate real value from normalized
            QVariant result = getNormalizedValue(newVal.toDouble());
            res = updateKeyframe(pos, result, logUndo);
        }
    } else {
        Fun undo = []() { return true; };
        Fun redo = []() { return true; };
        res = moveKeyframe(oldPos, pos, std::move(newVal), logUndo, undo, redo);
        if (res && logUndo) {
            PUSH_UNDO(undo, redo, i18nc("@action", "Move keyframe"));
        }
    }
    return res;
}

bool KeyframeModel::directUpdateKeyframe(GenTime pos, QVariant value, bool notify)
{
    QWriteLocker locker(&m_lock);
    if (m_keyframeList.count(pos) == 0) {
        return false;
    }
    KeyframeType::KeyframeEnum type = m_keyframeList[pos].first;
    auto operation = updateKeyframe_lambda(pos, type, std::move(value), notify, true);
    return operation();
}

bool KeyframeModel::updateKeyframe(GenTime pos, const QVariant &value, bool logUndo, Fun &undo, Fun &redo, bool update)
{
    QWriteLocker locker(&m_lock);
    if (m_keyframeList.count(pos) == 0) {
        return false;
    }
    KeyframeType::KeyframeEnum type = m_keyframeList[pos].first;
    QVariant oldValue = m_keyframeList[pos].second;
    // Check if keyframe is different
    if (m_paramType == ParamType::KeyframeParam || m_paramType == ParamType::ColorWheel) {
        if (qFuzzyCompare(oldValue.toDouble(), value.toDouble())) return true;
    }
    auto operation = updateKeyframe_lambda(pos, type, value, update, logUndo);
    auto reverse = updateKeyframe_lambda(pos, type, oldValue, update, logUndo);
    bool res = operation();
    if (res) {
        UPDATE_UNDO_REDO(operation, reverse, undo, redo);
    }
    return res;
}

bool KeyframeModel::updateKeyframe(int pos, double newVal, bool logUndo)
{
    const GenTime Pos(pos, pCore->getCurrentFps());
    QVariant realValue = getNormalizedValue(newVal);
    if (!realValue.isValid()) {
        return false;
    }
    return updateKeyframe(Pos, realValue, logUndo);
}

bool KeyframeModel::updateKeyframe(GenTime pos, QVariant value, bool logUndo)
{
    QWriteLocker locker(&m_lock);
    if (m_keyframeList.count(pos) == 0) {
        return false;
    }

    Fun undo = []() { return true; };
    Fun redo = []() { return true; };
    bool res = updateKeyframe(pos, value, logUndo, undo, redo);
    if (res && logUndo) {
        PUSH_UNDO(undo, redo, i18n("Update keyframe"));
    }
    return res;
}

// static
KeyframeType::KeyframeEnum KeyframeModel::convertFromMltType(mlt_keyframe_type type)
{
    // KeyframeEnum mirrors mlt_keyframe_type value for value (see
    // definitions.h), so every MLT type round-trips through the model
    // instead of collapsing to Linear on load. Only a value MLT itself
    // does not define falls back to Linear.
    switch (type) {
    case mlt_keyframe_linear:
    case mlt_keyframe_discrete:
    case mlt_keyframe_smooth: // == mlt_keyframe_smooth_loose in MLT
    case mlt_keyframe_smooth_natural:
    case mlt_keyframe_smooth_tight:
    case mlt_keyframe_sinusoidal_in:
    case mlt_keyframe_sinusoidal_out:
    case mlt_keyframe_sinusoidal_in_out:
    case mlt_keyframe_quadratic_in:
    case mlt_keyframe_quadratic_out:
    case mlt_keyframe_quadratic_in_out:
    case mlt_keyframe_cubic_in:
    case mlt_keyframe_cubic_out:
    case mlt_keyframe_cubic_in_out:
    case mlt_keyframe_quartic_in:
    case mlt_keyframe_quartic_out:
    case mlt_keyframe_quartic_in_out:
    case mlt_keyframe_quintic_in:
    case mlt_keyframe_quintic_out:
    case mlt_keyframe_quintic_in_out:
    case mlt_keyframe_exponential_in:
    case mlt_keyframe_exponential_out:
    case mlt_keyframe_exponential_in_out:
    case mlt_keyframe_circular_in:
    case mlt_keyframe_circular_out:
    case mlt_keyframe_circular_in_out:
    case mlt_keyframe_back_in:
    case mlt_keyframe_back_out:
    case mlt_keyframe_back_in_out:
    case mlt_keyframe_elastic_in:
    case mlt_keyframe_elastic_out:
    case mlt_keyframe_elastic_in_out:
    case mlt_keyframe_bounce_in:
    case mlt_keyframe_bounce_out:
    case mlt_keyframe_bounce_in_out:
        return static_cast<KeyframeType::KeyframeEnum>(static_cast<int>(type));
    default:
        return KeyframeType::Linear;
    }
}

bool KeyframeModel::updateKeyframeType(GenTime pos, int type, Fun &undo, Fun &redo)
{
    QWriteLocker locker(&m_lock);
    if (m_keyframeList.count(pos) == 0 || !typeMap.contains(mlt_keyframe_type(type))) {
        return false;
    }
    KeyframeType::KeyframeEnum oldType = m_keyframeList[pos].first;
    KeyframeType::KeyframeEnum newType = convertFromMltType(mlt_keyframe_type(type));
    QVariant value = m_keyframeList[pos].second;
    // Check if keyframe is different
    if (m_paramType == ParamType::KeyframeParam || m_paramType == ParamType::ColorWheel) {
        if (oldType == newType) return true;
    }
    auto operation = updateKeyframe_lambda(pos, newType, value, true, true);
    auto reverse = updateKeyframe_lambda(pos, oldType, value, true, true);
    bool res = operation();
    if (res) {
        UPDATE_UNDO_REDO(operation, reverse, undo, redo);
    }
    return res;
}

Fun KeyframeModel::updateKeyframe_lambda(GenTime pos, KeyframeType::KeyframeEnum type, const QVariant &value, bool notify, bool logUndo)
{
    QWriteLocker locker(&m_lock);
    return [this, pos, type, value, notify, logUndo]() {
        if (m_keyframeList.count(pos) == 0) {
            return false;
        }
        int row = static_cast<int>(std::distance(m_keyframeList.begin(), m_keyframeList.find(pos)));
        m_keyframeList[pos].first = type;
        m_keyframeList[pos].second = value;
        if (auto ptr = m_model.lock()) {
            loadParamMeta();
            updateMltKeyframeValue(ptr, m_meta.name, pos, value, type);
            if (notify && !ptr->m_isAudio) {
                // Trigger monitor refresh
                pCore->refreshProjectItem(ptr->getOwnerId());
            }
            if (logUndo) {
                if (!ptr->m_isAudio) {
                    pCore->invalidateItem(ptr->getOwnerId());
                } else {
                    pCore->invalidateAudio(ptr->getOwnerId());
                }
            }
        }
        if (notify) {
            Q_EMIT dataChanged(index(row), index(row), {ValueRole, NormalizedValueRole, TypeRole});
        }

        return true;
    };
}

void KeyframeModel::updateMltKeyframeValue(std::shared_ptr<AssetParameterModel> model, const QString &paramName, GenTime pos, QVariant value,
                                           KeyframeType::KeyframeEnum type)
{
    if (m_paramType == ParamType::Roto_spline) {
        // Rotoscoping keyframes cannot be edited with mlt functions, so rebuild all animation
        const QString animData = getAnimProperty();
        model->getAsset()->set(paramName.toLatin1().constData(), animData.toLatin1().constData());
        return;
    }
    if (m_paramType == ParamType::AnimatedRect || m_paramType == ParamType::AnimatedFakeRect || m_paramType == ParamType::AnimatedFakePoint ||
        m_paramType == ParamType::AnimatedPoint) {
        // Parse "x y w h [opacity]" as QStringView fields instead of
        // allocating a QStringList on every keyframe update (monitor
        // geometry drags fire this per mouse move) (a21). Field
        // semantics match split(' ') exactly, including empty fields
        // from repeated/trailing spaces converting to 0.
        const bool isRect = m_paramType == ParamType::AnimatedRect || m_paramType == ParamType::AnimatedFakeRect;
        const QString stored = value.toString();
        const QStringView view(stored);
        double fields[5] = {};
        int fieldCount = 0;
        qsizetype fieldStart = 0;
        while (true) {
            const qsizetype space = view.indexOf(QLatin1Char(' '), fieldStart);
            if (fieldCount < 5) {
                fields[fieldCount] = (space < 0 ? view.sliced(fieldStart) : view.sliced(fieldStart, space - fieldStart)).toDouble();
            }
            ++fieldCount;
            if (space < 0) {
                break;
            }
            fieldStart = space + 1;
        }
        mlt_rect rect = {std::numeric_limits<double>::min(), std::numeric_limits<double>::min(), std::numeric_limits<double>::min(),
                         std::numeric_limits<double>::min(), std::numeric_limits<double>::min()};
        rect.x = fields[0];
        if (fieldCount > 1) {
            rect.y = fields[1];
        }
        if (isRect) {
            if (fieldCount > 2) {
                rect.w = fields[2];
            }
            if (fieldCount > 3) {
                rect.h = fields[3];
            }
            if (fieldCount > 4 && loadParamMeta() && m_meta.opacity) {
                rect.o = fields[4];
            }
        }
        model->getAsset()->anim_set(paramName.toLatin1().constData(), rect, pos.frames(pCore->getCurrentFps()), -1, convertToMltType(type));
    } else if (m_paramType == ParamType::Color) {
        bool ok;
        unsigned int colorValue = value.toString().toUInt(&ok, 0);
        mlt_color mltColor = {uint8_t((colorValue >> 24) & 0xFF), uint8_t((colorValue >> 16) & 0xFF), uint8_t((colorValue >> 8) & 0xFF),
                              uint8_t((colorValue >> 0) & 0xFF)};
        model->getAsset()->anim_set(paramName.toLatin1().constData(), mltColor, pos.frames(pCore->getCurrentFps()), -1, convertToMltType(type));
    } else {
        // double param value
        bool ok;
        double dVal = value.toDouble(&ok);
        if (ok) {
            model->getAsset()->anim_set(paramName.toLatin1().constData(), dVal, pos.frames(pCore->getCurrentFps()), -1, convertToMltType(type));
        }
    }
}

Fun KeyframeModel::addKeyframe_lambda(GenTime pos, KeyframeType::KeyframeEnum type, const QVariant &value, bool notify)
{
    QWriteLocker locker(&m_lock);
    return [this, notify, pos, type, value]() {
        if (m_keyframeList.count(pos) > 0) {
            return false;
        }
        // We determine the row of the newly added marker
        auto insertionIt = m_keyframeList.lower_bound(pos);
        int insertionRow = static_cast<int>(m_keyframeList.size());
        if (insertionIt != m_keyframeList.end()) {
            insertionRow = static_cast<int>(std::distance(m_keyframeList.begin(), insertionIt));
        }
        if (notify) beginInsertRows(QModelIndex(), insertionRow, insertionRow);
        m_keyframeList[pos].first = type;
        m_keyframeList[pos].second = value;
        invalidateRowCache();
        m_meta.hasPercentage = -1;
        if (auto ptr = m_model.lock()) {
            loadParamMeta();
            updateMltKeyframeValue(ptr, m_meta.name, pos, value, type);
            if (notify) {
                if (!ptr->m_isAudio) {
                    // Trigger monitor refresh
                    pCore->refreshProjectItem(ptr->getOwnerId());
                    pCore->invalidateItem(ptr->getOwnerId());
                } else {
                    pCore->invalidateAudio(ptr->getOwnerId());
                }
            }
        }
        if (notify) {
            endInsertRows();
        }

        return true;
    };
}

Fun KeyframeModel::deleteKeyframe_lambda(GenTime pos, bool notify)
{
    QWriteLocker locker(&m_lock);
    return [this, pos, notify]() {
        if (m_keyframeList.count(pos) == 0) {
            return false;
        }
        // Q_ASSERT(pos != GenTime()); // cannot delete initial point
        int row = static_cast<int>(std::distance(m_keyframeList.begin(), m_keyframeList.find(pos)));
        if (notify) beginRemoveRows(QModelIndex(), row, row);
        m_keyframeList.erase(pos);
        invalidateRowCache();
        m_meta.hasPercentage = -1;
        if (auto ptr = m_model.lock()) {
            loadParamMeta();
            const QString &paramName = m_meta.name;
            Mlt::Animation anim = ptr->getAsset()->get_animation(paramName.toLatin1().constData());
            anim.remove(pos.frames(pCore->getCurrentFps()));
            if (notify) {
                if (!ptr->m_isAudio) {
                    // Trigger monitor refresh
                    pCore->refreshProjectItem(ptr->getOwnerId());
                    pCore->invalidateItem(ptr->getOwnerId());
                } else {
                    pCore->invalidateAudio(ptr->getOwnerId());
                }
            }
        }
        if (notify) endRemoveRows();
        return true;
    };
}

QHash<int, QByteArray> KeyframeModel::roleNames() const
{
    QHash<int, QByteArray> roles;
    roles[PosRole] = "position";
    roles[FrameRole] = "frame";
    roles[TypeRole] = "type";
    roles[ValueRole] = "value";
    roles[SelectedRole] = "selected";
    roles[ActiveRole] = "active";
    roles[PercentPositionRole] = "percentPosition";
    roles[NormalizedValueRole] = "normalizedValue";
    roles[MoveOnlyRole] = "moveOnly";
    roles[DescriptionRole] = "description";
    return roles;
}

QVariant KeyframeModel::data(const QModelIndex &index, int role) const
{
    READ_LOCK();
    if (index.row() < 0 || index.row() >= static_cast<int>(m_keyframeList.size()) || !index.isValid()) {
        return QVariant();
    }
    auto it = iteratorAtRow(index.row());
    switch (role) {
    case Qt::DisplayRole:
    case Qt::EditRole:
    case ValueRole:
        if (m_paramType == ParamType::Roto_spline) {
            return 0;
        }
        return it->second.second;
    case MoveOnlyRole: {
        if (m_paramType == ParamType::Roto_spline) {
            return true;
        }
        return false;
    }
    case NormalizedValueRole: {
        Q_ASSERT(m_index.isValid());
        if (m_paramType == ParamType::AnimatedRect || m_paramType == ParamType::AnimatedFakeRect) {
            const QString &data = it->second.second.toString();
            bool ok;
            double converted = data.section(QLatin1Char(' '), -1).toDouble(&ok);
            if (!ok) {
                qDebug() << "QLocale: Could not convert animated rect opacity" << data;
            }
            return converted;
        }
        if (m_paramType == ParamType::Roto_spline) {
            return 0.5;
        }
        double val = it->second.second.toDouble();
        if (loadParamMeta()) {
            const double min = m_meta.min;
            const double max = m_meta.max;
            const double factor = m_meta.factor;
            const double norm = m_meta.norm;
            const int logRole = m_meta.logRole;
            double linear = val * factor;
            if (logRole == -1) {
                // Logarythmic scale
                // transform current value to 0..1 scale. Clamp the ratio:
                // a value beyond the range made pow(negative, 0.6) = NaN,
                // which then poisoned the curve editor / QML bindings.
                if (linear >= norm) {
                    const double denom = max * factor - norm;
                    double scaled = qFuzzyIsNull(denom) ? 0. : qBound(0., (linear - norm) / denom, 1.);
                    return 0.5 + pow(scaled, 0.6) * 0.5;
                }
                const double denom = min * factor - norm;
                double scaled = qFuzzyIsNull(denom) ? 0. : qBound(0., (linear - norm) / denom, 1.);
                // Log scale
                return 0.5 - pow(scaled, 0.6) * 0.5;
            }
            if (qFuzzyCompare(max, min)) {
                return 0.;
            }
            return (linear - min) / (max - min);
        }
        return 1;
    }
    case PosRole:
        return it->first.seconds();
    case FrameRole:
    case Qt::UserRole:
        return it->first.frames(pCore->getCurrentFps());
    case TypeRole:
        return QVariant::fromValue<KeyframeType::KeyframeEnum>(it->second.first);
    case DescriptionRole: {
        const QString typeName = KeyframeTypeName.value(it->second.first, i18n("Custom interpolation"));
        if (m_paramType == ParamType::Roto_spline || it->second.second.isNull()) {
            return typeName;
        } else {
            return QStringLiteral("%1\n%2").arg(typeName, visibleValue(it->second.second));
        }
    }
    break;
    case SelectedRole:
        if (auto ptr = m_model.lock()) {
            return ptr->m_selectedKeyframes.contains(index.row());
        }
        break;
    case ActiveRole:
        if (auto ptr = m_model.lock()) {
            return ptr->m_activeKeyframe == index.row();
        }
        break;
    case PercentPositionRole:
        if (auto ptr = m_model.lock()) {
            const int duration = ptr->data(m_index, AssetParameterModel::ParentDurationRole).toInt();
            if (duration <= 0) {
                return 0.;
            }
            return double(it->first.frames(pCore->getCurrentFps()) - ptr->data(m_index, AssetParameterModel::ParentInRole).toInt()) / duration;
        }
        return 0;
    default:
        qWarning() << "==== REQUESTING INCORRECT DATA TYPE FOR KEYFRAMEMODEL: " << role;
        break;
    }
    return QVariant();
}

int KeyframeModel::rowCount(const QModelIndex &parent) const
{
    READ_LOCK();
    if (parent.isValid()) return 0;
    return static_cast<int>(m_keyframeList.size());
}

bool KeyframeModel::singleKeyframe() const
{
    READ_LOCK();
    return m_keyframeList.size() <= 1;
}

Keyframe KeyframeModel::getKeyframe(const GenTime &pos, bool *ok) const
{
    READ_LOCK();
    auto it = m_keyframeList.find(pos);
    if (it == m_keyframeList.cend()) {
        // return empty marker
        *ok = false;
        return {GenTime(), KeyframeType::Linear};
    }
    *ok = true;
    return {pos, it->second.first};
}

Keyframe KeyframeModel::getNextKeyframe(const GenTime &pos, bool *ok) const
{
    auto it = m_keyframeList.upper_bound(pos);
    if (it == m_keyframeList.end()) {
        // return empty marker
        *ok = false;
        return {GenTime(), KeyframeType::Linear};
    }
    *ok = true;
    return {(*it).first, (*it).second.first};
}

Keyframe KeyframeModel::getPrevKeyframe(const GenTime &pos, bool *ok) const
{
    auto it = m_keyframeList.lower_bound(pos);
    if (it == m_keyframeList.begin()) {
        // return empty marker
        *ok = false;
        return {GenTime(), KeyframeType::Linear};
    }
    --it;
    *ok = true;
    return {(*it).first, (*it).second.first};
}

Keyframe KeyframeModel::getClosestKeyframe(const GenTime &pos, bool *ok) const
{
    // One lower_bound gives exact/next, and prev is its predecessor.
    auto next = m_keyframeList.lower_bound(pos);
    if (next != m_keyframeList.cend() && next->first == pos) {
        *ok = true;
        return {pos, next->second.first};
    }
    const bool hasNext = next != m_keyframeList.cend();
    const bool hasPrev = next != m_keyframeList.cbegin();
    *ok = hasNext || hasPrev;
    if (hasNext && hasPrev) {
        auto prev = next;
        --prev;
        const double fps = pCore->getCurrentFps();
        const int posFrame = pos.frames(fps);
        if (qAbs(next->first.frames(fps) - posFrame) < qAbs(prev->first.frames(fps) - posFrame)) {
            return {next->first, next->second.first};
        }
        return {prev->first, prev->second.first};
    } else if (hasNext) {
        return {next->first, next->second.first};
    } else if (hasPrev) {
        auto prev = next;
        --prev;
        return {prev->first, prev->second.first};
    }
    // return empty marker
    return {GenTime(), KeyframeType::Linear};
}

bool KeyframeModel::hasKeyframe(int frame) const
{
    return hasKeyframe(GenTime(frame, pCore->getCurrentFps()));
}
bool KeyframeModel::hasKeyframe(const GenTime &pos) const
{
    READ_LOCK();
    return m_keyframeList.find(pos) != m_keyframeList.cend();
}

bool KeyframeModel::removeAllKeyframes(Fun &undo, Fun &redo)
{
    QWriteLocker locker(&m_lock);
    int kfrCount = int(m_keyframeList.size()) - 1;
    // Clear selection
    if (auto ptr = m_model.lock()) {
        ptr->m_selectedKeyframes = {};
        if (ptr->m_activeKeyframe > 0) {
            ptr->m_activeKeyframe = -1;
        }
    }
    if (kfrCount <= 0) {
        // Nothing to do
        return true;
    }
    // we trigger only one global remove/insertrow event
    Fun update_redo_start = [this, kfrCount]() {
        beginRemoveRows(QModelIndex(), 1, kfrCount);
        return true;
    };
    Fun update_redo_end = [this]() {
        endRemoveRows();
        return true;
    };
    Fun update_undo_start = [this, kfrCount]() {
        beginInsertRows(QModelIndex(), 1, kfrCount);
        return true;
    };
    Fun update_undo_end = [this]() {
        endInsertRows();
        return true;
    };
    // Local chains: accumulating directly into the caller's undo made the
    // failure path roll back operations that predated this call, and the
    // beginInsertRows lambda ended up executing *after* the keyframes were
    // re-added (undo chains run newest-first), violating the Qt model
    // contract. Front-push the insert start so undo is begin -> re-add ->
    // end, mirroring redo.
    Fun local_undo = []() { return true; };
    Fun local_redo = []() { return true; };
    PUSH_LAMBDA(update_redo_start, local_redo);
    QList<GenTime> all_pos = getKeyframePos();
    update_redo_start();
    bool first = true;
    for (const auto &pos : std::as_const(all_pos)) {
        if (first) { // skip first point
            first = false;
            continue;
        }
        if (!removeKeyframe(pos, local_undo, local_redo, false)) {
            local_undo();
            update_redo_end();
            return false;
        }
    }
    update_redo_end();
    PUSH_LAMBDA(update_redo_end, local_redo);
    PUSH_FRONT_LAMBDA(update_undo_start, local_undo);
    PUSH_LAMBDA(update_undo_end, local_undo);
    UPDATE_UNDO_REDO(local_redo, local_undo, undo, redo);
    return true;
}

bool KeyframeModel::removeAllKeyframes()
{
    QWriteLocker locker(&m_lock);
    Fun undo = []() { return true; };
    Fun redo = []() { return true; };
    bool res = removeAllKeyframes(undo, redo);
    if (res) {
        PUSH_UNDO(undo, redo, i18n("Delete all keyframes"));
    }
    return res;
}

QString KeyframeModel::getAnimProperty() const
{
    if (m_paramType == ParamType::Roto_spline) {
        return getRotoProperty();
    }
    Mlt::Properties mlt_prop;
    if (auto ptr = m_model.lock()) {
        ptr->passProperties(mlt_prop);
    }
    int ix = 0;
    bool first = true;
    std::shared_ptr<Mlt::Animation> anim(nullptr);
    for (const auto &keyframe : m_keyframeList) {
        switch (m_paramType) {
        case ParamType::AnimatedRect:
        case ParamType::AnimatedFakeRect:
        case ParamType::AnimatedPoint:
        case ParamType::AnimatedFakePoint:
        case ParamType::Color:
            mlt_prop.anim_set("key", keyframe.second.second.toString().toUtf8().constData(), keyframe.first.frames(pCore->getCurrentFps()));
            break;
        default: {
            double value = keyframe.second.second.toDouble();
            if (!std::isfinite(value)) {
                value = 0.;
            }
            mlt_prop.anim_set("key", value, keyframe.first.frames(pCore->getCurrentFps()));
            break;
        }
        }
        if (first) {
            anim.reset(mlt_prop.get_anim("key"));
            first = false;
        }
        if (anim && ix < anim->key_count()) {
            anim->key_set_type(ix, convertToMltType(keyframe.second.first));
        }
        ix++;
    }
    QString ret;
    if (anim) {
        char *cut = anim->serialize_cut();
        ret = QString(cut);
        free(cut);
    }
    return ret;
}

QString KeyframeModel::getRotoProperty() const
{
    QJsonDocument doc;
    if (auto ptr = m_model.lock()) {
        const int in = ptr->data(m_index, AssetParameterModel::ParentInRole).toInt();
        const int out = in + ptr->data(m_index, AssetParameterModel::ParentDurationRole).toInt();
        // Keys are zero-padded so they sort numerically as JSON strings.
        // Width from the largest frame actually written (out can be <= 0
        // for a zero-duration parent, where log10(out) was -inf/nan and
        // converting it to int is undefined behaviour).
        int maxFrame = qMax(out, 0);
        for (const auto &keyframe : m_keyframeList) {
            maxFrame = qMax(maxFrame, keyframe.first.frames(pCore->getCurrentFps()));
        }
        const int width = QString::number(maxFrame).size();
        QVariantMap map;
        for (const auto &keyframe : m_keyframeList) {
            map.insert(QString::number(keyframe.first.frames(pCore->getCurrentFps())).rightJustified(width, '0'), keyframe.second.second);
        }
        doc = QJsonDocument::fromVariant(map);
    }
    return doc.toJson();
}

void KeyframeModel::parseAnimProperty(const QString &prop, int in, int out, Fun &undo, Fun &redo)
{
    QSignalBlocker bk(this);
    auto ptr = m_model.lock();
    if (!ptr) {
        return;
    }
    Mlt::Properties *mlt_prop = ptr->getAsset();
    const QByteArray paramName = ptr->data(m_index, AssetParameterModel::NameRole).toString().toUtf8();
    // An empty prop means "re-read the MLT property" (refresh()). Snapshot
    // it first: rebuilding the model deletes MLT animation keys, so parsing
    // the live property after clearing would lose every keyframe but the
    // first. Previously refresh() never removed anything, so keyframes
    // deleted by a preset/parameter change (or its undo) stayed in the
    // model as phantoms and were written back on the next modification.
    QString effectiveProp = prop;
    if (effectiveProp.isEmpty()) {
        const char *current = mlt_prop->get(paramName.constData());
        effectiveProp = current != nullptr ? QString::fromUtf8(current) : QString();
        if (effectiveProp.isEmpty()) {
            // Nothing stored in MLT: keep the current model rather than
            // dropping it to zero keyframes.
            return;
        }
    }
    const bool hadKeyframes = !m_keyframeList.empty();
    const GenTime keptPos = hadKeyframes ? m_keyframeList.begin()->first : GenTime();
    removeAllKeyframes(undo, redo);
    mlt_prop->set(paramName.constData(), effectiveProp.toUtf8().constData());

    if (out <= in) {
        in = ptr->data(m_index, AssetParameterModel::RelativePosRole).toBool() ? 0 : ptr->data(m_index, AssetParameterModel::ParentInRole).toInt();
        out = ptr->data(m_index, AssetParameterModel::ParentDurationRole).toInt();
    }
    const bool useOpacity =
        m_paramType == ParamType::AnimatedRect || m_paramType == ParamType::AnimatedFakeRect ? ptr->data(m_index, AssetParameterModel::OpacityRole).toBool() : false;

    // This is a fake query to force the animation to be parsed
    (void)mlt_prop->anim_get_double(paramName.constData(), 0, in + out);
    Mlt::Animation anim = mlt_prop->get_animation(paramName.constData());
    const bool useDefaultType = !effectiveProp.contains(QLatin1Char('='));
    const bool hasPercentage = effectiveProp.contains(QLatin1Char('%'));
    mlt_profile profile = static_cast<mlt_profile>(mlt_prop->get_data("_profile"));
    // Percentage rects need the profile size; a detached/cloned asset may
    // not carry _profile, and dereferencing it crashed the load.
    const QSize profileSize = profile != nullptr ? QSize(profile->width, profile->height) : pCore->getCurrentFrameSize();
    QSet<int> parsedFrames;
    int firstFrame = 0;
    for (int i = 0; i < anim.key_count(); ++i) {
        int frame = 0;
        mlt_keyframe_type type = mlt_keyframe_linear;
        anim.key_get(i, frame, type);
        if (i == 0) {
            firstFrame = frame;
        }
        parsedFrames.insert(frame);
        if (useDefaultType) {
            // TODO: use a default user defined type
            type = mlt_keyframe_linear;
        }
        QVariant value;
        switch (m_paramType) {
        case ParamType::AnimatedRect:
        case ParamType::AnimatedFakeRect: {
            mlt_rect rect = mlt_prop->anim_get_rect(paramName.constData(), frame);
            if (hasPercentage) {
                rect.x *= profileSize.width();
                rect.w *= profileSize.width();
                rect.y *= profileSize.height();
                rect.h *= profileSize.height();
            }
            if (useOpacity) {
                value = QVariant(
                    QStringLiteral("%1 %2 %3 %4 %5").arg(qRound(rect.x)).arg(qRound(rect.y)).arg(qRound(rect.w)).arg(qRound(rect.h)).arg(rect.o, 0, 'f'));
            } else {
                value = QVariant(QStringLiteral("%1 %2 %3 %4").arg(qRound(rect.x)).arg(qRound(rect.y)).arg(qRound(rect.w)).arg(qRound(rect.h)));
            }
            break;
        }
        case ParamType::AnimatedPoint:
        case ParamType::AnimatedFakePoint: {
            mlt_rect rect = mlt_prop->anim_get_rect(paramName.constData(), frame);
            if (hasPercentage) {
                rect.x *= profileSize.width();
                rect.y *= profileSize.height();
            }
            // arg(double) keeps only 6 significant digits: point
            // coordinates degraded on every load/save cycle.
            value = QVariant(QStringLiteral("%1 %2").arg(rect.x, 0, 'g', 10).arg(rect.y, 0, 'g', 10));
            break;
        }
        case ParamType::Color: {
            mlt_color mltColor = mlt_prop->anim_get_color(paramName.constData(), frame);
            QColor color(mltColor.r, mltColor.g, mltColor.b, mltColor.a);
            value = QVariant(QColorUtils::colorToString(color, true));
            break;
        }
        default:
            value = QVariant(mlt_prop->anim_get_double(paramName.constData(), frame));
            break;
        }
        if (i == 0 && frame > in) {
            // Always add a keyframe at start pos
            addKeyframe(GenTime(in, pCore->getCurrentFps()), convertFromMltType(type), value, false, undo, redo);
        } else if (frame == in && hasKeyframe(GenTime(in, pCore->getCurrentFps()))) {
            // First keyframe already exists, adjust its value. (This used
            // GenTime(in), which is in *seconds*, not frames.)
            updateKeyframe(GenTime(frame, pCore->getCurrentFps()), value, false, undo, redo, false);
            continue;
        }
        addKeyframe(GenTime(frame, pCore->getCurrentFps()), convertFromMltType(type), value, false, undo, redo);
    }
    if (hadKeyframes && anim.key_count() > 0) {
        // removeAllKeyframes() keeps the initial keyframe. If it is not
        // part of the parsed animation (and was not reused as the start
        // keyframe above), it is a phantom from the previous value.
        const int keptFrame = keptPos.frames(pCore->getCurrentFps());
        const bool reusedAsStart = firstFrame > in && keptFrame == in;
        if (!parsedFrames.contains(keptFrame) && !reusedAsStart) {
            removeKeyframe(keptPos, undo, redo, false, false, true);
        }
    }
    // Selection/active indexes refer to the previous list.
    const int count = static_cast<int>(m_keyframeList.size());
    ptr->m_selectedKeyframes.erase(std::remove_if(ptr->m_selectedKeyframes.begin(), ptr->m_selectedKeyframes.end(),
                                                  [count](int ix) { return ix < 0 || ix >= count; }),
                                   ptr->m_selectedKeyframes.end());
    if (ptr->m_activeKeyframe >= count) {
        ptr->m_activeKeyframe = -1;
    }
}

void KeyframeModel::resetAnimProperty(const QString &prop)
{
    Fun undo = []() { return true; };
    Fun redo = []() { return true; };
    parseAnimProperty(prop, -1, -1, undo, redo);

    QString effectName;
    if (auto ptr = m_model.lock()) {
        effectName = ptr->data(m_index, Qt::DisplayRole).toString();
    } else {
        effectName = i18n("effect");
    }
    Fun update_local = [this]() {
        if (!m_keyframeList.empty()) {
            Q_EMIT dataChanged(index(0), index(int(m_keyframeList.size()) - 1), {});
        }
        Q_EMIT refreshModel();
        return true;
    };
    update_local();
    PUSH_LAMBDA(update_local, undo);
    PUSH_LAMBDA(update_local, redo);
    PUSH_UNDO(undo, redo, i18n("Reset %1", effectName));
}

void KeyframeModel::parseRotoProperty(const QString &prop)
{
    QJsonParseError jsonError;
    QJsonDocument doc = QJsonDocument::fromJson(prop.toUtf8(), &jsonError);
    QVariant data = doc.toVariant();
    if (!data.canConvert<QVariantMap>()) {
        // Invalid/empty document: keep the current keyframes instead of
        // silently clearing the model (the MLT property still holds the
        // old JSON, so model and property would diverge).
        if (!prop.trimmed().isEmpty()) {
            qWarning() << "Ignoring invalid rotoscoping keyframe data:" << jsonError.errorString();
        }
        return;
    }
    // Rebuild exactly: previously this only added/updated, so keyframes
    // removed by a parameter change or its undo stayed as phantoms.
    // Non-numeric keys used to collapse onto frame 0 via toInt().
    std::map<GenTime, std::pair<KeyframeType::KeyframeEnum, QVariant>> rebuilt;
    const QMap<QString, QVariant> map = data.toMap();
    for (auto i = map.constBegin(); i != map.constEnd(); ++i) {
        bool ok = false;
        const int frame = i.key().toInt(&ok);
        if (!ok || frame < 0) {
            qWarning() << "Ignoring rotoscoping keyframe with invalid frame:" << i.key();
            continue;
        }
        rebuilt[GenTime(frame, pCore->getCurrentFps())] = {KeyframeType::Linear, i.value()};
    }
    m_keyframeList = std::move(rebuilt);
    if (auto ptr = m_model.lock()) {
        const int count = static_cast<int>(m_keyframeList.size());
        ptr->m_selectedKeyframes.erase(std::remove_if(ptr->m_selectedKeyframes.begin(), ptr->m_selectedKeyframes.end(),
                                                      [count](int ix) { return ix < 0 || ix >= count; }),
                                       ptr->m_selectedKeyframes.end());
        if (ptr->m_activeKeyframe >= count) {
            ptr->m_activeKeyframe = -1;
        }
    } else {
        // Empty doc, clear all keyframes
        m_keyframeList.clear();
        invalidateRowCache();
    }
}

QVariant KeyframeModel::getInterpolatedValue(int p) const
{
    auto pos = GenTime(p, pCore->getCurrentFps());
    return getInterpolatedValue(pos);
}

QVariant KeyframeModel::updateInterpolated(const QVariant &interpValue, double val)
{
    QString result = interpValue.toString();
    // Fast path (a21): normal single-space geometry string -- replace
    // the last field in place instead of split()+join(). Anything
    // with repeated/leading/trailing spaces keeps the exact
    // SkipEmptyParts split/join semantics below.
    const qsizetype lastSpace = result.lastIndexOf(QLatin1Char(' '));
    if (lastSpace > 0 && lastSpace < result.size() - 1 && !result.contains(QStringLiteral("  "))) {
        result.truncate(lastSpace + 1);
        result.append(QString::number(val, 'f', 10));
        return result;
    }
    QStringList vals = result.split(QLatin1Char(' '), Qt::SkipEmptyParts);
    if (vals.size() < 2) {
        // Not a rect/point value: replacing its only component would store
        // a bare number where a geometry string is expected.
        return interpValue;
    }
    vals[vals.size() - 1] = QString::number(val, 'f', 10);
    return vals.join(QLatin1Char(' '));
}

QVariant KeyframeModel::getNormalizedValue(double newVal) const
{
    if (loadParamMeta()) {
        double min = m_meta.min;
        double max = m_meta.max;
        if (qFuzzyIsNull(min) && qFuzzyIsNull(max)) {
            min = 0.;
            max = 1.;
        }
        const double factor = m_meta.factor;
        const double norm = m_meta.norm;
        const int logRole = m_meta.logRole;
        if (qFuzzyIsNull(factor) || !std::isfinite(newVal)) {
            return QVariant();
        }
        double realValue;
        if (logRole == -1) {
            // Logarythmic scale: only defined for normalized [0,1]; outside
            // it pow(negative, 10/6) is NaN and got stored as the value.
            const double clamped = qBound(0., newVal, 1.);
            if (clamped >= 0.5) {
                realValue = norm + pow(2 * (clamped - 0.5), 10.0 / 6) * (max / factor - norm);
            } else {
                realValue = norm - pow(2 * (0.5 - clamped), 10.0 / 6) * (norm - min / factor);
            }
        } else {
            realValue = (newVal * (max - min) + min) / factor;
        }
        if (!std::isfinite(realValue)) {
            return QVariant();
        }
        return QVariant(realValue);
    }
    return QVariant();
}

QVariant KeyframeModel::getInterpolatedValue(const GenTime &pos) const
{
    auto exact = m_keyframeList.find(pos);
    if (exact != m_keyframeList.cend()) {
        return exact->second.second;
    }
    if (m_keyframeList.empty()) {
        return QVariant();
    }
    if (m_paramType == ParamType::Roto_spline) {
        // interpolate
        auto next = m_keyframeList.upper_bound(pos);
        if (next == m_keyframeList.cbegin()) {
            return (m_keyframeList.cbegin())->second.second;
        }
        if (next == m_keyframeList.cend()) {
            auto it = m_keyframeList.cend();
            --it;
            return it->second.second;
        }
        auto prev = next;
        --prev;

        const QSize frame = pCore->getCurrentFrameSize();
        const QList<BPoint> p1 = RotoHelper::getPoints(prev->second.second, frame);
        const QList<BPoint> p2 = RotoHelper::getPoints(next->second.second, frame);
        // relPos should be in [0,1]:
        // - equal to 0 on prev keyframe
        // - equal to 1 on next keyframe
        qreal relPos = 0;
        const int spanFrames = (next->first - prev->first).frames(pCore->getCurrentFps());
        if (spanFrames > 0) {
            relPos = qBound(0., (pos.frames(pCore->getCurrentFps()) - prev->first.frames(pCore->getCurrentFps())) / qreal(spanFrames), 1.);
        }
        if (frame.width() <= 0 || frame.height() <= 0) {
            return prev->second.second;
        }
        const int count = qMin(p1.count(), p2.count());
        QList<QVariant> vlist;
        vlist.reserve(count);
        for (int i = 0; i < count; ++i) {
            QList<QVariant> pl;
            pl.reserve(3);
            for (int j = 0; j < 3; ++j) {
                // Same lerp as QLineF(p1, p2).pointAt(relPos), without the object.
                const QPointF a = p1.at(i)[j];
                const QPointF b = p2.at(i)[j];
                const QPointF bp = (a != b) ? QPointF(a.x() + (b.x() - a.x()) * relPos, a.y() + (b.y() - a.y()) * relPos) : a;
                QList<QVariant> xy;
                xy.reserve(2);
                xy.append(QVariant(bp.x() / frame.width()));
                xy.append(QVariant(bp.y() / frame.height()));
                pl.append(QVariant(xy));
            }
            vlist.append(QVariant(pl));
        }
        return vlist;
    }

    if (auto ptr = m_model.lock(); ptr && loadParamMeta()) {
        const char *paramName = m_meta.nameUtf8.constData();
        const int framePos = pos.frames(pCore->getCurrentFps());
        if (m_paramType == ParamType::KeyframeParam || m_paramType == ParamType::ColorWheel) {
            // This is a fake query to force the animation to be parsed
            return QVariant(ptr->getAsset()->anim_get_double(paramName, framePos));
        } else if ((m_paramType == ParamType::AnimatedRect || m_paramType == ParamType::AnimatedFakeRect || m_paramType == ParamType::AnimatedFakePoint ||
                    m_paramType == ParamType::AnimatedPoint)) {
            mlt_rect rect = ptr->getAsset()->anim_get_rect(paramName, framePos);
            if (m_meta.hasPercentage < 0) {
                const char *animString = ptr->getAsset()->get(paramName);
                m_meta.hasPercentage = (animString && std::strchr(animString, '%')) ? 1 : 0;
            }
            if (m_meta.hasPercentage == 1) {
                // Percentage format
                const QSize profileSize = pCore->getCurrentFrameSize();
                rect.x *= profileSize.width();
                rect.y *= profileSize.height();
                rect.w *= profileSize.width();
                rect.h *= profileSize.height();
            }
            if (m_paramType == ParamType::AnimatedFakePoint || m_paramType == ParamType::AnimatedPoint) {
                const QString res = QStringLiteral("%1 %2").arg(rect.x, 0, 'g', 10).arg(rect.y, 0, 'g', 10);
                return QVariant(res);
            }
            // Rect or FakeRect
            QString res = QStringLiteral("%1 %2 %3 %4").arg(int(rect.x)).arg(int(rect.y)).arg(int(rect.w)).arg(int(rect.h));
            if (m_meta.opacity) {
                res.append(QStringLiteral(" %1").arg(QString::number(rect.o, 'f')));
            }
            return QVariant(res);
        } else if (m_paramType == ParamType::Color) {
            mlt_color mltColor = ptr->getAsset()->anim_get_color(paramName, framePos);
            const QColor color(mltColor.r, mltColor.g, mltColor.b, mltColor.a);
            return QVariant(QColorUtils::colorToString(color, true));
        }
    }
    return QVariant();
}

namespace {
// Tokenize the first @p maxTokens space-separated fields of a stored keyframe
// value ("x y w h [opacity]") as views, without allocating a QStringList of
// QStrings. Returns how many tokens were found. Callers convert with
// QStringView::toInt()/toDouble(), preserving the exact conversion semantics
// (including 0 for invalid tokens) of the old split() based parsing.
// @p value must outlive the returned views.
int tokenizeStoredValue(const QString &value, QStringView *out, int maxTokens)
{
    const QStringView view(value);
    int count = 0;
    qsizetype start = 0;
    while (count < maxTokens && start < view.size()) {
        while (start < view.size() && view.at(start) == QLatin1Char(' ')) {
            ++start;
        }
        if (start >= view.size()) {
            break;
        }
        qsizetype end = view.indexOf(QLatin1Char(' '), start);
        if (end < 0) {
            end = view.size();
        }
        out[count++] = view.sliced(start, end - start);
        start = end + 1;
    }
    return count;
}
} // namespace

bool KeyframeModel::getInterpolatedRect(int pos, QRect &rect, double &opacity) const
{
    rect = QRect();
    opacity = -1;
    const GenTime time(pos, pCore->getCurrentFps());
    const auto exact = m_keyframeList.find(time);
    if (exact != m_keyframeList.cend()) {
        const QString stored = exact->second.second.toString();
        QStringView vals[5];
        const int count = tokenizeStoredValue(stored, vals, 5);
        if (count < 4) {
            return false;
        }
        rect = QRect(vals[0].toInt(), vals[1].toInt(), vals[2].toInt(), vals[3].toInt());
        if (count > 4) {
            opacity = vals[4].toDouble();
        }
        return true;
    }
    if (m_keyframeList.empty()) {
        return false;
    }
    auto ptr = m_model.lock();
    if (!ptr || !loadParamMeta()) {
        return false;
    }
    // ParamMeta (gui a15) already caches name/opacity/'%' format; the typed
    // getters used to re-fetch NameRole + OpacityRole and rescan the whole
    // animation string for '%' on every playback frame.
    const char *paramName = m_meta.nameUtf8.constData();
    mlt_rect mltRect = ptr->getAsset()->anim_get_rect(paramName, pos);
    if (m_meta.hasPercentage < 0) {
        const char *rawValue = ptr->getAsset()->get(paramName);
        m_meta.hasPercentage = (rawValue != nullptr && std::strchr(rawValue, '%') != nullptr) ? 1 : 0;
    }
    if (m_meta.hasPercentage == 1) {
        // Percentage format
        const QSize profileSize = pCore->getCurrentFrameSize();
        mltRect.x *= profileSize.width();
        mltRect.y *= profileSize.height();
        mltRect.w *= profileSize.width();
        mltRect.h *= profileSize.height();
    }
    rect = QRect(int(mltRect.x), int(mltRect.y), int(mltRect.w), int(mltRect.h));
    if (m_meta.opacity) {
        opacity = mltRect.o;
    }
    return true;
}

bool KeyframeModel::getInterpolatedPoint(int pos, QPointF &point) const
{
    point = QPointF();
    const GenTime time(pos, pCore->getCurrentFps());
    const auto exact = m_keyframeList.find(time);
    if (exact != m_keyframeList.cend()) {
        const QString stored = exact->second.second.toString();
        QStringView vals[2];
        if (tokenizeStoredValue(stored, vals, 2) < 2) {
            return false;
        }
        point = QPointF(vals[0].toDouble(), vals[1].toDouble());
        return true;
    }
    if (m_keyframeList.empty()) {
        return false;
    }
    auto ptr = m_model.lock();
    if (!ptr || !loadParamMeta()) {
        return false;
    }
    const char *paramName = m_meta.nameUtf8.constData();
    mlt_rect mltRect = ptr->getAsset()->anim_get_rect(paramName, pos);
    if (m_meta.hasPercentage < 0) {
        const char *rawValue = ptr->getAsset()->get(paramName);
        m_meta.hasPercentage = (rawValue != nullptr && std::strchr(rawValue, '%') != nullptr) ? 1 : 0;
    }
    if (m_meta.hasPercentage == 1) {
        // Percentage format
        const QSize profileSize = pCore->getCurrentFrameSize();
        mltRect.x *= profileSize.width();
        mltRect.y *= profileSize.height();
    }
    point = QPointF(mltRect.x, mltRect.y);
    return true;
}

bool KeyframeModel::getInterpolatedColor(int pos, QColor &color) const
{
    color = QColor();
    const GenTime time(pos, pCore->getCurrentFps());
    const auto exact = m_keyframeList.find(time);
    if (exact != m_keyframeList.cend()) {
        color = QColorUtils::stringToColor(exact->second.second.toString());
        return true;
    }
    if (m_keyframeList.empty()) {
        return false;
    }
    auto ptr = m_model.lock();
    if (!ptr || !loadParamMeta()) {
        return false;
    }
    const mlt_color mltColor = ptr->getAsset()->anim_get_color(m_meta.nameUtf8.constData(), pos);
    color = QColor(mltColor.r, mltColor.g, mltColor.b, mltColor.a);
    return true;
}

void KeyframeModel::sendModification()
{
    if (!m_index.isValid()) {
        return;
    }
    if (auto ptr = m_model.lock(); ptr && loadParamMeta()) {
        // Ensure all instances of the clip are notified
        if (AssetParameterModel::isAnimated(m_paramType)) {
            ptr->refreshParameter(m_meta.name, m_index);
        } else {
            Q_ASSERT(false); // Not implemented, TODO
        }
    }
}

QString KeyframeModel::realValueFromInternal(double internalValue) const
{
    if (loadParamMeta()) {
        const int decimals = m_meta.decimals;
        double value = internalValue * m_meta.factor;
        QString result;
        if (!std::isfinite(value)) {
            value = 0.;
        }
        if (decimals == 0) {
            // Fix rounding errors in double > int conversion
            if (value > 0.) {
                value += 0.001;
            } else {
                value -= 0.001;
            }
            result = QString::number(qBound(double(std::numeric_limits<int>::min()), value, double(std::numeric_limits<int>::max())), 'f', 0);
        } else {
            result = QString::number(value, 'f', decimals);
        }
        result.append(m_meta.suffix);
        return result;
    }
    return QString::number(internalValue);
}
QString KeyframeModel::realValue(double normalizedValue) const
{
    double value = getNormalizedValue(normalizedValue).toDouble();
    return realValueFromInternal(value);
}

void KeyframeModel::refresh(int in, int out)
{
    invalidateRowCache();
    m_meta.loaded = false;
    m_meta.hasPercentage = -1;
    Q_ASSERT(m_index.isValid());
    if (auto ptr = m_model.lock()) {
        const QString animData = ptr->data(m_index, AssetParameterModel::ValueRole).toString();
        if (m_paramType == ParamType::Roto_spline) {
            parseRotoProperty(animData);
        } else if (AssetParameterModel::isAnimated(m_paramType)) {
            Fun undo = []() { return true; };
            Fun redo = []() { return true; };
            parseAnimProperty(QString(), in, out, undo, redo);
        } else {
            // first, try to convert to double
            bool ok = false;
            double value = animData.toDouble(&ok);
            if (ok) {
                Fun undo = []() { return true; };
                Fun redo = []() { return true; };
                addKeyframe(GenTime(), KeyframeType::Linear, QVariant(value), false, undo, redo);
            } else {
                Q_ASSERT(false); // Not implemented, TODO
            }
        }
    } else {
        qDebug() << "WARNING : unable to access keyframe's model";
        return;
    }
}

void KeyframeModel::reset()
{
    invalidateRowCache();
    m_meta.hasPercentage = -1;
    Q_ASSERT(m_index.isValid());
    QString animData;
    if (auto ptr = m_model.lock()) {
        animData = ptr->data(m_index, AssetParameterModel::ValueRole).toString();
    } else {
        qDebug() << "WARNING : unable to access keyframe's model";
        return;
    }
    if (m_paramType == ParamType::Roto_spline) {
        // TODO: resetRotoProperty(animData);
    } else if (AssetParameterModel::isAnimated(m_paramType)) {
        qDebug() << "parsing keyframe" << animData;
        resetAnimProperty(animData);
    } else {
        // first, try to convert to double
        bool ok = false;
        double value = animData.toDouble(&ok);
        if (ok) {
            Fun undo = []() { return true; };
            Fun redo = []() { return true; };
            addKeyframe(GenTime(), KeyframeType::Linear, QVariant(value), false, undo, redo);
            PUSH_UNDO(undo, redo, i18n("Reset effect"));
            qDebug() << "KEYFRAME ADDED" << value;
        } else {
            Q_ASSERT(false); // Not implemented, TODO
        }
    }
}

QList<QPoint> KeyframeModel::getRanges(const QString &animData, const std::shared_ptr<AssetParameterModel> &model)
{
    if (!model) {
        return {QPoint(), QPoint(), QPoint(), QPoint(), QPoint()};
    }
    Mlt::Properties mlt_prop;
    model->passProperties(mlt_prop);
    mlt_prop.set("key", animData.toUtf8().constData());
    // This is a fake query to force the animation to be parsed
    (void)mlt_prop.anim_get_int("key", 0, 0);

    Mlt::Animation anim = mlt_prop.get_animation("key");
    if (anim.key_count() <= 0) {
        return {QPoint(), QPoint(), QPoint(), QPoint(), QPoint()};
    }
    int frame = 0;
    mlt_keyframe_type type = mlt_keyframe_linear;
    anim.key_get(0, frame, type);
    mlt_rect rect = mlt_prop.anim_get_rect("key", frame);
    QPoint pX(int(rect.x), int(rect.x));
    QPoint pY(int(rect.y), int(rect.y));
    QPoint pW(int(rect.w), int(rect.w));
    QPoint pH(int(rect.h), int(rect.h));
    QPoint pO(int(rect.o), int(rect.o));
    for (int i = 1; i < anim.key_count(); ++i) {
        anim.key_get(i, frame, type);
        if (!animData.contains(QLatin1Char('='))) {
            // TODO: use a default user defined type
            type = mlt_keyframe_linear;
        }
        rect = mlt_prop.anim_get_rect("key", frame);
        pX.setX(qMin(int(rect.x), pX.x()));
        pX.setY(qMax(int(rect.x), pX.y()));
        pY.setX(qMin(int(rect.y), pY.x()));
        pY.setY(qMax(int(rect.y), pY.y()));
        pW.setX(qMin(int(rect.w), pW.x()));
        pW.setY(qMax(int(rect.w), pW.y()));
        pH.setX(qMin(int(rect.h), pH.x()));
        pH.setY(qMax(int(rect.h), pH.y()));
        pO.setX(qMin(int(rect.o), pO.x()));
        pO.setY(qMax(int(rect.o), pO.y()));
        // value = QVariant(QStringLiteral("%1 %2 %3 %4 %5").arg(rect.x).arg(rect.y).arg(rect.w).arg(rect.h).arg(locale.toString(rect.o)));
    }
    QList<QPoint> result{pX, pY, pW, pH, pO};
    return result;
}

std::shared_ptr<Mlt::Properties> KeyframeModel::getAnimation(std::shared_ptr<AssetParameterModel> model, const QString &animData, int duration)
{
    std::shared_ptr<Mlt::Properties> mlt_prop(new Mlt::Properties());
    model->passProperties(*mlt_prop.get());
    mlt_prop->set("key", animData.toUtf8().constData());
    // This is a fake query to force the animation to be parsed
    (void)mlt_prop->anim_get_rect("key", 0, duration);
    return mlt_prop;
}

const QString KeyframeModel::getAnimationStringWithOffset(std::shared_ptr<AssetParameterModel> model, const QString &animData, int offset, int duration,
                                                          ParamType paramType, bool useOpacity)
{
    if (paramType == ParamType::Roto_spline) {
        // Special case, this is not an MLT animation
        //  Parse the JSON DATA
        QJsonParseError jsonError;
        QJsonDocument doc = QJsonDocument::fromJson(animData.toUtf8(), &jsonError);
        QVariant data = doc.toVariant();
        if (data.canConvert<QVariantMap>()) {
            QMap<QString, QVariant> map = data.toMap();
            QMap<QString, QVariant> result;
            QMap<QString, QVariant>::const_iterator i = map.constBegin();
            while (i != map.constEnd()) {
                bool ok = false;
                const int frame = i.key().toInt(&ok);
                const int pos = frame + offset;
                if (ok && pos >= 0 && pos <= duration) {
                    // Drop keyframes outside the clip
                    result.insert(QString::number(pos), i.value());
                }
                ++i;
            }
            return QJsonDocument::fromVariant(result).toJson(QJsonDocument::Compact);
        }
        return QString();
    }
    if (!model || animData.isEmpty()) {
        return animData;
    }
    Mlt::Properties mlt_prop;
    model->passProperties(mlt_prop);
    mlt_prop.set("key", animData.toUtf8().constData());
    // This is a fake query to force the animation to be parsed
    (void)mlt_prop.anim_get_rect("key", 0);
    Mlt::Animation anim = mlt_prop.get_animation("key");
    if (anim.key_count() <= 0) {
        // Constant value, nothing to offset (key_get_frame(-1) below was
        // undefined behaviour for this case).
        return animData;
    }
    if (offset > 0) {
        for (int i = anim.key_count() - 1; i >= 0; --i) {
            int pos = anim.key_get_frame(i) + offset;
            anim.key_set_frame(i, pos);
        }
    } else if (offset < 0) {
        for (int i = 0; i < anim.key_count(); ++i) {
            // Clamp at 0: keys shifting before the clip used to stay at
            // their original frame, appearing inside the clip at the
            // wrong time and colliding with later shifted keys.
            int pos = qMax(0, anim.key_get_frame(i) + offset);
            anim.key_set_frame(i, pos);
        }
    }
    // If last key is beyond duration, add new keyframe at end
    int lastPos = anim.key_count() > 0 ? anim.key_get_frame(anim.key_count() - 1) : -1;
    if (lastPos > duration) {
        QVariant value;
        switch (paramType) {
        case ParamType::AnimatedRect:
        case ParamType::AnimatedFakeRect: {
            mlt_rect rect = mlt_prop.anim_get_rect("key", duration);
            QString res = QStringLiteral("%1 %2 %3 %4").arg(int(rect.x)).arg(int(rect.y)).arg(int(rect.w)).arg(int(rect.h));
            if (useOpacity) {
                res.append(QStringLiteral(" %1").arg(QString::number(rect.o, 'f')));
            }
            value = QVariant(res);
            break;
        }
        case ParamType::AnimatedPoint:
        case ParamType::AnimatedFakePoint: {
            mlt_rect rect = mlt_prop.anim_get_rect("key", duration);
            const QString res = QStringLiteral("%1 %2").arg(rect.x, 0, 'g', 10).arg(rect.y, 0, 'g', 10);
            value = QVariant(res);
            break;
        }
        case ParamType::Color: {
            mlt_color mltColor = mlt_prop.anim_get_color("key", duration);
            const QColor color(mltColor.r, mltColor.g, mltColor.b, mltColor.a);
            value = QVariant(QColorUtils::colorToString(color, true));
            break;
        }
        default:
            value = QVariant(mlt_prop.anim_get_double("key", duration));
            break;
        }
        mlt_prop.anim_set("key", value.toString().toUtf8().constData(), duration);
        // Ensure the added keyframe uses the same type as last one
        mlt_keyframe_type lastType = anim.key_get_type(anim.key_count() - 1);
        for (int i = 0; i < anim.key_count(); i++) {
            if (anim.key_get_frame(i) == duration) {
                anim.key_set_type(i, lastType);
                break;
            }
        }
    }
    char *cut = anim.serialize_cut(0, qMax(duration, 0));
    const QString result = cut != nullptr ? QString::fromUtf8(cut) : QString();
    free(cut);
    return result;
}

const QString KeyframeModel::getIconByKeyframeType(KeyframeType::KeyframeEnum type)
{
    switch (type) {
    case KeyframeType::Linear:
        return QStringLiteral("linear");
    case KeyframeType::Discrete:
        return QStringLiteral("discrete");
    case KeyframeType::Curve:
    case KeyframeType::CurveSmooth:
        return QStringLiteral("smooth");
    default:
        return QStringLiteral("favorite");
    }
}
QList<GenTime> KeyframeModel::getKeyframePos() const
{
    QList<GenTime> all_pos;
    all_pos.reserve(static_cast<qsizetype>(m_keyframeList.size()));
    for (const auto &m : m_keyframeList) {
        all_pos.push_back(m.first);
    }
    return all_pos;
}

bool KeyframeModel::removeNextKeyframes(GenTime pos, Fun &undo, Fun &redo)
{
    QWriteLocker locker(&m_lock);
    std::vector<GenTime> all_pos;
    Fun local_undo = []() { return true; };
    Fun local_redo = []() { return true; };
    for (const auto &m : m_keyframeList) {
        if (m.first >= pos && m.first != m_keyframeList.begin()->first) {
            all_pos.push_back(m.first);
        }
    }
    if (all_pos.empty()) {
        // Nothing to delete
        return false;
    }
    // all_pos is already in map (sorted) order.
    int kfrCount = int(m_keyframeList.size());
    const int firstDeletedRow = static_cast<int>(std::distance(m_keyframeList.begin(), m_keyframeList.find(all_pos.front())));
    // Remove deleted keyframes from selection (the old check kept every
    // index below the pre-deletion count, i.e. the deleted ones too).
    if (auto ptr = m_model.lock()) {
        QVector<int> selection;
        for (auto &ix : ptr->m_selectedKeyframes) {
            if (ix < firstDeletedRow) {
                selection << ix;
            }
        }
        ptr->m_selectedKeyframes = selection;
        if (ptr->m_activeKeyframe >= firstDeletedRow) {
            ptr->m_activeKeyframe = -1;
        }
    }
    // we trigger only one global remove/insertrow event
    const int row = firstDeletedRow;
    Fun update_redo_start = [this, row, kfrCount]() {
        beginRemoveRows(QModelIndex(), row, kfrCount - 1);
        return true;
    };
    Fun update_redo_end = [this]() {
        endRemoveRows();
        return true;
    };
    Fun update_undo_start = [this, row, kfrCount]() {
        beginInsertRows(QModelIndex(), row, kfrCount - 1);
        return true;
    };
    Fun update_undo_end = [this]() {
        endInsertRows();
        return true;
    };
    PUSH_LAMBDA(update_redo_start, local_redo);
    update_redo_start();
    for (const auto &pos : all_pos) {
        if (!removeKeyframe(pos, local_undo, local_redo, false)) {
            local_undo();
            update_redo_end();
            return false;
        }
    }
    update_redo_end();
    PUSH_LAMBDA(update_redo_end, local_redo);
    // Undo chains run newest-first: front-push beginInsertRows so it runs
    // before the keyframes are re-added, not after.
    PUSH_FRONT_LAMBDA(update_undo_start, local_undo);
    PUSH_LAMBDA(update_undo_end, local_undo);
    UPDATE_UNDO_REDO(local_redo, local_undo, undo, redo);
    return true;
}

void KeyframeModel::setSelectedKeyframe(int ix, bool add)
{
    QVector<int> previous;
    if (ix < 0 || ix >= static_cast<int>(m_keyframeList.size())) {
        return;
    }
    if (auto ptr = m_model.lock()) {
        if (add) {
            if (ptr->m_selectedKeyframes.contains(ix)) {
                // remove from selection
                ptr->m_selectedKeyframes.removeAll(ix);
            } else {
                ptr->m_selectedKeyframes << ix;
            }
        } else {
            previous = ptr->m_selectedKeyframes;
            ptr->m_selectedKeyframes = {ix};
        }
    }
    if (!add) {
        for (auto &ix2 : previous) {
            if (ix2 > -1) {
                Q_EMIT dataChanged(index(ix2), index(ix2), {SelectedRole});
            }
        }
    }
    if (ix > -1) {
        Q_EMIT dataChanged(index(ix), index(ix), {SelectedRole});
    }
}

void KeyframeModel::setSelectedKeyframes(QVector<int> selection)
{
    QVector<int> previous;
    const int count = static_cast<int>(m_keyframeList.size());
    selection.erase(std::remove_if(selection.begin(), selection.end(), [count](int ix) { return ix < 0 || ix >= count; }), selection.end());
    std::sort(selection.begin(), selection.end());
    selection.erase(std::unique(selection.begin(), selection.end()), selection.end());
    if (auto ptr = m_model.lock()) {
        previous = ptr->m_selectedKeyframes;
        ptr->m_selectedKeyframes = selection;
    }
    if (!selection.isEmpty()) {
        Q_EMIT requestModelUpdate(index(selection.first()), index(selection.last()), {SelectedRole});
    }
    for (auto &ix : previous) {
        if (ix > -1 && !selection.contains(ix)) {
            Q_EMIT requestModelUpdate(index(ix), index(ix), {SelectedRole});
        }
    }
}

int KeyframeModel::activeKeyframe() const
{
    if (auto ptr = m_model.lock()) {
        return ptr->m_activeKeyframe;
    }
    return -1;
}

void KeyframeModel::setActiveKeyframe(int ix)
{
    if (ix >= static_cast<int>(m_keyframeList.size())) {
        ix = -1;
    }
    int oldActive = -1;
    if (auto ptr = m_model.lock()) {
        oldActive = ptr->m_activeKeyframe;
        if (oldActive == ix) {
            // Keyframe already active
            return;
        }
        ptr->m_activeKeyframe = ix;
    }
    if (ix > -1) {
        Q_EMIT dataChanged(index(ix), index(ix), {ActiveRole});
    }
    if (oldActive > -1 && oldActive < static_cast<int>(m_keyframeList.size())) {
        Q_EMIT dataChanged(index(oldActive), index(oldActive), {ActiveRole});
    }
}

int KeyframeModel::getIndexForPos(const GenTime pos) const
{
    auto it = m_keyframeList.find(pos);
    if (it == m_keyframeList.cend()) {
        return -1;
    }
    if (m_cachedRow >= 0 && it == m_cachedIt) {
        return m_cachedRow;
    }
    return static_cast<int>(std::distance(m_keyframeList.cbegin(), it));
}

int KeyframeModel::keyframesCount() const
{
    return static_cast<int>(m_keyframeList.size());
}

QList<QVariant> KeyframeModel::testSerializeKeyframes() const
{
    QList<QVariant> model;
    for (const auto &m : m_keyframeList) {
        model << m.first.frames(25) << (int)m.second.first << m.second.second;
    }
    return model;
}

const QString KeyframeModel::getSeparatorForKeyframeType(mlt_keyframe_type type)
{
    return typeMap.value(type);
}

QString KeyframeModel::visibleValue(QVariant sourceValue) const
{
    bool ok;
    double value = sourceValue.toDouble(&ok);
    if (!ok) {
        return sourceValue.toString();
    }
    if (loadParamMeta()) {
        QString result;
        const int decimals = m_meta.decimals;
        if (!std::isfinite(value)) {
            value = 0.;
        }
        if (decimals == 0) {
            if (value > 0.) {
                value += 0.001;
            } else {
                value -= 0.001;
            }
            result = QString::number(qBound(double(std::numeric_limits<int>::min()), value, double(std::numeric_limits<int>::max())), 'f', 0);
        } else {
            result = QString::number(value, 'f', decimals);
        }
        result.append(m_meta.suffix);
        return result;
    }
    return sourceValue.toString();
}
