#pragma once

#include <QByteArray>
#include <QString>
#include <QtGlobal>

namespace sabr {

class SabrMediaCache
{
public:
    explicit SabrMediaCache(const QString &dirPath = QString(),
                            qint64 maxBytes = 128LL * 1024 * 1024);

    static QString defaultDirPath();

    QByteArray get(const QString &videoId, int itag, quint64 lmt,
                   int seq) const;
    void put(const QString &videoId, int itag, quint64 lmt, int seq,
             const QByteArray &data);
    void clearAll();
    qint64 totalBytes() const;

private:
    QString filePath(const QString &videoId, int itag, quint64 lmt,
                     int seq) const;
    qint64 scanTotalBytes() const;
    void enforceLimit();

    QString m_dir;
    qint64 m_maxBytes = 128LL * 1024 * 1024;
    mutable qint64 m_cachedBytes = -1;
};

} // namespace sabr
