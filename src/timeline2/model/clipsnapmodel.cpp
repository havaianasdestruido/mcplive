/*
    SPDX-FileCopyrightText: 2019 Jean-Baptiste Mardelle
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "clipsnapmodel.hpp"
#include "bin/model/markerlistmodel.hpp"
#include <QtGlobal>
#include <algorithm>
#include <cmath>
#include <climits>
#include <memory>

ClipSnapModel::ClipSnapModel() = default;

namespace {
// speed == 0 / NaN / inf made position/speed inf or NaN and
// toTimelineFrame(ceil(inf)) is UB. Clamp the converted frame to int range.
bool snapSpeedValid(double speed)
{
    return std::isfinite(speed) && speed != 0.;
}
int toTimelineFrame(double value)
{
    if (!std::isfinite(value)) {
        return 0;
    }
    return int(std::clamp(value, double(INT_MIN), double(INT_MAX)));
}
} // namespace

void ClipSnapModel::addPoint(int position)
{
    m_snapPoints[position]++;
    if (!snapSpeedValid(m_speed)) {
        return;
    }
    if (position < m_inPoint * m_speed || position >= m_outPoint * m_speed) {
        return;
    }
    if (auto ptr = m_registeredSnap.lock()) {
        ptr->addPoint(m_speed < 0 ? toTimelineFrame(ceil(m_outPoint + m_position + position / m_speed - m_inPoint))
                                  : toTimelineFrame(ceil(m_position + position / m_speed - m_inPoint)));
    }
}

void ClipSnapModel::removePoint(int position)
{
    auto countIt = m_snapPoints.find(position);
    if (countIt == m_snapPoints.end()) {
        return; // unknown point: decrementing the timeline model stole another clip's snap count
    }
    if (--countIt->second <= 0) {
        m_snapPoints.erase(countIt);
    }
    if (!snapSpeedValid(m_speed)) {
        return;
    }
    if (position < m_inPoint * m_speed || position >= m_outPoint * m_speed) {
        return;
    }
    if (auto ptr = m_registeredSnap.lock()) {
        ptr->removePoint(m_speed < 0 ? toTimelineFrame(ceil(m_outPoint + m_position + position / m_speed - m_inPoint))
                                     : toTimelineFrame(ceil(m_position + position / m_speed - m_inPoint)));
    }
}

void ClipSnapModel::updateSnapModelPos(int newPos)
{
    if (newPos == m_position) {
        return;
    }
    removeAllSnaps();
    m_position = newPos;
    addAllSnaps();
}

void ClipSnapModel::updateSnapModelInOut(std::vector<int> borderSnaps)
{
    if (borderSnaps.size() < 3) {
        return;
    }
    removeAllSnaps();
    m_inPoint = borderSnaps.at(0);
    m_outPoint = borderSnaps.at(1);
    m_mixPoint = borderSnaps.at(2);
    addAllSnaps();
}

void ClipSnapModel::updateSnapMixPosition(int mixPos)
{
    removeAllSnaps();
    m_mixPoint = mixPos;
    addAllSnaps();
}

void ClipSnapModel::addAllSnaps()
{
    if (!snapSpeedValid(m_speed)) {
        return;
    }
    if (auto ptr = m_registeredSnap.lock()) {
        for (const auto &[snap, count] : m_snapPoints) {
            if (snap >= m_inPoint * m_speed && snap < m_outPoint * m_speed) {
                for (int i = 0; i < count; ++i) {
                    ptr->addPoint(m_speed < 0 ? toTimelineFrame(ceil(m_outPoint + m_position + snap / m_speed - m_inPoint))
                                              : toTimelineFrame(ceil(m_position + snap / m_speed - m_inPoint)));
                }
            }
        }
        if (m_mixPoint > 0) {
            ptr->addPoint(toTimelineFrame(ceil(m_position + m_mixPoint)));
        }
    }
}

void ClipSnapModel::removeAllSnaps()
{
    if (!snapSpeedValid(m_speed)) {
        return;
    }
    if (auto ptr = m_registeredSnap.lock()) {
        for (const auto &[snap, count] : m_snapPoints) {
            if (snap >= m_inPoint * m_speed && snap < m_outPoint * m_speed) {
                for (int i = 0; i < count; ++i) {
                    ptr->removePoint(m_speed < 0 ? toTimelineFrame(ceil(m_outPoint + m_position + snap / m_speed - m_inPoint))
                                                 : toTimelineFrame(ceil(m_position + snap / m_speed - m_inPoint)));
                }
            }
        }
        if (m_mixPoint > 0) {
            ptr->removePoint(toTimelineFrame(ceil(m_position + m_mixPoint)));
        }
    }
}

void ClipSnapModel::allSnaps(std::vector<int> &snaps, int offset) const
{
    snaps.push_back(m_position - offset);
    if (snapSpeedValid(m_speed)) {
        if (auto ptr = m_registeredSnap.lock()) {
        for (const auto &[snap, count] : m_snapPoints) {
            (void)count;
            if (snap >= m_inPoint * m_speed && snap < m_outPoint * m_speed) {
                snaps.push_back(m_speed < 0 ? toTimelineFrame(ceil(m_outPoint + m_position + snap / m_speed - m_inPoint - offset))
                                            : toTimelineFrame(ceil(m_position + snap / m_speed - m_inPoint - offset)));
            }
        }
        }
    }
    if (m_mixPoint > 0) {
        snaps.push_back(m_position + m_mixPoint - offset);
    }
    snaps.push_back(m_position + m_outPoint - m_inPoint + 1 - offset);
}

void ClipSnapModel::registerSnapModel(const std::weak_ptr<SnapModel> &snapModel, int position, int in, int out, double speed)
{
    if (m_registeredSnap.lock()) {
        deregisterSnapModel(); // re-registering leaked the old model's snap counts
    }
    m_inPoint = in;
    m_outPoint = out;
    m_speed = speed == 0. ? 1. : speed;
    m_position = qMax(0, position);
    m_registeredSnap = snapModel;
    addAllSnaps();
}

void ClipSnapModel::deregisterSnapModel()
{
    // make sure ptr is valid
    removeAllSnaps();
    m_registeredSnap.reset();
}

void ClipSnapModel::setReferenceModel(const std::weak_ptr<MarkerListModel> &markerModel, double speed)
{
    m_parentModel = markerModel;
    m_speed = speed == 0. ? 1. : speed;
    if (auto ptr = m_parentModel.lock()) {
        ptr->registerSnapModel(std::static_pointer_cast<SnapInterface>(shared_from_this()));
    }
}
