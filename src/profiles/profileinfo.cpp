/*
   SPDX-FileCopyrightText: 2017 Nicolas Carion
   SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
   This file is part of Kdenlive. See www.kdenlive.org.
*/

#include "profileinfo.hpp"
#include <KLocalizedString>

#include <cmath>
#include <mlt++/MltProfile.h>

namespace {
// Denominators come from profile files / project XML; a 0 there was an
// integer division by zero (SIGFPE) in every function below, and
// numerator*100 could overflow int. -1 marks a degenerate ratio so two
// corrupt profiles do not compare equal/compatible by both being 0.
qint64 scaledRatio(int numerator, int denominator)
{
    return denominator > 0 ? qint64(numerator) * 100 / denominator : -1;
}
// Rational comparison with a small tolerance: scaledRatio truncation
// makes 24000/1001 (23.976) equal to 2397/100 (23.97).
bool ratioMatches(int numA, int denA, int numB, int denB)
{
    if (denA <= 0 || denB <= 0) {
        return false;
    }
    return std::fabs(double(numA) / denA - double(numB) / denB) < 0.001;
}
} // namespace

bool ProfileInfo::operator==(const ProfileInfo &other) const
{
    const qint64 fps = scaledRatio(frame_rate_num(), frame_rate_den());
    const qint64 sar = scaledRatio(sample_aspect_num(), sample_aspect_den());
    const qint64 dar = scaledRatio(display_aspect_num(), display_aspect_den());
    if (fps < 0 || sar < 0 || dar < 0) {
        return false;
    }
    return ratioMatches(frame_rate_num(), frame_rate_den(), other.frame_rate_num(), other.frame_rate_den()) && other.width() == width() &&
           other.height() == height() && other.progressive() == progressive() &&
           (progressive() ? true : other.bottom_field_first() == bottom_field_first()) &&
           ratioMatches(sample_aspect_num(), sample_aspect_den(), other.sample_aspect_num(), other.sample_aspect_den()) &&
           ratioMatches(display_aspect_num(), display_aspect_den(), other.display_aspect_num(), other.display_aspect_den()) &&
           other.colorspace() == colorspace();
}

bool ProfileInfo::isCompatible(std::unique_ptr<ProfileInfo> &other) const
{
    return ratioMatches(frame_rate_num(), frame_rate_den(), other->frame_rate_num(), other->frame_rate_den());
}

bool ProfileInfo::isCompatible(Mlt::Profile *other) const
{
    return ratioMatches(frame_rate_num(), frame_rate_den(), other->frame_rate_num(), other->frame_rate_den());
}

bool ProfileInfo::hasValidFps() const
{
    if (frame_rate_den() <= 0 || frame_rate_num() <= 0) {
        return false;
    }
    const double fps = double(frame_rate_num()) / frame_rate_den();
    // Standard rational rates. Comparing against the decimal spellings
    // (23.98/29.97/59.94) with qFuzzyCompare rejected every real NTSC
    // profile: 24000/1001 = 23.976024... is not fuzzy-equal to 23.98.
    for (double standard : {24000.0 / 1001.0, 30000.0 / 1001.0, 48000.0 / 1001.0, 60000.0 / 1001.0, 120000.0 / 1001.0}) {
        if (std::fabs(fps - standard) < 0.01) {
            return true;
        }
    }
    double fps_int;
    const double fps_frac = std::modf(fps, &fps_int);
    // Integer fps
    return fps_frac == 0.;
}

const QString ProfileInfo::descriptiveString() const
{
    QString data = description();
    if (!data.isEmpty()) {
        data.append(QLatin1Char(' '));
    }
    QString fps_str;
    if (frame_rate_den() > 0 && frame_rate_num() % frame_rate_den() == 0) {
        fps_str = QString::number(frame_rate_num() / frame_rate_den());
    } else {
        fps_str = QString::number(frame_rate_den() > 0 ? double(frame_rate_num()) / frame_rate_den() : 0., 'f', 2);
    }
    data.append(QStringLiteral("(%1x%2, %3fps)").arg(width()).arg(height()).arg(fps_str));
    return data;
}

const QString ProfileInfo::dialogDescriptiveString() const
{
    QString text;
    if (frame_rate_den() > 0 && frame_rate_num() % frame_rate_den() == 0) {
        text = QString::number(frame_rate_num() / frame_rate_den());
    } else {
        text = QString::number(frame_rate_den() > 0 ? double(frame_rate_num()) / frame_rate_den() : 0., 'f', 2);
    }
    text.append(i18nc("frames per second", "fps"));
    if (!progressive()) {
        text.append(i18n(" interlaced"));
    }
    return text;
}

const QString ProfileInfo::profileKey() const
{
    return QStringLiteral("%1x%2_%3_%4").arg(width()).arg(height()).arg(frame_rate_num()).arg(frame_rate_den());
}
