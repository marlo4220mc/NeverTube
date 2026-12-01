#pragma once

#include <QByteArray>
#include <QString>
#include <QVector>
#include <QtGlobal>

#include <utility>

namespace sabr {

enum class WireType : quint8
{
    Varint = 0,
    Fixed64 = 1,
    LengthDelimited = 2,
    Fixed32 = 5,
};

class ProtoWriter
{
public:
    void writeVarint(quint64 value);
    void writeTag(quint32 fieldNumber, WireType wireType);
    void writeInt32(quint32 fieldNumber, qint32 value);
    void writeInt64(quint32 fieldNumber, qint64 value);
    void writeUInt64(quint32 fieldNumber, quint64 value);
    void writeBool(quint32 fieldNumber, bool value);
    void writeBytes(quint32 fieldNumber, const QByteArray &bytes);
    void writeString(quint32 fieldNumber, const QString &text);
    void writeMessage(quint32 fieldNumber, const QByteArray &encoded);

    const QByteArray &data() const { return m_buf; }
    QByteArray take() { return std::move(m_buf); }

private:
    QByteArray m_buf;
};

class ProtoReader
{
public:
    explicit ProtoReader(const QByteArray &data);
    ProtoReader(const char *data, int size);

    bool atEnd() const { return m_pos >= m_size; }
    bool hasError() const { return m_error; }

    bool nextField(quint32 *fieldNumberOut, WireType *wireTypeOut);
    bool readVarint(quint64 *valueOut);
    bool readInt32(qint32 *valueOut);
    bool readInt64(qint64 *valueOut);
    bool readUInt64(quint64 *valueOut);
    bool readBool(bool *valueOut);
    bool readBytes(QByteArray *bytesOut);
    bool readString(QString *textOut);
    bool readPackedInt32(WireType wireType, QVector<qint32> *out);
    bool skipField(WireType wireType);

private:
    const char *m_data = nullptr;
    int m_size = 0;
    int m_pos = 0;
    bool m_error = false;
};

} // namespace sabr
