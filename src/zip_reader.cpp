#include "zip_reader.h"

#include <QStringList>
#include <QtGlobal>


namespace zip_reader
{
namespace
{

// ---------------------------------------------------------------------------
// CRC-32 (polynomial 0xEDB88320, the one ZIP uses)
// ---------------------------------------------------------------------------

const quint32 *crcTable()
{
    static quint32 table[256];
    static bool ready = false;
    if (!ready) {
        for (quint32 i = 0; i < 256; ++i) {
            quint32 c = i;
            for (int k = 0; k < 8; ++k)
                c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            table[i] = c;
        }
        ready = true;
    }
    return table;
}

// ---------------------------------------------------------------------------
// Little-endian helpers
// ---------------------------------------------------------------------------

static bool read16(const QByteArray &data, qint64 offset, quint16 *value)
{
    if (offset < 0 || offset + 2 > data.size())
        return false;
    const auto *p = reinterpret_cast<const uchar *>(data.constData() + offset);
    *value = quint16(p[0]) | (quint16(p[1]) << 8);
    return true;
}

static bool read32(const QByteArray &data, qint64 offset, quint32 *value)
{
    if (offset < 0 || offset + 4 > data.size())
        return false;
    const auto *p = reinterpret_cast<const uchar *>(data.constData() + offset);
    *value = quint32(p[0]) | (quint32(p[1]) << 8) | (quint32(p[2]) << 16)
             | (quint32(p[3]) << 24);
    return true;
}

static bool fail(QString *error, const QString &message)
{
    if (error)
        *error = message;
    return false;
}

// ---------------------------------------------------------------------------
// DEFLATE (RFC 1951)
// ---------------------------------------------------------------------------

// Reads bits LSB-first, as DEFLATE packs them.
class BitReader
{
public:
    explicit BitReader(const QByteArray &data) : m_data(data) {}

    // Returns 0/1, or -1 when the input is exhausted.
    int bit()
    {
        if (m_bitPos >= qint64(m_data.size()) * 8)
            return -1;
        const int value = (static_cast<uchar>(m_data.at(int(m_bitPos >> 3)))
                           >> (m_bitPos & 7)) & 1;
        ++m_bitPos;
        return value;
    }

    // n bits, LSB first. Returns -1 on truncation.
    int bits(int n)
    {
        int value = 0;
        for (int i = 0; i < n; ++i) {
            const int b = bit();
            if (b < 0)
                return -1;
            value |= b << i;
        }
        return value;
    }

    // Byte reads are only used by stored blocks, after aligning.
    bool alignToByte()
    {
        m_bitPos = (m_bitPos + 7) & ~qint64(7);
        return m_bitPos <= qint64(m_data.size()) * 8;
    }

    int byte()
    {
        if ((m_bitPos & 7) != 0 || m_bitPos >= qint64(m_data.size()) * 8)
            return -1;
        const int value = static_cast<uchar>(m_data.at(int(m_bitPos >> 3)));
        m_bitPos += 8;
        return value;
    }

    qint64 bytesLeft() const
    {
        return qint64(m_data.size()) - (m_bitPos >> 3);
    }

private:
    const QByteArray &m_data;
    qint64 m_bitPos = 0;
};

struct Huffman
{
    short count[16];
    short symbol[288];
    int used = 0;
};

// Builds the canonical table. Returns 0 when complete, > 0 when incomplete
// (allowed only for distances) and < 0 when over-subscribed.
static int construct(Huffman *h, const short *lengths, int n)
{
    for (int len = 0; len <= 15; ++len)
        h->count[len] = 0;
    for (int symbol = 0; symbol < n; ++symbol) {
        if (lengths[symbol] < 0 || lengths[symbol] > 15)
            return -1;
        h->count[lengths[symbol]]++;
    }
    h->used = n;
    if (h->count[0] == n)
        return 0; // no codes at all

    int left = 1;
    for (int len = 1; len <= 15; ++len) {
        left <<= 1;
        left -= h->count[len];
        if (left < 0)
            return left; // over-subscribed
    }

    short offsets[16] = {0};
    for (int len = 1; len < 15; ++len)
        offsets[len + 1] = static_cast<short>(offsets[len] + h->count[len]);
    for (int symbol = 0; symbol < n; ++symbol) {
        if (lengths[symbol] != 0)
            h->symbol[offsets[lengths[symbol]]++] = static_cast<short>(symbol);
    }
    return left;
}

static int decodeSymbol(BitReader *reader, const Huffman &h)
{
    int code = 0;
    int first = 0;
    int index = 0;
    for (int len = 1; len <= 15; ++len) {
        const int b = reader->bit();
        if (b < 0)
            return -1;
        code |= b;
        const int count = h.count[len];
        if (code - count < first) {
            const int at = index + (code - first);
            if (at < 0 || at >= h.used)
                return -1;
            return h.symbol[at];
        }
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    return -1;
}

static const short kLengthBase[29] = {
    3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43,
    51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
static const short kLengthExtra[29] = {
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3,
    3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
static const short kDistanceBase[30] = {
    1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385,
    513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
static const short kDistanceExtra[30] = {
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7,
    8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

static void fixedTables(Huffman *lit, Huffman *dist)
{
    short lengths[288];
    for (int i = 0; i < 144; ++i)
        lengths[i] = 8;
    for (int i = 144; i < 256; ++i)
        lengths[i] = 9;
    for (int i = 256; i < 280; ++i)
        lengths[i] = 7;
    for (int i = 280; i < 288; ++i)
        lengths[i] = 8;
    construct(lit, lengths, 288);

    short distLengths[32];
    for (int i = 0; i < 32; ++i)
        distLengths[i] = 5;
    construct(dist, distLengths, 32);
}

static const short kCodeLengthOrder[19] = {
    16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};

static bool readDynamicTables(BitReader *reader, Huffman *lit, Huffman *dist,
                              QString *error)
{
    int hlit = reader->bits(5);
    int hdist = reader->bits(5);
    int hclen = reader->bits(4);
    if (hlit < 0 || hdist < 0 || hclen < 0)
        return fail(error, QStringLiteral("truncated deflate header"));
    hlit += 257;
    hdist += 1;
    hclen += 4;
    if (hlit > 286 || hdist > 30)
        return fail(error, QStringLiteral("invalid deflate code counts"));

    short codeLengths[19] = {0};
    for (int i = 0; i < hclen; ++i) {
        const int value = reader->bits(3);
        if (value < 0)
            return fail(error, QStringLiteral("truncated deflate header"));
        codeLengths[kCodeLengthOrder[i]] = static_cast<short>(value);
    }
    Huffman codeLengthCode;
    if (construct(&codeLengthCode, codeLengths, 19) != 0)
        return fail(error, QStringLiteral("bad deflate code length code"));

    short lengths[286 + 30] = {0};
    const int total = hlit + hdist;
    int i = 0;
    while (i < total) {
        const int symbol = decodeSymbol(reader, codeLengthCode);
        if (symbol < 0)
            return fail(error, QStringLiteral("bad deflate code length"));
        if (symbol < 16) {
            lengths[i++] = static_cast<short>(symbol);
            continue;
        }
        int repeat = 0;
        short value = 0;
        if (symbol == 16) {
            if (i == 0)
                return fail(error, QStringLiteral("bad deflate repeat"));
            value = lengths[i - 1];
            const int extra = reader->bits(2);
            if (extra < 0)
                return fail(error, QStringLiteral("truncated deflate repeat"));
            repeat = 3 + extra;
        } else if (symbol == 17) {
            const int extra = reader->bits(3);
            if (extra < 0)
                return fail(error, QStringLiteral("truncated deflate repeat"));
            repeat = 3 + extra;
        } else {
            const int extra = reader->bits(7);
            if (extra < 0)
                return fail(error, QStringLiteral("truncated deflate repeat"));
            repeat = 11 + extra;
        }
        if (i + repeat > total)
            return fail(error, QStringLiteral("bad deflate repeat length"));
        for (int k = 0; k < repeat; ++k)
            lengths[i++] = value;
    }

    if (lengths[256] == 0)
        return fail(error, QStringLiteral("deflate stream has no end code"));
    if (construct(lit, lengths, hlit) != 0)
        return fail(error, QStringLiteral("bad deflate literal table"));
    if (construct(dist, lengths + hlit, hdist) < 0)
        return fail(error, QStringLiteral("bad deflate distance table"));
    return true;
}

static bool inflateBlock(BitReader *reader, const Huffman &lit,
                         const Huffman &dist, QByteArray *out,
                         quint32 maxOutput, QString *error)
{
    for (;;) {
        const int symbol = decodeSymbol(reader, lit);
        if (symbol < 0)
            return fail(error, QStringLiteral("bad deflate symbol"));
        if (symbol < 256) {
            if (quint32(out->size()) >= maxOutput)
                return fail(error, QStringLiteral("deflate output is too large"));
            out->append(static_cast<char>(symbol));
            continue;
        }
        if (symbol == 256)
            return true;

        const int lengthIndex = symbol - 257;
        if (lengthIndex < 0 || lengthIndex >= 29)
            return fail(error, QStringLiteral("bad deflate length code"));
        const int lengthExtra = reader->bits(kLengthExtra[lengthIndex]);
        if (lengthExtra < 0)
            return fail(error, QStringLiteral("truncated deflate length"));
        const int length = kLengthBase[lengthIndex] + lengthExtra;

        const int distSymbol = decodeSymbol(reader, dist);
        if (distSymbol < 0 || distSymbol >= 30)
            return fail(error, QStringLiteral("bad deflate distance code"));
        const int distExtra = reader->bits(kDistanceExtra[distSymbol]);
        if (distExtra < 0)
            return fail(error, QStringLiteral("truncated deflate distance"));
        const int distance = kDistanceBase[distSymbol] + distExtra;
        if (distance > out->size())
            return fail(error, QStringLiteral("deflate distance before start"));
        if (quint32(out->size()) + quint32(length) > maxOutput)
            return fail(error, QStringLiteral("deflate output is too large"));

        // Copies byte by byte: the ranges may overlap (RLE matches).
        int from = out->size() - distance;
        for (int k = 0; k < length; ++k)
            out->append(out->at(from + k));
    }
}

static bool inflateStored(BitReader *reader, QByteArray *out, quint32 maxOutput,
                          QString *error)
{
    if (!reader->alignToByte())
        return fail(error, QStringLiteral("truncated stored block"));
    const int lenLow = reader->byte();
    const int lenHigh = reader->byte();
    const int nlenLow = reader->byte();
    const int nlenHigh = reader->byte();
    if (lenLow < 0 || lenHigh < 0 || nlenLow < 0 || nlenHigh < 0)
        return fail(error, QStringLiteral("truncated stored block"));
    const int len = lenLow | (lenHigh << 8);
    const int nlen = nlenLow | (nlenHigh << 8);
    if ((len ^ 0xffff) != nlen)
        return fail(error, QStringLiteral("bad stored block length"));
    if (quint32(out->size()) + quint32(len) > maxOutput)
        return fail(error, QStringLiteral("deflate output is too large"));

    const int available = static_cast<int>(reader->bytesLeft());
    if (len > available)
        return fail(error, QStringLiteral("truncated stored block"));
    for (int i = 0; i < len; ++i) {
        const int b = reader->byte();
        if (b < 0)
            return fail(error, QStringLiteral("truncated stored block"));
        out->append(static_cast<char>(b));
    }
    return true;
}

} // namespace

quint32 crc32(const QByteArray &data)
{
    const quint32 *table = crcTable();
    quint32 crc = 0xffffffffu;
    const auto *p = reinterpret_cast<const uchar *>(data.constData());
    for (int i = 0; i < data.size(); ++i)
        crc = table[(crc ^ p[i]) & 0xff] ^ (crc >> 8);
    return crc ^ 0xffffffffu;
}

bool inflateRaw(const QByteArray &input, QByteArray *out, quint32 maxOutput,
                QString *error)
{
    if (!out)
        return fail(error, QStringLiteral("missing output buffer"));
    out->clear();
    out->reserve(qMin(maxOutput, quint32(1 << 20)));

    BitReader reader(input);
    for (;;) {
        const int final = reader.bit();
        const int type = reader.bits(2);
        if (final < 0 || type < 0)
            return fail(error, QStringLiteral("truncated deflate stream"));

        if (type == 0) {
            if (!inflateStored(&reader, out, maxOutput, error))
                return false;
        } else if (type == 1 || type == 2) {
            Huffman lit;
            Huffman dist;
            if (type == 1) {
                fixedTables(&lit, &dist);
            } else if (!readDynamicTables(&reader, &lit, &dist, error)) {
                return false;
            }
            if (!inflateBlock(&reader, lit, dist, out, maxOutput, error))
                return false;
        } else {
            return fail(error, QStringLiteral("invalid deflate block type"));
        }
        if (final == 1)
            return true;
    }
}

bool listEntries(const QByteArray &archive, QVector<Entry> *entries,
                 QString *error)
{
    if (!entries)
        return fail(error, QStringLiteral("missing entry list"));
    entries->clear();
    if (archive.size() < 22)
        return fail(error, QStringLiteral("not a zip archive"));

    constexpr quint32 kEndSignature = 0x06054b50;
    constexpr quint32 kEntrySignature = 0x02014b50;
    constexpr quint32 kLocalSignature = 0x04034b50;

    // The end record is at the end, but it may be followed by a comment of up
    // to 65535 bytes.
    qint64 endOffset = -1;
    const qint64 lowest = qMax<qint64>(0, archive.size() - (22 + 65535));
    for (qint64 i = archive.size() - 22; i >= lowest; --i) {
        quint32 signature = 0;
        if (read32(archive, i, &signature) && signature == kEndSignature) {
            endOffset = i;
            break;
        }
    }
    if (endOffset < 0)
        return fail(error, QStringLiteral("zip end record not found"));

    quint16 disk = 0;
    quint16 directoryDisk = 0;
    quint16 diskCount = 0;
    quint16 totalCount = 0;
    quint32 directorySize = 0;
    quint32 directoryOffset = 0;
    if (!read16(archive, endOffset + 4, &disk)
        || !read16(archive, endOffset + 6, &directoryDisk)
        || !read16(archive, endOffset + 8, &diskCount)
        || !read16(archive, endOffset + 10, &totalCount)
        || !read32(archive, endOffset + 12, &directorySize)
        || !read32(archive, endOffset + 16, &directoryOffset))
        return fail(error, QStringLiteral("truncated zip end record"));
    if (disk != 0 || directoryDisk != 0 || diskCount != totalCount)
        return fail(error, QStringLiteral("multi-disk zip is not supported"));
    if (totalCount == 0xffff || directoryOffset == 0xffffffff
        || directorySize == 0xffffffff)
        return fail(error, QStringLiteral("zip64 is not supported"));
    if (qint64(directoryOffset) + qint64(directorySize) > endOffset)
        return fail(error, QStringLiteral("zip directory out of bounds"));

    qint64 cursor = directoryOffset;
    for (quint16 i = 0; i < totalCount; ++i) {
        quint32 signature = 0;
        quint16 flags = 0;
        quint16 method = 0;
        quint32 crc = 0;
        quint32 compressedSize = 0;
        quint32 uncompressedSize = 0;
        quint16 nameLength = 0;
        quint16 extraLength = 0;
        quint16 commentLength = 0;
        quint32 localOffset = 0;
        if (!read32(archive, cursor, &signature) || signature != kEntrySignature
            || !read16(archive, cursor + 8, &flags)
            || !read16(archive, cursor + 10, &method)
            || !read32(archive, cursor + 16, &crc)
            || !read32(archive, cursor + 20, &compressedSize)
            || !read32(archive, cursor + 24, &uncompressedSize)
            || !read16(archive, cursor + 28, &nameLength)
            || !read16(archive, cursor + 30, &extraLength)
            || !read16(archive, cursor + 32, &commentLength)
            || !read32(archive, cursor + 42, &localOffset))
            return fail(error, QStringLiteral("truncated zip directory"));

        const qint64 recordLength = 46 + nameLength + extraLength + commentLength;
        if (cursor + recordLength > endOffset)
            return fail(error, QStringLiteral("zip directory out of bounds"));
        if ((flags & 0x0001) != 0 || (flags & 0x0040) != 0)
            return fail(error, QStringLiteral("encrypted zip is not supported"));
        if (method != 0 && method != 8)
            return fail(error, QStringLiteral("unsupported zip compression"));
        if (compressedSize == 0xffffffff || uncompressedSize == 0xffffffff
            || localOffset == 0xffffffff)
            return fail(error, QStringLiteral("zip64 is not supported"));
        if (uncompressedSize > kMaxEntrySize)
            return fail(error, QStringLiteral("zip entry is too large"));

        const QByteArray nameBytes =
            archive.mid(int(cursor + 46), nameLength);
        const QString name = QString::fromUtf8(nameBytes);
        if (name.isEmpty() || name.contains(QChar::Null)
            || name.contains(QLatin1Char('\\'))
            || name.startsWith(QLatin1Char('/'))
            || name.split(QLatin1Char('/')).contains(QStringLiteral("..")))
            return fail(error, QStringLiteral("unsafe zip entry name"));

        quint32 localSignature = 0;
        quint16 localNameLength = 0;
        quint16 localExtraLength = 0;
        if (!read32(archive, localOffset, &localSignature)
            || localSignature != kLocalSignature
            || !read16(archive, qint64(localOffset) + 26, &localNameLength)
            || !read16(archive, qint64(localOffset) + 28, &localExtraLength))
            return fail(error, QStringLiteral("bad zip local header"));
        const qint64 payload = qint64(localOffset) + 30 + localNameLength
                               + localExtraLength;
        if (payload + qint64(compressedSize) > qint64(directoryOffset))
            return fail(error, QStringLiteral("zip payload out of bounds"));

        if (!name.endsWith(QLatin1Char('/'))) {
            Entry entry;
            entry.name = name;
            entry.method = method;
            entry.crc = crc;
            entry.compressedSize = compressedSize;
            entry.uncompressedSize = uncompressedSize;
            entry.localOffset = localOffset;
            entries->append(entry);
        }
        cursor += recordLength;
    }

    if (entries->isEmpty())
        return fail(error, QStringLiteral("zip has no files"));
    return true;
}

bool readEntry(const QByteArray &archive, const Entry &entry, QByteArray *out,
               QString *error)
{
    if (!out)
        return fail(error, QStringLiteral("missing output buffer"));
    out->clear();

    quint32 localSignature = 0;
    quint16 nameLength = 0;
    quint16 extraLength = 0;
    if (!read32(archive, entry.localOffset, &localSignature)
        || localSignature != 0x04034b50
        || !read16(archive, qint64(entry.localOffset) + 26, &nameLength)
        || !read16(archive, qint64(entry.localOffset) + 28, &extraLength))
        return fail(error, QStringLiteral("bad zip local header"));

    const qint64 payload = qint64(entry.localOffset) + 30 + nameLength
                           + extraLength;
    if (payload + qint64(entry.compressedSize) > archive.size())
        return fail(error, QStringLiteral("zip entry out of bounds"));
    if (entry.uncompressedSize > kMaxEntrySize)
        return fail(error, QStringLiteral("zip entry is too large"));

    const QByteArray compressed =
        archive.mid(int(payload), int(entry.compressedSize));
    if (entry.method == 0) {
        if (entry.compressedSize != entry.uncompressedSize)
            return fail(error, QStringLiteral("bad stored zip entry"));
        *out = compressed;
    } else if (entry.method == 8) {
        if (!inflateRaw(compressed, out, kMaxEntrySize, error))
            return false;
        if (out->size() != int(entry.uncompressedSize))
            return fail(error, QStringLiteral("zip entry size mismatch"));
    } else {
        return fail(error, QStringLiteral("unsupported zip compression"));
    }

    if (crc32(*out) != entry.crc)
        return fail(error, QStringLiteral("zip entry crc mismatch"));
    return true;
}

} // namespace zip_reader