#pragma once

#include <QByteArray>
#include <QtGlobal>

#include <functional>

namespace sabr {

enum class UmpPartId : quint32
{
    MediaHeader = 20,
    Media = 21,
    MediaEnd = 22,
    LiveMetadata = 31,
    NextRequestPolicy = 35,
    FormatInitializationMetadata = 42,
    SabrRedirect = 43,
    SabrError = 44,
    SabrSeek = 45,
    ReloadPlayerResponse = 46,
    SabrContextUpdate = 57,
    StreamProtectionStatus = 58,
    SabrContextSendingPolicy = 59,
};

bool umpReadVarint(const char *data, int len, int *consumedOut,
                   quint32 *valueOut);
void umpWriteVarint(QByteArray &out, quint32 value);

class UmpStreamParser
{
public:
    using PartCallback =
        std::function<void(quint32 partId, const char *data, int size)>;

    void reset();
    void feed(const QByteArray &chunk, const PartCallback &onPart);
    bool hasPendingBytes() const { return m_offset < m_buf.size(); }

private:
    QByteArray m_buf;
    int m_offset = 0;
};

} // namespace sabr
