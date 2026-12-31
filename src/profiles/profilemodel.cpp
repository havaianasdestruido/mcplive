/*
   SPDX-FileCopyrightText: 2017 Nicolas Carion
   SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
   This file is part of Kdenlive. See www.kdenlive.org.
*/

#include "profilemodel.hpp"
#include "core.h"
#include "kdenlive_debug.h"
#include "kdenlivesettings.h"
#include <KLocalizedString>

#include <KMessageWidget>
#include <QDir>
#include <QFile>
#include <climits>
#include <memory>

ProfileModel::ProfileModel(const QString &path)
    : m_path(path)
    , m_invalid(false)
    , m_bottom_field_first(false)
{
    if (!QFile::exists(path) && path.contains(QLatin1Char('/'))) {
        qCWarning(KDENLIVE_LOG) << "WARNING, COULD NOT FIND PROFILE " << path << ". We will default to DV_PAL profile";
        m_invalid = true;
    }
    if (!path.contains(QLatin1Char('/'))) {
        QDir mltDir(KdenliveSettings::mltpath());
        if (!mltDir.exists(path)) {
            qCWarning(KDENLIVE_LOG) << "WARNING, COULD NOT FIND MLT PROFILE " << path << ". We will default to DV_PAL profile";
            m_invalid = true;
        }
    }
    QFile f(path);
    if (f.open(QFile::ReadOnly | QFile::Text)) {
        int lineCt = 0;
        QTextStream in(&f);
        while (!in.atEnd() && lineCt < 30) {
            ++lineCt;
            const QString line = in.readLine().trimmed();
            // Only a well-formed "bottom_field_first=<int>" line counts. A
            // malformed/comment line mentioning the key used to crash here
            // (split("=").at(1) on a one-element list), and lineCt was never
            // incremented, so the whole file was scanned.
            if (line.startsWith(QStringLiteral("bottom_field_first"))) {
                const QStringList parts = line.split(QLatin1Char('='));
                if (parts.size() == 2) {
                    m_bottom_field_first = parts.at(1).trimmed().toInt() == 1;
                }
                break;
            }
        }
        f.close();
    }
    m_profile = std::make_unique<Mlt::Profile>(path.toUtf8().constData());
    const char *desc = qstrdup(m_profile->description());
    m_description = QString(desc);
    delete[] desc;
}

bool ProfileModel::is_valid() const
{
    if (m_invalid || !m_profile->is_valid()) {
        return false;
    }
    // MLT accepts absurd dimensions/rates from a hand-edited or imported
    // profile file; reject them here so the repository skips the profile
    // instead of allocating frames for it. Same generous bounds as
    // ProfileParam::is_valid().
    if (width() <= 0 || height() <= 0 || width() > 16384 || height() > 16384) {
        return false;
    }
    const auto saneRatio = [](int num, int den, double maxRatio) {
        return num > 0 && den > 0 && num <= 10000000 && den <= 10000000 && double(num) / den <= maxRatio;
    };
    return saneRatio(frame_rate_num(), frame_rate_den(), 10000.) && saneRatio(sample_aspect_num(), sample_aspect_den(), 1000.) &&
           saneRatio(display_aspect_num(), display_aspect_den(), 1000.);
}

QString ProfileModel::description() const
{
    return m_description;
}

int ProfileModel::frame_rate_num() const
{
    return m_profile->frame_rate_num();
}

int ProfileModel::frame_rate_den() const
{
    return m_profile->frame_rate_den();
}

namespace {
double safeRatio(int numerator, int denominator)
{
    return denominator > 0 ? double(numerator) / denominator : 0.;
}
} // namespace

double ProfileModel::fps() const
{
    return m_profile->fps();
}

int ProfileModel::width() const
{
    return m_profile->width();
}

int ProfileModel::height() const
{
    return m_profile->height();
}

bool ProfileModel::progressive() const
{
    return m_profile->progressive();
}

bool ProfileModel::bottom_field_first() const
{
    return m_bottom_field_first;
}

int ProfileModel::sample_aspect_num() const
{
    return m_profile->sample_aspect_num();
}

int ProfileModel::sample_aspect_den() const
{
    return m_profile->sample_aspect_den();
}

double ProfileModel::sar() const
{
    return m_profile->sar();
}

int ProfileModel::display_aspect_num() const
{
    return m_profile->display_aspect_num();
}

int ProfileModel::display_aspect_den() const
{
    return m_profile->display_aspect_den();
}

double ProfileModel::dar() const
{
    return m_profile->dar();
}

int ProfileModel::is_explicit() const
{
    return m_profile->is_explicit();
}

int ProfileModel::colorspace() const
{
    return m_profile->colorspace();
}

QString ProfileModel::path() const
{
    return m_path;
}

mlt_profile ProfileModel::get_profile() const
{
    return m_profile->get_profile();
}

void ProfileModel::set_explicit(int b)
{
    m_profile->set_explicit(b);
}

ProfileParam::ProfileParam(int width, int height, int fpsNum, int fpsDen, int darNum, int darDen, int sarNum, int sarDen, int colorSpace, bool interlaced)
    : m_frame_rate_num(fpsNum)
    , m_frame_rate_den(fpsDen)
    , m_width(width)
    , m_height(height)
    , m_progressive(!interlaced)
    , m_bottom_field_first(false)
    , m_sample_aspect_num(sarNum)
    , m_sample_aspect_den(sarDen)
    , m_display_aspect_num(darNum)
    , m_display_aspect_den(darDen)
    , m_colorspace(colorSpace)

{
    m_fps = safeRatio(m_frame_rate_num, m_frame_rate_den);
    m_sar = safeRatio(m_sample_aspect_num, m_sample_aspect_den);
    m_dar = safeRatio(m_display_aspect_num, m_display_aspect_den);
}

ProfileParam::ProfileParam(QDomElement element)
    : m_description(element.attribute(QStringLiteral("description")))
    , m_frame_rate_num(element.attribute(QStringLiteral("frame_rate_num")).toInt())
    , m_frame_rate_den(element.attribute(QStringLiteral("frame_rate_den")).toInt())
    , m_progressive(element.attribute(QStringLiteral("progressive")).toInt() != 0)
    , m_bottom_field_first(element.attribute(QStringLiteral("bottom_field_first")).toInt() != 0)
    , m_sample_aspect_num(element.attribute(QStringLiteral("sample_aspect_num")).toInt())
    , m_sample_aspect_den(element.attribute(QStringLiteral("sample_aspect_den")).toInt())
    , m_display_aspect_num(element.attribute(QStringLiteral("display_aspect_num")).toInt())
    , m_display_aspect_den(element.attribute(QStringLiteral("display_aspect_den")).toInt())
    , m_colorspace(element.attribute(QStringLiteral("colorspace")).toInt())
{
    // Ensure profile has viable width / height
    int width = element.attribute(QStringLiteral("width")).toInt();
    int height = element.attribute(QStringLiteral("height")).toInt();
    // Only adjust positive odd dimensions: negative values stay untouched so
    // is_valid() rejects them instead of "adjusting" them further negative,
    // and INT_MAX must not overflow.
    if ((width > 0 && width % 2 == 1 && width < INT_MAX) || (height > 0 && height % 2 == 1 && height < INT_MAX)) {
        Q_EMIT pCore->displayBinMessage(
            i18n("The project profile is invalid (%1x%2), it was adjusted to %3x%4.", width, height,
                 width + (width > 0 ? width % 2 : 0), height + (height > 0 ? height % 2 : 0)),
            KMessageWidget::Warning);
        if (width > 0 && width < INT_MAX) {
            width += width % 2;
        }
        if (height > 0 && height < INT_MAX) {
            height += height % 2;
        }
        element.setAttribute(QStringLiteral("width"), width);
        element.setAttribute(QStringLiteral("height"), height);
    }
    // Reject absurd geometry/fps from corrupt or hostile project files:
    // unbounded values reach MLT profile allocation and crash the process
    // (e.g. 65535x65535 @ 100000fps). Clamp instead of trusting the file.
    const int clampedWidth = qBound(16, width, 16384) & ~1;
    const int clampedHeight = qBound(16, height, 16384) & ~1;
    if (clampedWidth != width || clampedHeight != height) {
        Q_EMIT pCore->displayBinMessage(
            i18n("The project profile is invalid (%1x%2), it was adjusted to %3x%4.", width, height, clampedWidth, clampedHeight),
            KMessageWidget::Warning);
        width = clampedWidth;
        height = clampedHeight;
        element.setAttribute(QStringLiteral("width"), width);
        element.setAttribute(QStringLiteral("height"), height);
    }
    if (m_frame_rate_num <= 0 || m_frame_rate_den <= 0 || double(m_frame_rate_num) / m_frame_rate_den > 1000.) {
        m_frame_rate_num = 25;
        m_frame_rate_den = 1;
        element.setAttribute(QStringLiteral("frame_rate_num"), m_frame_rate_num);
        element.setAttribute(QStringLiteral("frame_rate_den"), m_frame_rate_den);
    }
    m_width = width;
    m_height = height;
    m_fps = safeRatio(m_frame_rate_num, m_frame_rate_den);
    m_sar = safeRatio(m_sample_aspect_num, m_sample_aspect_den);
    m_dar = safeRatio(m_display_aspect_num, m_display_aspect_den);
}

ProfileParam::ProfileParam(ProfileInfo *p)
    : m_frame_rate_num(p->frame_rate_num())
    , m_frame_rate_den(p->frame_rate_den())
    , m_width(p->width())
    , m_height(p->height())
    , m_progressive(p->progressive())
    , m_bottom_field_first(p->bottom_field_first())
    , m_sample_aspect_num(p->sample_aspect_num())
    , m_sample_aspect_den(p->sample_aspect_den())
    , m_display_aspect_num(p->display_aspect_num())
    , m_display_aspect_den(p->display_aspect_den())
    , m_colorspace(p->colorspace())
    , m_fps(p->fps())
    , m_sar(p->sar())
    , m_dar(p->dar())
{
}

ProfileParam::ProfileParam(ProfileParam *p)
    : m_path(qstrdup(p->path().toUtf8().constData()))
    , m_description(p->description())
    , m_frame_rate_num(p->frame_rate_num())
    , m_frame_rate_den(p->frame_rate_den())
    , m_width(p->width())
    , m_height(p->height())
    , m_progressive(p->progressive())
    , m_bottom_field_first(p->bottom_field_first())
    , m_sample_aspect_num(p->sample_aspect_num())
    , m_sample_aspect_den(p->sample_aspect_den())
    , m_display_aspect_num(p->display_aspect_num())
    , m_display_aspect_den(p->display_aspect_den())
    , m_colorspace(p->colorspace())
    , m_fps(p->fps())
    , m_sar(p->sar())
    , m_dar(p->dar())
{
}

ProfileParam::ProfileParam(Mlt::Profile *p)
    : m_frame_rate_num(p->frame_rate_num())
    , m_frame_rate_den(p->frame_rate_den())
    , m_width(p->width())
    , m_height(p->height())
    , m_progressive(p->progressive())
    , m_bottom_field_first(false)
    , m_sample_aspect_num(p->sample_aspect_num())
    , m_sample_aspect_den(p->sample_aspect_den())
    , m_display_aspect_num(p->display_aspect_num())
    , m_display_aspect_den(p->display_aspect_den())
    , m_colorspace(p->colorspace())
    , m_fps(p->fps())
    , m_sar(p->sar())
    , m_dar(p->dar())
{
}
QString ProfileParam::path() const
{
    return m_path;
}
QString ProfileParam::description() const
{
    return m_description;
}
int ProfileParam::frame_rate_num() const
{
    return m_frame_rate_num;
}
int ProfileParam::frame_rate_den() const
{
    return m_frame_rate_den;
}
int ProfileParam::width() const
{
    return m_width;
}
int ProfileParam::height() const
{
    return m_height;
}
bool ProfileParam::progressive() const
{
    return m_progressive;
}
bool ProfileParam::bottom_field_first() const
{
    return m_bottom_field_first;
}
int ProfileParam::sample_aspect_num() const
{
    return m_sample_aspect_num;
}
int ProfileParam::sample_aspect_den() const
{
    return m_sample_aspect_den;
}
int ProfileParam::display_aspect_num() const
{
    return m_display_aspect_num;
}
int ProfileParam::display_aspect_den() const
{
    return m_display_aspect_den;
}
int ProfileParam::colorspace() const
{
    return m_colorspace;
}

double ProfileParam::fps() const
{
    return m_fps;
}
double ProfileParam::dar() const
{
    return m_dar;
}
double ProfileParam::sar() const
{
    return m_sar;
}
void ProfileParam::adjustDimensions()
{
    if (m_width > 0 && m_width % 2 == 1 && m_width < INT_MAX) {
        m_width += 1;
    }
    if (m_height > 0 && m_height % 2 == 1 && m_height < INT_MAX) {
        m_height += 1;
    }
}

bool ProfileParam::is_valid() const
{
    // A profile coming from a project file / import must be sane before it
    // is handed to MLT and used for frame allocation. The old check let
    // height<=0, fps 0/1, zero aspect numerators and absurd resolutions
    // (e.g. width=2000000000) through. Bounds are generous: the profile
    // dialog itself caps size at 10000 and frame_num at 500000, 16K is
    // 15360 wide, and no real camera exceeds 10000 fps.
    if (m_width <= 0 || m_height <= 0 || m_width > 16384 || m_height > 16384) {
        return false;
    }
    const auto saneRatio = [](int num, int den, double maxRatio) {
        return num > 0 && den > 0 && num <= 10000000 && den <= 10000000 && double(num) / den <= maxRatio;
    };
    // Frame-rate bounds are tighter: melt segfaults at 1/10000, hangs at
    // 1/1000, and 500000/10000 renders empty despite being 50 fps (a30).
    const double fps = safeRatio(m_frame_rate_num, m_frame_rate_den);
    return m_frame_rate_num <= 100000 && m_frame_rate_den <= 100000 && fps >= 0.1 &&
           saneRatio(m_frame_rate_num, m_frame_rate_den, 10000.) && saneRatio(m_sample_aspect_num, m_sample_aspect_den, 1000.) &&
           saneRatio(m_display_aspect_num, m_display_aspect_den, 1000.);
}
