#include "formats/inno_legacy.h"
#include <algorithm>

namespace extract::formats::inno {
namespace {
// Byte counts in the packed TSetupHeader after its strings and table counts.
// The two bit indices refer to TSetupHeaderOption in that particular layout.
struct Header {
    unsigned version, strings, before_slices, before_method, after_method, option_bytes;
    int bzip_bit, encrypted_bit;
};
constexpr Header headers[] = {
    {10210,  7, 24, 0,  0, 4, -1, -1},
    {10325, 20, 40, 2,  0, 4, -1, -1},
    {20018, 20, 44, 4,  0, 5, 34, -1},
    {30000, 21, 44, 5,  0, 5, 32, -1},
    {30001, 21, 44, 5,  0, 5, 32, -1},
    {30003, 21, 44, 4,  0, 5, 33, -1},
    {30004, 21, 44, 5,  0, 5, 32, -1},
    {30005, 21, 44, 5,  0, 5, 32, -1},
    {40000, 23, 48, 5,  0, 5, 32, -1},
    {40001, 23, 48, 5,  0, 6, 32, -1},
    {40003, 23, 48, 5,  0, 6, 32, -1},
    {40005, 23, 48, 5,  0, 6, 32, -1},
    {40009, 23, 48, 5,  0, 6, 32, -1},
    {40010, 23, 48, 7,  0, 5, 32, -1},
    {40011, 23, 48, 7,  0, 5, 32, -1},
    {40100, 23, 48, 7,  0, 5, 32, -1},
    {40102, 23, 48, 7,  0, 5, 31, -1},
    {40103, 23, 48, 7,  0, 5, 31, -1},
    {40104, 23, 48, 7,  0, 5, 31, -1},
    {40105, 23, 48, 7,  0, 5, -1, -1},
    {40106, 23, 48, 7,  0, 5, -1, -1},
    {40108, 23, 48, 7,  0, 6, -1, -1},
    {40200, 23, 60, 7,  0, 6, -1, -1},
    {40201, 23, 60, 7,  0, 6, -1, -1},
    {40202, 23, 68, 7,  0, 6, -1, 41},
    {40203, 23, 68, 7,  0, 6, -1, 41},
    {40204, 27, 68, 7,  0, 6, -1, 41},
    {40205, 27, 68, 7,  0, 6, -1, 41},
    {40206, 27, 68, 7,  0, 6, -1, 41},
    {50000, 27, 68, 5,  0, 6, -1, 41},
    {50001, 27, 68, 5,  0, 6, -1, 41},
    {50003, 27, 68, 5,  0, 6, -1, 41},
    {50004, 27, 64, 5,  0, 6, -1, 41},
    {50100, 27, 64, 5,  2, 6, -1, 41},
    {50102, 27, 64, 5,  2, 6, -1, 41},
    {50107, 27, 64, 5,  2, 6, -1, 41},
    {50110, 27, 64, 5,  2, 6, -1, 41},
    {50113, 28, 64, 5,  2, 6, -1, 41},
    {50200, 28, 64, 5,  2, 6, -1, 41},
    {50201, 29, 64, 5, 10, 6, -1, 41},
    {50203, 29, 64, 5, 10, 6, -1, 41},
    {50300, 29, 64, 5, 10, 6, -1, 41},
    {50303, 29, 64, 5, 12, 6, -1, 39},
    {50305, 29, 64, 5, 12, 6, -1, 39},
    {50306, 29, 64, 5, 16, 6, -1, 39},
    {50307, 29, 64, 5, 16, 6, -1, 39},
    {50308, 30, 64, 5, 16, 6, -1, 38},
    {50309, 30, 68, 5, 16, 6, -1, 38},
    {50310, 30, 68, 5,  8, 6, -1, 37},
    {50402, 30, 68, 5,  8, 6, -1, 37},
    {50500, 31, 68, 5, 12, 6, -1, 37},
    {50506, 32, 68, 5, 12, 6, -1, 37},
    {50507, 32, 65, 5, 12, 6, -1, 37},
};

unsigned integer(io::Reader& r, bool win16) { return win16 ? r.u16() : r.u32(); }
void skip_strings(io::Reader& r, unsigned count) {
    for (unsigned i = 0; i < count; ++i) r.skip(r.u32());
}
void skip_records(io::Reader& r, unsigned count, unsigned strings, unsigned fixed) {
    for (unsigned i = 0; i < count; ++i) { skip_strings(r, strings); r.skip(fixed); }
}

std::wstring decode(io::Bytes raw, bool unicode, UINT page) {
    if (raw.empty()) return {};
    std::wstring text;
    if (unicode) {
        require(raw.size() % 2 == 0, Status::corrupt, L"Inno UTF-16 字符串长度无效。");
        io::Reader units(raw);
        text.reserve(raw.size() / 2);
        while (units.remaining()) text += static_cast<wchar_t>(units.u16());
        (void)platform::utf8(text);
    } else {
        if (!page) {
            require(std::all_of(raw.begin(), raw.end(), [](std::byte c) { return c < std::byte{0x80}; }),
                    Status::unsupported, L"Inno ANSI 路径或条件的代码页不明确。");
            page = 1252;
        }
        const auto* bytes = reinterpret_cast<const char*>(raw.data());
        const auto size = static_cast<int>(raw.size()); // bounded metadata block
        const int len = MultiByteToWideChar(page, MB_ERR_INVALID_CHARS, bytes, size, nullptr, 0);
        require(len > 0, Status::corrupt, L"Inno ANSI 字符串与安装包代码页不匹配。");
        text.resize(len);
        require(MultiByteToWideChar(page, MB_ERR_INVALID_CHARS, bytes, size, text.data(), len) == len,
                Status::corrupt, L"Inno ANSI 字符串解码失败。");
    }
    require(text.find(L'\0') == text.npos, Status::corrupt, L"Inno 路径或条件含空字符。");
    return text;
}

bool bit(io::Bytes options, int index) {
    return index >= 0 && (std::to_integer<unsigned>(options[static_cast<unsigned>(index) / 8]) & (1u << (index % 8)));
}

codecs::Compression compression(unsigned version, unsigned value) {
    if (version < 40205) ++value; // zip, bzip, LZMA
    else if (version == 40205 && value) ++value; // stored, bzip, LZMA
    require(value <= (version < 50309 ? 3u : 4u), Status::unsupported, L"Inno 使用了未知压缩方法。");
    return static_cast<codecs::Compression>(value);
}

unsigned option_size(unsigned bits, bool win16) {
    const unsigned bytes = (bits + 7) / 8;
    return !win16 && bytes == 3 ? 4 : bytes;
}

bool matches_lead_bytes(UINT cp, io::Bytes stored) {
    if (stored.empty()) return true;
    CPINFO info{};
    if (!GetCPInfo(cp, &info)) return false;
    std::array<unsigned char, 32> bits{};
    for (unsigned i = 0; i + 1 < MAX_LEADBYTES && info.LeadByte[i]; i += 2)
        for (unsigned n = info.LeadByte[i]; n <= info.LeadByte[i + 1]; ++n) bits[n / 8] |= 1u << (n % 8);
    return std::equal(bits.begin(), bits.end(), stored.begin(), [](unsigned char a, std::byte b) { return std::byte{a} == b; });
}

UINT read_languages(io::Reader& r, unsigned count, unsigned v, bool unicode, io::Bytes lead_bytes) {
    UINT page = 0;
    for (unsigned i = 0; i < count; ++i) {
        skip_strings(r, 5 + (v >= 40000 ? 2 : 0) + (v >= 40001 ? 3 : 0));
        const auto lang = r.u32();
        DWORD cp = 0;
        if (v >= 40202 && !unicode) cp = r.u32();
        if (!cp) GetLocaleInfoW(MAKELCID(lang, SORT_DEFAULT), LOCALE_IDEFAULTANSICODEPAGE | LOCALE_RETURN_NUMBER,
                                reinterpret_cast<LPWSTR>(&cp), sizeof(cp) / sizeof(wchar_t));
        if (!page && cp && IsValidCodePage(cp) && matches_lead_bytes(cp, lead_bytes)) page = cp;
        r.skip(16 + (v < 40100 ? 4 : 0) + (v >= 50203 ? 1 : 0));
    }
    if (page) return page;
    const auto system = GetACP();
    return matches_lead_bytes(system, lead_bytes) ? system : 0;
}

LegacyCatalog parse(const Header& layout, const LegacyVersion& version, io::Bytes raw, io::Bytes locations) {
    const auto v = layout.version;
    const bool sized = v == 10210;
    const bool win16 = version.win16;
    const unsigned windows_range = v < 10319 ? 8 : 20;
    io::Reader r(raw);
    io::Reader h = sized ? io::Reader(r.take(r.u32())) : r;
    skip_strings(h, layout.strings);
    const auto lead_bytes = !version.unicode && v >= 20006 ? h.take(32) : io::Bytes{};
    const unsigned languages = v >= 40000 ? h.u32() : unsigned(v >= 20001);
    const unsigned messages = v >= 40201 ? h.u32() : 0;
    const unsigned permissions = v >= 40100 ? h.u32() : 0;
    unsigned types = 0, components = 0, tasks = 0;
    if (v >= 20000) { types = h.u32(); components = h.u32(); tasks = h.u32(); }
    const auto dirs = integer(h, win16), files = integer(h, win16), count = integer(h, win16);
    // Match the independent location block before interpreting options in a shared-ID header.
    const auto digest_size = v < 40200 ? 4u : v < 50309 ? 16u : 20u;
    const bool bzip_flag = v >= 20017 && v < 40001;
    const unsigned flag_bits = 2 + bzip_flag + (v >= 40010) + (v >= 40100) + (v >= 40108) + (v >= 40200) +
        (v >= 40202) + (v >= 40205) + (v >= 50113) + 2 * (v >= 50507);
    const unsigned flag_bytes = option_size(flag_bits, win16);
    const unsigned record_size = (win16 ? 4 : 8) + 4 + (v >= 40001 ? 8 : 0) + (v >= 40000 ? 16 : 8) +
        digest_size + (win16 ? 12 : 16) + flag_bytes;
    require(locations.size() == std::uint64_t(count) * record_size, Status::corrupt, L"Inno 文件位置表长度错误。");
    for (unsigned i = 0; i < 7; ++i) require(integer(h, win16) <= raw.size(), Status::corrupt, L"Inno 表条目数越界。");
    std::size_t license_bytes = 0;
    if (sized) for (unsigned i = 0; i < 3; ++i) {
        const auto length = integer(h, win16);
        require(length <= raw.size() - license_bytes, Status::corrupt, L"Inno 许可文本越界。");
        license_bytes += length;
    }
    for (const auto n : {languages, messages, permissions, types, components, tasks, dirs, files})
        require(n <= raw.size(), Status::corrupt, L"Inno 表条目数越界。");
    h.skip(layout.before_slices);
    LegacyCatalog result;
    if (v >= 40000) result.slices_per_disk = h.u32();
    require(result.slices_per_disk >= 1 && result.slices_per_disk <= 26, Status::corrupt, L"Inno 分卷数无效。");
    h.skip(layout.before_method);
    if (v >= 40105) result.method = compression(v, h.u8());
    h.skip(layout.after_method);
    const auto options = h.take(win16 ? 3 : layout.option_bytes);
    const bool bzip_used = bit(options, layout.bzip_bit);
    // Before solid compression the per-file BZipped bit chooses bzip or zlib.
    if (bzip_used && v >= 40001) result.method = codecs::Compression::bzip2;
    require(!bit(options, layout.encrypted_bit), Status::unsupported, L"当前不支持加密的 Inno 安装包。");
    if (sized) require(h.remaining() == 0, Status::corrupt, L"Inno 头部记录长度不符。");
    else r = h;
    r.skip(license_bytes);
    const UINT page = read_languages(r, languages, v, version.unicode, lead_bytes);
    if (v < 40000) skip_strings(r, 1 + (v >= 20000) + bzip_used); // wizard images and optional decoder
    skip_records(r, messages, 2, 4);
    skip_records(r, permissions, 1, 0);
    const unsigned language = v >= 40001, check = v >= 40000;
    skip_records(r, types, 2 + language + check, windows_range + 1 + (v >= 40003) + (v >= 40000 ? 8 : 4));
    skip_records(r, components, 3 + language + check, windows_range + (v >= 40000 ? 22 : 9));
    skip_records(r, tasks, 4 + language + check, windows_range + (v >= 40000 ? 6 : 1));
    const unsigned condition_count = (v >= 20000 ? 2 : 0) + language + check + (v >= 40100 ? 2 : 0);
    for (unsigned i = 0; i < dirs; ++i) {
        if (sized) r.skip(r.u32());
        else skip_records(r, 1, 1 + condition_count + (v == 40011),
                          windows_range + 1 + (v >= 20011 ? 4 : 0) + (v >= 40100 ? 2 : 0));
    }
    // File options grew from a one/two-byte set to a padded 32-bit Delphi set.
    const unsigned file_bits = 8 + (win16 ? 0 : 3) + (v < 20000) + 2 * (v >= 10321) + (v >= 10325) +
        (v >= 20005) + (v >= 30001) + 3 * (v >= 30005) + (v >= 40000) + (v >= 40005) +
        (v >= 40108) + (v >= 40201) + (v >= 40205) + (v >= 50003) + (v >= 50100) +
        2 * (v >= 50102) + 3 * (v >= 50200) + (v >= 50205);
    for (unsigned i = 0; i < files; ++i) {
        io::Reader f = sized ? io::Reader(r.take(r.u32())) : r;
        const auto source = f.take(f.u32());
        LegacyFile file{}; file.index = i;
        file.destination = decode(f.take(f.u32()), version.unicode, page);
        skip_strings(f, 1 + (v >= 50205)); // font and strong assembly name
        auto condition = [&](unsigned index) { file.conditions[index] = decode(f.take(f.u32()), version.unicode, page); };
        if (v >= 20000) { condition(0); condition(1); }
        if (language) condition(2);
        if (check) condition(3);
        if (v >= 40100) skip_strings(f, 2);
        f.skip(windows_range);
        file.location = integer(f, win16);
        f.skip((win16 ? 2 : 4) + (v >= 40000 ? 8 : 4) + (v < 30005) + (v >= 40100 ? 2 : 0) + option_size(file_bits, win16));
        const auto type = f.u8();
        require(type <= ((!win16 && v < 50000) ? 2 : 1), Status::corrupt, L"Inno 文件类型无效。");
        if (sized) require(f.remaining() == 0, Status::corrupt, L"Inno 文件记录长度不符。");
        else r = f;
        if (file.location == (win16 ? UINT16_MAX : UINT32_MAX)) {
            if (type == 0) {
                require(!source.empty(), Status::corrupt, L"Inno 包外文件缺少来源。");
                result.missing_external_files.push_back({decode(source, version.unicode, page), std::move(file.destination), {}});
            } else ++result.generated;
            continue;
        }
        require(file.location < count, Status::corrupt, L"Inno 文件引用了不存在的位置条目。");
        file.type = type;
        result.files.push_back(std::move(file));
    }

    result.digest = v < 40001 ? Digest::adler32 : v < 40200 ? Digest::crc32 : v < 50309 ? Digest::md5 : Digest::sha1;
    result.filter = v < 50200 ? CallFilter::full32 : v < 50309 ? CallFilter::low24 : CallFilter::signed24;
    io::Reader data(locations);
    for (unsigned i = 0; i < count; ++i) {
        Location loc;
        loc.first = integer(data, win16); loc.last = integer(data, win16);
        if (v < 40000) {
            require(loc.first && loc.last, Status::corrupt, L"Inno 旧式卷编号必须从 1 开始。");
            --loc.first; --loc.last;
        }
        require(loc.first <= loc.last && loc.last <= INT_MAX, Status::corrupt, L"Inno 文件分卷范围无效。");
        loc.start = data.u32();
        if (v >= 40001) loc.suboffset = data.u64();
        loc.size = v >= 40000 ? data.u64() : data.u32();
        loc.packed = v >= 40000 ? data.u64() : data.u32();
        require(loc.suboffset <= max_file_bytes && loc.size <= max_file_bytes - loc.suboffset,
                Status::corrupt, L"Inno 数据块展开范围溢出。");
        if (digest_size == 4) loc.checksum = data.u32(); else loc.hash = hex_string(data.take(digest_size));
        data.skip(win16 ? 12 : 16);
        const unsigned flags = flag_bytes == 2 ? data.u16() : data.u8();
        require(flags < (1u << flag_bits), Status::corrupt, L"Inno 文件位置标志无效。");
        loc.bzip = bzip_flag && (flags & 4);
        require(v < 40202 || !(flags & 0x40), Status::unsupported, L"当前不支持 Inno 加密文件。");
        if (v >= 40108 && (flags & 0x10)) loc.flags |= 4;
        if (v < 40205 || (flags & 0x80)) loc.flags |= 16;
        result.locations.push_back(std::move(loc));
    }
    return result;
}
} // namespace

std::optional<LegacyVersion> legacy_version(std::wstring_view id) {
    if (id == L"i1.2.10--16\x1a" || id == L"i1.2.10--32\x1a") {
        const bool win16 = id[9] == L'1';
        return LegacyVersion{10210, false, win16, win16 ? L"1.2.10 (16-bit)" : L"1.2.10 (32-bit)"};
    }
    constexpr std::wstring_view prefix = L"Inno Setup Setup Data (";
    if (!id.starts_with(prefix)) return {};
    id.remove_prefix(prefix.size());
    const bool unicode = id.ends_with(L") (u)");
    if (unicode) id.remove_suffix(5);
    else if (id.ends_with(L')')) id.remove_suffix(1);
    else return {};
    for (const auto& header : headers) {
        const auto v = header.version;
        // 3.0.4 and 4.2.4 changed the structure without issuing new data IDs.
        if (v == 10210 || v == 30004 || v == 40204 || (unicode && v < 50300)) continue;
        auto name = std::to_wstring(v / 10000) + L"." + std::to_wstring(v / 100 % 100) + L"." + std::to_wstring(v % 100);
        if (v == 30000 || v == 40000) name += L'a';
        if (id == name) return LegacyVersion{v, unicode, false, name + (unicode ? L" (u)" : L"")};
    }
    return {};
}

LegacyCatalog read_legacy_catalog(const LegacyVersion& version, io::Bytes metadata, io::Bytes locations) {
    const auto* found = std::find_if(std::begin(headers), std::end(headers), [&](const Header& h) { return h.version == version.number; });
    require(found != std::end(headers), Status::unsupported, L"未知的 Inno 旧版布局。");
    // Official 3.0.4 and 4.2.4 reused the preceding ID despite changing TSetupHeader.
    try { return parse(*found, version, metadata, locations); }
    catch (const Failure& error) {
        if (error.status != Status::corrupt || (version.number != 30003 && version.number != 40203)) throw;
        return parse(found[1], version, metadata, locations);
    }
}
} // namespace extract::formats::inno
