#include "ump_parser.h"

namespace sabr {

namespace {

int umpVarintSize(quint8 prefix)
{
    if (prefix < 128)
        return 1;
    if (prefix < 192)
        return 2;
    if (prefix < 224)
        return 3;
    if (prefix < 240)
        return 4;
    return 5;
}

} // namespace

bool umpReadVarint(const char *data, int len, int *consumedOut,
                   quint32 *valueOut)
{
    if (!data || len <= 0)
        return false;
    const quint8 prefix = static_cast<quint8>(data[0]);
    const int size = umpVarintSize(prefix);
    if (len < size)
        return false;

    quint32 result = 0;
    int shift = 0;
    if (size != 5) {
        shift = 8 - size;
        const quint32 mask = (1u << shift) - 1u;
        result |= static_cast<quint32>(prefix) & mask;
    }
    for (int i = 1; i < size; ++i) {
        result |= static_cast<quint32>(static_cast<quint8>(data[i])) << shift;
        shift += 8;
    }
    if (consumedOut)
        *consumedOut = size;
    if (valueOut)
        *valueOut = result;
    return true;
}

void umpWriteVarint(QByteArray &out, quint32 value)
{
    if (value < 128u) {
        out.append(static_cast<char>(value));
    } else if (value < 16384u) {
        out.append(static_cast<char>((value & 0x3Fu) | 0x80u));
        out.append(static_cast<char>(value >> 6));
    } else if (value < 2097152u) {
        out.append(static_cast<char>((value & 0x1Fu) | 0xC0u));
        out.append(static_cast<char>((value >> 5) & 0xFFu));
        out.append(static_cast<char>(value >> 13));
    } else if (value < 268435456u) {
        out.append(static_cast<char>((value & 0x0Fu) | 0xE0u));
        out.append(static_cast<char>((value >> 4) & 0xFFu));
        out.append(static_cast<char>((value >> 12) & 0xFFu));
        out.append(static_cast<char>(value >> 20));
    } else {
        out.append(static_cast<char>(0xF0u));
        out.append(static_cast<char>(value & 0xFFu));
        out.append(static_cast<char>((value >> 8) & 0xFFu));
        out.append(static_cast<char>((value >> 16) & 0xFFu));
        out.append(static_cast<char>((value >> 24) & 0xFFu));
    }
}

void UmpStreamParser::reset()
{
    m_buf.clear();
    m_offset = 0;
}

void UmpStreamParser::feed(const QByteArray &chunk, const PartCallback &onPart)
{
    if (!chunk.isEmpty())
        m_buf.append(chunk);

    while (m_offset < m_buf.size()) {
        const char *ptr = m_buf.constData() + m_offset;
        const int avail = m_buf.size() - m_offset;

        int c1 = 0;
        quint32 partId = 0;
        if (!umpReadVarint(ptr, avail, &c1, &partId))
            break;

        int c2 = 0;
        quint32 partSize = 0;
        if (!umpReadVarint(ptr + c1, avail - c1, &c2, &partSize))
            break;

        const int headerBytes = c1 + c2;
        if (partSize > static_cast<quint32>(avail - headerBytes))
            break;

        const int payloadSize = static_cast<int>(partSize);
        if (onPart)
            onPart(partId, ptr + headerBytes, payloadSize);

        m_offset += headerBytes + payloadSize;
    }

    if (m_offset >= m_buf.size()) {
        m_buf.clear();
        m_offset = 0;
    } else if (m_offset > 65536) {
        m_buf.remove(0, m_offset);
        m_offset = 0;
    }
}

} // namespace sabr
