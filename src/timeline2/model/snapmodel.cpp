/*
    SPDX-FileCopyrightText: 2017 Nicolas Carion
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/
#include "snapmodel.hpp"
#include <QDebug>
#include <climits>
#include <algorithm>
#include <cstdlib>

SnapInterface::SnapInterface() = default;
SnapInterface::~SnapInterface() = default;

SnapModel::SnapModel() = default;

void SnapModel::addPoint(int position)
{
    // mcplive perf: single map lookup (was count() + operator[] twice);
    // add/removePoint run for every clip edge on every move/resize.
    auto [it, inserted] = m_snaps.try_emplace(position, 1);
    if (!inserted) {
        it->second++;
    }
}

void SnapModel::removePoint(int position)
{
    auto it = m_snaps.find(position);
    Q_ASSERT(it != m_snaps.end());
    if (it == m_snaps.end()) {
        return;
    }
    if (it->second <= 1) {
        m_snaps.erase(it);
    } else {
        it->second--;
    }
}

int SnapModel::getClosestPoint(int position)
{
    if (m_snaps.empty()) {
        return -1;
    }
    auto it = m_snaps.lower_bound(position);
    long long int prev = INT_MIN, next = INT_MAX;
    if (it != m_snaps.end()) {
        next = (*it).first;
    }
    if (it != m_snaps.begin()) {
        --it;
        prev = (*it).first;
    }
    if (std::llabs(position - prev) < std::llabs(position - next)) {
        return int(prev);
    }
    return int(next);
}

int SnapModel::getNextPoint(int position)
{
    if (m_snaps.empty()) {
        return position;
    }
    // position == INT_MAX would overflow int here (UB); no snap point can be
    // strictly greater than INT_MAX, so the answer is position itself.
    if (position == INT_MAX) {
        return position;
    }
    auto it = m_snaps.lower_bound(position + 1);
    long long int next = position;
    if (it != m_snaps.end()) {
        next = (*it).first;
    }
    return int(next);
}

int SnapModel::getPreviousPoint(int position)
{
    if (m_snaps.empty()) {
        return 0;
    }
    auto it = m_snaps.lower_bound(position);
    long long int prev = 0;
    if (it != m_snaps.begin()) {
        --it;
        prev = (*it).first;
    }
    return int(prev);
}

void SnapModel::ignore(const std::vector<int> &pts)
{
    m_ignore.reserve(m_ignore.size() + pts.size());
    for (int pt : pts) {
        // Only record points that were actually present and removed.
        // Recording an absent point made unIgnore() create a phantom snap
        // point (and steal a count from a later real point at that position);
        // callers pass boundary lists that may contain duplicates or points
        // that were never registered.
        auto it = m_snaps.find(pt);
        if (it == m_snaps.end()) {
            continue;
        }
        if (it->second <= 1) {
            m_snaps.erase(it);
        } else {
            it->second--;
        }
        m_ignore.push_back(pt);
    }
}

void SnapModel::unIgnore()
{
    for (const auto &pt : m_ignore) {
        addPoint(pt);
    }
    m_ignore.clear();
}

int SnapModel::proposeSize(int in, int out, int size, bool right, int maxSnapDist)
{
    ignore({in, out});
    int proposed_size = -1;
    if (right) {
        // int64 math: in/size/out come from model/MCP input and in+size-1
        // overflowed int (UB) for extreme values.
        const long long target = static_cast<long long>(in) + size - 1;
        const int target_pos = int(std::clamp<long long>(target, INT_MIN, INT_MAX));
        int snapped_pos = getClosestPoint(target_pos);
        if (snapped_pos != -1 && qAbs(static_cast<long long>(target_pos) - snapped_pos) <= maxSnapDist) {
            proposed_size = int(std::clamp<long long>(static_cast<long long>(snapped_pos) - in, INT_MIN, INT_MAX));
        }
    } else {
        const long long target = static_cast<long long>(out) + 1 - size;
        const int target_pos = int(std::clamp<long long>(target, INT_MIN, INT_MAX));
        int snapped_pos = getClosestPoint(target_pos);
        if (snapped_pos != -1 && qAbs(static_cast<long long>(target_pos) - snapped_pos) <= maxSnapDist) {
            proposed_size = int(std::clamp<long long>(static_cast<long long>(out) - snapped_pos, INT_MIN, INT_MAX));
        }
    }
    unIgnore();
    return proposed_size;
}

int SnapModel::proposeSize(int in, int out, const std::vector<int> &boundaries, int size, bool right, int maxSnapDist)
{
    ignore(boundaries);
    int proposed_size = -1;
    if (right) {
        // int64 math: in/size/out come from model/MCP input and in+size-1
        // overflowed int (UB) for extreme values.
        const long long target = static_cast<long long>(in) + size - 1;
        const int target_pos = int(std::clamp<long long>(target, INT_MIN, INT_MAX));
        int snapped_pos = getClosestPoint(target_pos);
        if (snapped_pos != -1 && qAbs(static_cast<long long>(target_pos) - snapped_pos) <= maxSnapDist) {
            proposed_size = int(std::clamp<long long>(static_cast<long long>(snapped_pos) - in, INT_MIN, INT_MAX));
        }
    } else {
        const long long target = static_cast<long long>(out) + 1 - size;
        const int target_pos = int(std::clamp<long long>(target, INT_MIN, INT_MAX));
        int snapped_pos = getClosestPoint(target_pos);
        if (snapped_pos != -1 && qAbs(static_cast<long long>(target_pos) - snapped_pos) <= maxSnapDist) {
            proposed_size = int(std::clamp<long long>(static_cast<long long>(out) - snapped_pos, INT_MIN, INT_MAX));
        }
    }
    unIgnore();
    return proposed_size;
}
