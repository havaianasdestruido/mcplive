/*
SPDX-FileCopyrightText: 2018 Jean-Baptiste Mardelle <jb@kdenlive.org>
This file is part of Kdenlive. See www.kdenlive.org.

SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "keyframemonitorhelper.hpp"
#include "assets/keyframes/model/keyframemodel.hpp"
#include "assets/keyframes/model/keyframemodellist.hpp"
#include "assets/model/assetparametermodel.hpp"
#include "monitor/monitor.h"

#include <core.h>
#include <utility>
KeyframeMonitorHelper::KeyframeMonitorHelper(Monitor *monitor, std::shared_ptr<AssetParameterModel> model, SceneType::MonitorSceneType sceneType,
                                             QObject *parent)
    : QObject(parent)
    , m_monitor(monitor)
    , m_model(std::move(model))
    , m_active(false)
    , m_requestedSceneType(sceneType)
{
    if (m_monitor) {
        // A (re)loaded QML scene has no center points yet: force refreshParams()
        // to send them again instead of trusting the cache.
        connect(m_monitor, &Monitor::sceneChanged, this, [this](SceneType::MonitorSceneType) { m_cachedPointsSent = false; });
    }
}

bool KeyframeMonitorHelper::connectMonitor(bool activate)
{
    if (activate == m_active) {
        return false;
    }
    m_active = activate;
    if (activate) {
        connect(m_monitor, &Monitor::effectPointsChanged, this, &KeyframeMonitorHelper::slotUpdateFromMonitorData, Qt::UniqueConnection);
    } else {
        m_monitor->setEffectKeyframe(false, true);
        disconnect(m_monitor, &Monitor::effectPointsChanged, this, &KeyframeMonitorHelper::slotUpdateFromMonitorData);
    }
    return m_active;
}

bool KeyframeMonitorHelper::isPlaying() const
{
    return m_monitor->isPlaying();
}

void KeyframeMonitorHelper::addIndex(const QPersistentModelIndex &index)
{
    QString name = m_model->data(index, AssetParameterModel::NameRole).toString();
    m_indexes << index;
}

QList<QPersistentModelIndex> KeyframeMonitorHelper::getIndexes()
{
    return m_indexes;
}

void KeyframeMonitorHelper::refreshParamsWhenReady(int pos)
{
    if (!m_monitor) {
        return;
    }
    if (m_monitor->effectSceneDisplayed(m_requestedSceneType)) {
        m_hasPendingPos = false;
        refreshParams(pos);
    } else {
        // Scene is not ready yet: remember the latest pos and connect once.
        // (Previously every call added a lambda that was never disconnected,
        // so each scene change replayed all stale refreshes.)
        m_pendingPos = pos;
        m_hasPendingPos = true;
        if (!m_sceneWaitConnected) {
            m_sceneWaitConnected = true;
            connect(m_monitor, &Monitor::sceneChanged, this, [this](SceneType::MonitorSceneType sceneType) {
                if (sceneType == m_requestedSceneType && m_hasPendingPos) {
                    m_hasPendingPos = false;
                    refreshParams(m_pendingPos);
                }
            });
        }
    }
}

void KeyframeMonitorHelper::refreshParams(int pos)
{
    // This runs on every playback frame while the effect is selected. The
    // keyframe center points sent to the monitor scene only change when a
    // keyframe value/type changes, so first collect a cheap fingerprint (the
    // stored rect strings: getInterpolatedValue() at an exact keyframe
    // position returns the stored value, no MLT evaluation or formatting) and
    // only rebuild/re-send the points when it differs. Re-sending is not free:
    // Monitor invokes the QML updatePoints(), which repaints the whole
    // geometry canvas. The rect at the current position still updates below.
    QStringList rectDataList;
    QVariantList types;
    QString rectAtPosData;
    std::shared_ptr<KeyframeModelList> keyframes = m_model->getKeyframeModel();
    for (const auto &ix : std::as_const(m_indexes)) {
        auto type = m_model->data(ix, AssetParameterModel::TypeRole).value<ParamType>();
        if (type != ParamType::AnimatedRect && type != ParamType::AnimatedFakeRect) {
            continue;
        }

        KeyframeModel *kfr = keyframes->getKeyModel(ix);
        bool ok;
        rectAtPosData = kfr->getInterpolatedValue(pos).toString();
        Keyframe kf = kfr->getNextKeyframe(GenTime(-1), &ok);
        while (ok) {
            if (kf.second == KeyframeType::Curve) {
                types << 1;
            } else {
                types << 0;
            }
            rectDataList << kfr->getInterpolatedValue(kf.first).toString();
            kf = kfr->getNextKeyframe(kf.first, &ok);
        }
    }
    if (!m_monitor) {
        return;
    }
    const bool sceneDisplayed = m_monitor->effectSceneDisplayed(m_requestedSceneType);
    const bool pointsUnchanged = m_cachedPointsSent && sceneDisplayed && rectDataList == m_cachedRectData && types == m_cachedTypes;
    if (!pointsUnchanged) {
        QVariantList points;
        points.reserve(rectDataList.size());
        for (const QString &rectData : std::as_const(rectDataList)) {
            const QStringList data = rectData.split(QLatin1Char(' '));
            if (data.size() > 3) {
                QRectF r(data.at(0).toInt(), data.at(1).toInt(), data.at(2).toInt(), data.at(3).toInt());
                points.append(QVariant(r.center()));
            }
        }
        m_cachedRectData = rectDataList;
        m_cachedTypes = types;
        // Only trust the cache once the points were sent to the scene that is
        // actually displayed; a scene (re)load clears this via sceneChanged.
        m_cachedPointsSent = sceneDisplayed;
        if (!rectAtPosData.isEmpty()) {
            const QStringList data = rectAtPosData.split(QLatin1Char(' '));
            if (data.size() > 3) {
                QRect r(data.at(0).toInt(), data.at(1).toInt(), data.at(2).toInt(), data.at(3).toInt());
                m_monitor->setUpEffectGeometry(r, points, types);
                return;
            }
        }
        m_monitor->setUpEffectGeometry(points, types);
        return;
    }
    // Points already in the scene: only the current rect moves. An empty list
    // makes Monitor skip the QML updatePoints() call (see setUpEffectGeometry).
    if (!rectAtPosData.isEmpty()) {
        const QStringList data = rectAtPosData.split(QLatin1Char(' '));
        if (data.size() > 3) {
            QRect r(data.at(0).toInt(), data.at(1).toInt(), data.at(2).toInt(), data.at(3).toInt());
            m_monitor->setUpEffectGeometry(r);
            return;
        }
    }
    m_monitor->setUpEffectGeometry(QVariantList());
}

void KeyframeMonitorHelper::slotUpdateFromMonitorData(const QVariantList &centers)
{
    std::shared_ptr<KeyframeModelList> keyframes = m_model->getKeyframeModel();
    if (centers.count() != keyframes->count()) {
        return;
    }
    for (const auto &ix : std::as_const(m_indexes)) {
        auto type = m_model->data(ix, AssetParameterModel::TypeRole).value<ParamType>();
        if (type != ParamType::AnimatedRect && type != ParamType::AnimatedFakeRect) {
            continue;
        }

        KeyframeModel *kfr = keyframes->getKeyModel(ix);
        bool ok;
        Keyframe kf = kfr->getNextKeyframe(GenTime(-1), &ok);
        int i = 0;
        while (ok) {
            const QString rectData = kfr->getInterpolatedValue(kf.first).toString();
            const QStringList data = rectData.split(QLatin1Char(' '));
            if (data.size() > 3) {
                QRectF r(data.at(0).toInt(), data.at(1).toInt(), data.at(2).toInt(), data.at(3).toInt());
                if (i >= centers.size()) {
                    break;
                }
                QPointF pt(r.center());
                QPointF expected = centers.at(i).toPointF();
                if (pt != expected) {
                    // Center rect to new pos
                    QPointF offset = expected - pt;
                    r.translate(offset);
                    QString res = QStringLiteral("%1 %2 %3 %4").arg(int(r.x())).arg(int(r.y())).arg(int(r.width())).arg(int(r.height()));
                    if (data.size() > 4) {
                        res.append(QStringLiteral(" %1").arg(data.at(4)));
                    }
                    kfr->updateKeyframe(kf.first, res, true);
                }
            }
            kf = kfr->getNextKeyframe(kf.first, &ok);
            i++;
        }
        break;
    }
}

void KeyframeMonitorHelper::slotInvalidatePointsCache()
{
    // Drop entries belonging to the model that changed (sender()).
    QObject *changed = sender();
    for (auto it = m_pointsCache.begin(); it != m_pointsCache.end();) {
        if (it->second.model == changed) {
            it = m_pointsCache.erase(it);
        } else {
            ++it;
        }
    }
}

void KeyframeMonitorHelper::slotInvalidatePointsCacheForData(const QModelIndex & /*topLeft*/, const QModelIndex & /*bottomRight*/, const QVector<int> &roles)
{
    // Selection/active changes do not move keyframe centers.
    if (roles.size() == 1 && (roles.first() == KeyframeModel::SelectedRole || roles.first() == KeyframeModel::ActiveRole)) {
        return;
    }
    slotInvalidatePointsCache();
}
