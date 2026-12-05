#include "sabr_cache.h"

#include "../stall_watchdog.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QStandardPaths>

#include <algorithm>

namespace sabr {

namespace {

bool isSafeId(const QString &s)
{
    if (s.isEmpty() || s.size() > 32)
        return false;
    for (QChar c : s) {
        if (!c.isLetterOrNumber() && c != QLatin1Char('_')
            && c != QLatin1Char('-'))
            return false;
    }
    return true;
}

} // namespace

QString SabrMediaCache::defaultDirPath()
{
    const QString base =
        QStandardPaths::writableLocation(QStandardPaths::CacheLocation);
    const QString root = base.isEmpty()
        ? QDir::tempPath() + QStringLiteral("/nevertube")
        : base;
    return root + QStringLiteral("/sabr_cache");
}

SabrMediaCache::SabrMediaCache(const QString &dirPath, qint64 maxBytes)
    : m_dir(dirPath.isEmpty() ? defaultDirPath() : dirPath)
    , m_maxBytes(maxBytes)
{
}

QString SabrMediaCache::filePath(const QString &videoId, int itag, quint64 lmt,
                                 int seq) const
{
    return m_dir + QLatin1Char('/') + videoId + QLatin1Char('_')
        + QString::number(itag) + QLatin1Char('_') + QString::number(lmt)
        + QLatin1Char('_') + QString::number(seq) + QStringLiteral(".bin");
}

QByteArray SabrMediaCache::get(const QString &videoId, int itag, quint64 lmt,
                               int seq) const
{
    nt::GuiPhaseScope phase("cache::get");
    if (!isSafeId(videoId) || itag <= 0 || seq <= 0)
        return QByteArray();
    const QString path = filePath(videoId, itag, lmt, seq);
    QFile f(path);
    if (!f.exists() || !f.open(QIODevice::ReadOnly))
        return QByteArray();
    const QByteArray data = f.readAll();
    f.close();
    // Touch mtime on read so LRU keeps hot segments.
    QFile touch(path);
    if (touch.open(QIODevice::ReadWrite)) {
        touch.setFileTime(QDateTime::currentDateTimeUtc(),
                          QFileDevice::FileModificationTime);
        touch.close();
    }
    return data;
}

void SabrMediaCache::put(const QString &videoId, int itag, quint64 lmt, int seq,
                         const QByteArray &data)
{
    nt::GuiPhaseScope phase("cache::put");
    if (!isSafeId(videoId) || itag <= 0 || seq <= 0 || data.isEmpty()
        || data.size() > m_maxBytes)
        return;
    QDir().mkpath(m_dir);
    const QString path = filePath(videoId, itag, lmt, seq);
    if (QFile::exists(path))
        return;
    const QString tmp = path + QStringLiteral(".tmp");
    {
        QFile f(tmp);
        if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate))
            return;
        if (f.write(data) != data.size()) {
            f.close();
            QFile::remove(tmp);
            return;
        }
        f.close();
    }
    if (!QFile::rename(tmp, path)) {
        QFile::remove(tmp);
        return;
    }
    if (m_cachedBytes < 0)
        m_cachedBytes = scanTotalBytes();
    else
        m_cachedBytes += data.size();
    if (m_cachedBytes > m_maxBytes)
        enforceLimit();
}

void SabrMediaCache::clearAll()
{
    QDir dir(m_dir);
    if (!dir.exists()) {
        m_cachedBytes = 0;
        return;
    }
    const QFileInfoList entries =
        dir.entryInfoList(QDir::Files | QDir::NoDotAndDotDot);
    for (const QFileInfo &fi : entries)
        QFile::remove(fi.absoluteFilePath());
    m_cachedBytes = 0;
}

qint64 SabrMediaCache::scanTotalBytes() const
{
    QDir dir(m_dir);
    if (!dir.exists())
        return 0;
    qint64 sum = 0;
    const QFileInfoList entries =
        dir.entryInfoList(QStringList{QStringLiteral("*.bin")}, QDir::Files);
    for (const QFileInfo &fi : entries)
        sum += fi.size();
    return sum;
}

qint64 SabrMediaCache::totalBytes() const
{
    if (m_cachedBytes < 0)
        m_cachedBytes = scanTotalBytes();
    return m_cachedBytes;
}

void SabrMediaCache::enforceLimit()
{
    if (m_maxBytes <= 0)
        return;
    QDir dir(m_dir);
    if (!dir.exists()) {
        m_cachedBytes = 0;
        return;
    }
    QFileInfoList entries =
        dir.entryInfoList(QStringList{QStringLiteral("*.bin")}, QDir::Files);
    qint64 sum = 0;
    for (const QFileInfo &fi : entries)
        sum += fi.size();
    if (sum <= m_maxBytes) {
        m_cachedBytes = sum;
        return;
    }

    std::sort(entries.begin(), entries.end(),
              [](const QFileInfo &a, const QFileInfo &b) {
                  return a.lastModified() < b.lastModified();
              });
    const qint64 target = (m_maxBytes * 9) / 10;
    for (const QFileInfo &fi : entries) {
        if (sum <= target)
            break;
        const qint64 sz = fi.size();
        if (QFile::remove(fi.absoluteFilePath()))
            sum -= sz;
    }
    m_cachedBytes = sum;
}

} // namespace sabr
