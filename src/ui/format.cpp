#include "format.h"

#include "../i18n.h"
#include "../models.h"
#include "theme.h"

#include <cmath>

#include <QDateTime>
#include <QRegularExpression>

QString fmtTime(double seconds)
{
    if (seconds <= 0)
        return QStringLiteral("0:00");
    const int total = static_cast<int>(seconds);
    const int h = total / 3600;
    const int m = (total % 3600) / 60;
    const int s = total % 60;
    if (h > 0)
        return QStringLiteral("%1:%2:%3")
            .arg(h)
            .arg(m, 2, 10, QChar('0'))
            .arg(s, 2, 10, QChar('0'));
    return QStringLiteral("%1:%2").arg(m).arg(s, 2, 10, QChar('0'));
}

QString durationLabel(int seconds)
{
    if (seconds <= 0)
        return QString();
    return fmtTime(seconds);
}

QString clockChip(double position, double duration, bool remaining)
{
    const QString elapsed = fmtTime(position);
    if (duration <= 0.0)
        return elapsed + QStringLiteral(" / ") + fmtTime(0.0);
    if (remaining)
        return elapsed + QStringLiteral(" / -")
               + fmtTime(qMax(0.0, duration - position));
    return elapsed + QStringLiteral(" / ") + fmtTime(duration);
}

QString compactCount(qint64 count)
{
    if (count <= 0)
        return QString();
    if (count >= 1000000) {
        const double v = count / 1000000.0;
        return QString::number(v >= 10 ? v : std::round(v * 10) / 10.0, 'f', v >= 10 ? 0 : 1)
            + QStringLiteral(" M");
    }
    if (count >= 1000) {
        const double v = count / 1000.0;
        return QString::number(v >= 10 ? v : std::round(v * 10) / 10.0, 'f', v >= 10 ? 0 : 1)
            + QStringLiteral(" K");
    }
    return QString::number(count);
}

QString humanBytes(qint64 bytes)
{
    if (bytes <= 0)
        return QString();
    if (bytes < 1024 * 1024)
        return QString::number(bytes / 1024) + QStringLiteral(" KB");
    if (bytes < 1024LL * 1024 * 1024)
        return QString::number(double(bytes) / (1024 * 1024), 'f', 1)
               + QStringLiteral(" MB");
    return QString::number(double(bytes) / (1024.0 * 1024.0 * 1024.0), 'f', 2)
           + QStringLiteral(" GB");
}

QString resolutionLabel(int height)
{
    if (height >= 2160)
        return QStringLiteral("%1p 4K").arg(height);
    if (height >= 720)
        return QStringLiteral("%1p HD").arg(height);
    return QStringLiteral("%1p").arg(height);
}

QString viewsLabel(qint64 count)
{
    const QString c = compactCount(count);
    return c.isEmpty() ? QString() : nt::tr("fmt.views").arg(c);
}

QString publishedLabel(const QString &publishedAt)
{
    if (publishedAt.isEmpty())
        return QString();
    const QDateTime date = QDateTime::fromString(publishedAt, Qt::ISODate);
    if (!date.isValid())
        return QString();
    const qint64 days = date.daysTo(QDateTime::currentDateTime());
    if (days < 1)
        return nt::tr("fmt.today");
    if (days < 7)
        return nt::tr("fmt.days").arg(days);
    if (days < 30)
        return nt::tr("fmt.weeks").arg(days / 7);
    if (days < 365)
        return nt::tr("fmt.months").arg(days / 30);
    return nt::tr("fmt.years").arg(days / 365);
}

QString metaLine(const VideoInfo &v)
{
    if (v.isPlaylist()) {
        QStringList parts;
        if (!v.channel.isEmpty())
            parts << v.channel;
        parts << nt::tr("fmt.playlist");
        if (v.playlistVideos > 0)
            parts << nt::tr("fmt.playlistVideos").arg(v.playlistVideos);
        return parts.join(nt::tr("fmt.metaSep"));
    }
    QStringList parts;
    if (!v.channel.isEmpty())
        parts << v.channel;
    if (v.viewCount > 0)
        parts << viewsLabel(v.viewCount);
    const QString pub = publishedLabel(v.publishedAt);
    if (!pub.isEmpty())
        parts << pub;
    return parts.join(nt::tr("fmt.metaSep"));
}

QString descriptionHtml(const QString &plain)
{
    // YouTube elides the VISIBLE text of a long link ("https://www.facebook.com/
    // p/Vaguens-61...") while the link itself goes to the full URL. Measured
    // against the real /next, the cut is 37 characters followed by "..."; the
    // parser already publishes the FULL url (see --selftest-desc-url), so the
    // full url is the href and the label stays short. This is the only place
    // that turns the plain description into links (Player and Channel), so
    // both surfaces show the same text and the same destination.
    constexpr int kUrlLabelChars = 37;
    const QString accent = nt::accentHex();
    // Compiled once: the pattern is a constant, and building the
    // QRegularExpression was by far the most expensive part of the call
    // (measured ~21 us/llamada with it per-call vs ~13 us with it cached).
    static const QRegularExpression urlRe(
        QStringLiteral(R"((https?://[^\s<]+))"));
    QString out;
    qsizetype last = 0;
    QRegularExpressionMatchIterator it = urlRe.globalMatch(plain);
    while (it.hasNext()) {
        const QRegularExpressionMatch m = it.next();
        out += plain.mid(last, m.capturedStart() - last).toHtmlEscaped();
        const QString url = m.captured(1);
        const QString label =
            url.size() > kUrlLabelChars
                ? url.left(kUrlLabelChars) + QStringLiteral("...")
                : url;
        out += QStringLiteral("<a href=\"") + url.toHtmlEscaped()
               + QStringLiteral("\" style=\"color:") + accent
               + QStringLiteral(";\">") + label.toHtmlEscaped()
               + QStringLiteral("</a>");
        last = m.capturedEnd();
    }
    out += plain.mid(last).toHtmlEscaped();
    out.replace(QLatin1Char('\n'), QStringLiteral("<br>"));
    return QStringLiteral("<style>a { text-decoration:none; }</style>") + out;
}