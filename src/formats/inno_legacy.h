#pragma once

#include "codecs/stream.h"

namespace extract::formats::inno {
enum class Digest { adler32, crc32, md5, sha1, sha256 };
enum class CallFilter { full32, low24, signed24 };

struct Location {
    std::uint64_t start = 0, suboffset = 0, size = 0, packed = 0;
    std::uint32_t first = 0, last = 0, checksum = 0;
    std::wstring hash;
    std::uint8_t flags = 0;
    bool bzip = false;
    std::vector<std::size_t> files;
};

struct LegacyFile {
    std::uint32_t index, location;
    std::wstring destination;
    std::array<std::wstring, 4> conditions;
    unsigned type = 0;
};

struct LegacyVersion {
    unsigned number;
    bool unicode, win16;
    std::wstring display;
};

struct LegacyCatalog {
    std::vector<LegacyFile> files;
    std::vector<MissingExternalFile> missing_external_files;
    std::vector<Location> locations;
    codecs::Compression method = codecs::Compression::deflate;
    Digest digest = Digest::adler32;
    CallFilter filter = CallFilter::full32;
    unsigned slices_per_disk = 1, generated = 0;
};

std::wstring hex_string(io::Bytes bytes);
std::optional<LegacyVersion> legacy_version(std::wstring_view id);
LegacyCatalog read_legacy_catalog(const LegacyVersion& version, io::Bytes metadata, io::Bytes location_data);
} // namespace extract::formats::inno
