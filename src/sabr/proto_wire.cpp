#include "proto_wire.h"

namespace sabr {

void ProtoWriter::writeVarint(quint64 value)
{
    while (value >= 0x80u) {
        m_buf.append(static_cast<char>((value & 0x7Fu) | 0x80u));
        value >>= 7;
    }
    m_buf.append(static_cast<char>(value & 0x7Fu));
}

void ProtoWriter::writeTag(quint32 fieldNumber, WireType wireType)
{
    const quint64 tag =
        (static_cast<quint64>(fieldNumber) << 3) | static_cast<quint64>(wireType);
    writeVarint(tag);
}

void ProtoWriter::writeInt32(quint32 fieldNumber, qint32 value)
{
    writeTag(fieldNumber, WireType::Varint);
    writeVarint(static_cast<quint64>(static_cast<qint64>(value)));
}

void ProtoWriter::writeInt64(quint32 fieldNumber, qint64 value)
{
    writeTag(fieldNumber, WireType::Varint);
    writeVarint(static_cast<quint64>(value));
}

void ProtoWriter::writeUInt64(quint32 fieldNumber, quint64 value)
{
    writeTag(fieldNumber, WireType::Varint);
    writeVarint(value);
}

void ProtoWriter::writeBool(quint32 fieldNumber, bool value)
{
    writeTag(fieldNumber, WireType::Varint);
    writeVarint(value ? 1u : 0u);
}

void ProtoWriter::writeBytes(quint32 fieldNumber, const QByteArray &bytes)
{
    writeTag(fieldNumber, WireType::LengthDelimited);
    writeVarint(static_cast<quint64>(bytes.size()));
    m_buf.append(bytes);
}

void ProtoWriter::writeString(quint32 fieldNumber, const QString &text)
{
    writeBytes(fieldNumber, text.toUtf8());
}

void ProtoWriter::writeMessage(quint32 fieldNumber, const QByteArray &encoded)
{
    writeBytes(fieldNumber, encoded);
}

ProtoReader::ProtoReader(const QByteArray &data)
    : m_data(data.constData())
    , m_size(data.size())
{
}

ProtoReader::ProtoReader(const char *data, int size)
    : m_data(data)
    , m_size(size)
{
}

bool ProtoReader::readVarint(quint64 *valueOut)
{
    quint64 result = 0;
    int shift = 0;
    while (m_pos < m_size) {
        const quint8 b = static_cast<quint8>(m_data[m_pos++]);
        if (shift >= 64 || (shift == 63 && b > 1)) {
            m_error = true;
            return false;
        }
        result |= static_cast<quint64>(b & 0x7Fu) << shift;
        if ((b & 0x80u) == 0) {
            if (valueOut)
                *valueOut = result;
            return true;
        }
        shift += 7;
    }
    m_error = true;
    return false;
}

bool ProtoReader::nextField(quint32 *fieldNumberOut, WireType *wireTypeOut)
{
    if (m_error || m_pos >= m_size)
        return false;
    quint64 tag = 0;
    if (!readVarint(&tag))
        return false;
    const quint32 field = static_cast<quint32>(tag >> 3);
    const quint8 wt = static_cast<quint8>(tag & 0x07u);
    if (field == 0) {
        m_error = true;
        return false;
    }
    if (fieldNumberOut)
        *fieldNumberOut = field;
    if (wireTypeOut)
        *wireTypeOut = static_cast<WireType>(wt);
    return true;
}

bool ProtoReader::readInt32(qint32 *valueOut)
{
    quint64 v = 0;
    if (!readVarint(&v))
        return false;
    if (valueOut)
        *valueOut = static_cast<qint32>(static_cast<qint64>(v));
    return true;
}

bool ProtoReader::readInt64(qint64 *valueOut)
{
    quint64 v = 0;
    if (!readVarint(&v))
        return false;
    if (valueOut)
        *valueOut = static_cast<qint64>(v);
    return true;
}

bool ProtoReader::readUInt64(quint64 *valueOut)
{
    return readVarint(valueOut);
}

bool ProtoReader::readBool(bool *valueOut)
{
    quint64 v = 0;
    if (!readVarint(&v))
        return false;
    if (valueOut)
        *valueOut = (v != 0);
    return true;
}

bool ProtoReader::readBytes(QByteArray *bytesOut)
{
    quint64 len = 0;
    if (!readVarint(&len))
        return false;
    if (len > static_cast<quint64>(m_size - m_pos)) {
        m_error = true;
        return false;
    }
    const int n = static_cast<int>(len);
    if (bytesOut)
        *bytesOut = QByteArray(m_data + m_pos, n);
    m_pos += n;
    return true;
}

bool ProtoReader::readString(QString *textOut)
{
    QByteArray raw;
    if (!readBytes(&raw))
        return false;
    if (textOut)
        *textOut = QString::fromUtf8(raw);
    return true;
}

bool ProtoReader::readPackedInt32(WireType wireType, QVector<qint32> *out)
{
    if (wireType == WireType::Varint) {
        qint32 v = 0;
        if (!readInt32(&v))
            return false;
        if (out)
            out->append(v);
        return true;
    }
    if (wireType == WireType::LengthDelimited) {
        QByteArray packed;
        if (!readBytes(&packed))
            return false;
        ProtoReader sub(packed);
        while (!sub.atEnd()) {
            qint32 v = 0;
            if (!sub.readInt32(&v)) {
                m_error = true;
                return false;
            }
            if (out)
                out->append(v);
        }
        return true;
    }
    return skipField(wireType);
}

bool ProtoReader::skipField(WireType wireType)
{
    switch (wireType) {
    case WireType::Varint: {
        quint64 dummy = 0;
        return readVarint(&dummy);
    }
    case WireType::Fixed64:
        if (m_size - m_pos < 8) {
            m_error = true;
            return false;
        }
        m_pos += 8;
        return true;
    case WireType::LengthDelimited:
        return readBytes(nullptr);
    case WireType::Fixed32:
        if (m_size - m_pos < 4) {
            m_error = true;
            return false;
        }
        m_pos += 4;
        return true;
    default:
        m_error = true;
        return false;
    }
}

} // namespace sabr
