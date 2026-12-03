#pragma once

#include <QByteArray>
#include <QString>
#include <QVector>

// Minimal, defensive ZIP reader for the Google Takeout import.
//
// It does NOT extract files to disk and does NOT depend on zlib or on Qt's
// private zip helpers: the raw DEFLATE decoder (RFC 1951) lives here, so the
// same code works on Linux and on the Windows MSVC build.
//
// It only accepts what the importer needs: single-disk, non-ZIP64 archives
// without encryption, whose entries use STORE (0) or DEFLATE (8), have safe
// relative paths, and expand to at most kMaxEntrySize bytes.
namespace zip_reader
{

// The hard cap for one decompressed entry. Takeout CSVs are tiny; anything
// bigger is either corruption or a zip bomb.
constexpr quint32 kMaxEntrySize = 64u * 1024u * 1024u;

struct Entry
{
    QString name;
    quint16 method = 0;
    quint32 crc = 0;
    quint32 compressedSize = 0;
    quint32 uncompressedSize = 0;
    quint32 localOffset = 0;
};

// Reads the central directory. Returns false (and fills `error`) when the
// archive cannot be read safely.
bool listEntries(const QByteArray &archive, QVector<Entry> *entries,
                 QString *error);

// Extracts one entry and verifies its CRC and sizes.
bool readEntry(const QByteArray &archive, const Entry &entry, QByteArray *out,
               QString *error);

// Raw DEFLATE (RFC 1951) decoder. `maxOutput` bounds the result.
bool inflateRaw(const QByteArray &input, QByteArray *out, quint32 maxOutput,
                QString *error);

// CRC-32 (the one ZIP stores), exposed for the selftest.
quint32 crc32(const QByteArray &data);

} // namespace zip_reader