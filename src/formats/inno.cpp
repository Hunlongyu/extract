#include "formats/inno.h"
#include "formats/inno_legacy.h"
#include "platform/log.h"
#include "core/progress.h"
#include "formats/pe.h"
#include "codecs/stream.h"
#include "io/output.h"
#include "io/temporary.h"
#include <algorithm>
#include <cstring>
#include <map>
#include <numeric>
#include <zlib.h>

// 磁盘布局依据：jrsoftware/issrc 的 Struct / Shared.Struct、Shared.SetupEntFunc、
// Compression.Base 和 Setup.FileExtractor；固定版本与验证矩阵见 docs/inno-compatibility.md。
// 此处按字节读取磁盘记录，不映射 Delphi 内存结构，也不执行安装脚本。
namespace extract::formats {
std::wstring inno::hex_string(io::Bytes bytes) {
    constexpr wchar_t digits[] = L"0123456789abcdef";
    std::wstring result;
    result.reserve(bytes.size() * 2);
    for (const auto byte : bytes) {
        const auto c = std::to_integer<unsigned>(byte);
        result += digits[c >> 4]; result += digits[c & 15];
    }
    return result;
}

namespace {
constexpr std::size_t metadata_limit = 64 * 1024 * 1024;
constexpr std::array<unsigned char, 12> loader_signature{'r','D','l','P','t','S',0xcd,0xe6,0xd7,0x7b,0x0b,0x2a};

// Until 5.1.5 the DOS header points to this table, including in Win16 NE files.
io::Bytes legacy_loader_table(io::Bytes input) {
    if (input.size() < 60 || input[0] != std::byte{'M'} || input[1] != std::byte{'Z'}) return {};
    io::Reader pointer(input.subspan(0x30));
    if (pointer.u32() != 0x6f6e6e49) return {};
    const auto offset = pointer.u32();
    require(pointer.u32() == ~offset, Status::corrupt, L"Inno loader 偏移指针校验失败。");
    require(offset <= input.size() - 12, Status::corrupt, L"Inno loader 偏移表越界。");
    return input.subspan(offset);
}

unsigned legacy_loader_revision(io::Bytes table) {
    if (table.size() < 12 || std::memcmp(table.data(), "rDlPtS0", 7) != 0 ||
        std::memcmp(table.data() + 8, "\x87\x65\x56\x78", 4) != 0) return 0;
    const unsigned revision = std::to_integer<unsigned char>(table[7]) - '0';
    return (revision == 2 || (revision >= 4 && revision <= 7)) ? revision : 0;
}

bool resource_loader(io::Bytes table) {
    return table.size() >= loader_signature.size() && std::memcmp(table.data(), loader_signature.data(), loader_signature.size()) == 0;
}

enum class MetadataFrame { legacy, narrow, wide };
std::vector<std::byte> metadata_block(io::Reader& source, MetadataFrame frame, codecs::Compression method) {
    const auto expected_crc = source.u32();
    const auto header = source.take(frame == MetadataFrame::wide ? 9 : frame == MetadataFrame::legacy ? 8 : 5);
    require(codecs::crc32(header) == expected_crc, Status::corrupt, L"Inno 元数据块头 CRC 不匹配。");
    io::Reader fields(header);
    std::uint64_t stored = frame == MetadataFrame::wide ? fields.u64() : fields.u32();
    std::optional<std::uint32_t> expanded;
    if (frame == MetadataFrame::legacy) {
        expanded = fields.u32();
        require(*expanded <= metadata_limit, Status::limit_exceeded, L"Inno 元数据超过 64 MiB。");
        if (stored == UINT32_MAX) { stored = *expanded; method = codecs::Compression::stored; }
        stored += ((stored + 4095) / 4096) * 4;
    } else {
        const auto compressed = fields.u8();
        require(compressed <= 1, Status::corrupt, L"Inno 元数据压缩标志无效。");
        if (!compressed) method = codecs::Compression::stored;
    }
    require(stored <= metadata_limit, Status::limit_exceeded, L"Inno 元数据压缩块超过 64 MiB。");
    io::Reader chunks(source.take(static_cast<std::size_t>(stored)));
    std::vector<std::byte> joined;
    joined.reserve(static_cast<std::size_t>(stored));
    while (chunks.remaining()) {
        const auto crc = chunks.u32();
        require(chunks.remaining() != 0, Status::corrupt, L"Inno 元数据 CRC 后缺少内容。");
        const auto data = chunks.take((std::min)(chunks.remaining(), std::size_t{4096}));
        require(codecs::crc32(data) == crc, Status::corrupt, L"Inno 元数据内容 CRC 不匹配。");
        joined.insert(joined.end(), data.begin(), data.end());
    }
    auto data = codecs::decode_bounded(method, joined, metadata_limit);
    require(!expanded || *expanded == data.size(), Status::corrupt, L"Inno 元数据展开长度不符。");
    return data;
}

std::vector<std::wstring> strings(io::Reader& reader, std::size_t unicode_count, std::size_t ansi_count = 0) {
    std::vector<std::wstring> result;
    for (std::size_t i = 0; i < unicode_count; ++i) {
        const auto size = reader.u32();
        require(size % 2 == 0, Status::corrupt, L"Inno UTF-16 字符串长度无效。");
        io::Reader characters(reader.take(size));
        std::wstring text;
        text.reserve(size / 2);
        while (characters.remaining()) text += static_cast<wchar_t>(characters.u16());
        require(text.find(L'\0') == text.npos, Status::corrupt, L"Inno 字符串包含空字符。");
        (void)platform::utf8(text);
        result.push_back(std::move(text));
    }
    for (std::size_t i = 0; i < ansi_count; ++i) reader.skip(reader.u32());
    return result;
}

fs::path destination_path(const std::wstring& expression, const std::wstring& id, Catalog& catalog, bool& resolved) {
    require(!expression.empty() && expression.size() < 16000, Status::unsafe_path, L"Inno 目标路径为空或过长。");
    require(expression[0] != L'\\' && expression[0] != L'/' && !(expression.size() > 1 && expression[1] == L':'),
            Status::unsafe_path, L"Inno 目标包含绝对磁盘路径。");
    std::wstring mapped;
    bool unresolved = false;
    for (std::size_t i = 0; i < expression.size();) {
        if (expression[i] != L'{') { mapped += expression[i++]; continue; }
        if (i + 1 < expression.size() && expression[i + 1] == L'{') { mapped += L'{'; i += 2; continue; }
        const auto end = expression.find(L'}', i + 1);
        require(end != expression.npos, Status::corrupt, L"Inno 目录常量缺少结束符。");
        const auto constant = expression.substr(i + 1, end - i - 1);
        const bool simple = !constant.empty() && std::all_of(constant.begin(), constant.end(), [](wchar_t c) {
            return (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') || (c >= L'0' && c <= L'9') || c == L'_';
        });
        if (i == 0 && simple && (end + 1 == expression.size() || expression[end + 1] == L'\\' || expression[end + 1] == L'/'))
            mapped += constant;
        else { mapped += L"_dynamic_"; unresolved = true; }
        i = end + 1;
    }
    fs::path logical(mapped);
    platform::validate_relative(logical);
    if (unresolved) {
        catalog.paths_resolved = false;
        resolved = false;
        // 保留载荷与完整原表达式，不运行 code/cm/参数表达式猜测最终路径。
        return fs::path(L"_unresolved") / id / logical.filename();
    }
    return logical;
}

void undo_call_filter(std::span<std::byte> data, std::uint32_t file_offset, bool flip_high_byte) {
    // Inno 的 64 KiB 分段 CALL/JMP 编码是独立格式规则，不等同于标准 BCJ。
    // 参考 Compression.Base.pas 的 v3 算法；原作者与许可见 third_party/notices。
    if (data.size() < 5) return;
    for (std::size_t opcode = 0; opcode + 4 < data.size();) {
        const auto code = std::to_integer<unsigned>(data[opcode]);
        if (code != 0xe8 && code != 0xe9) { ++opcode; continue; }
        const auto operand = opcode + 1;
        const auto high = std::to_integer<unsigned>(data[operand + 3]);
        if (high == 0 || high == 255) {
            const auto absolute = std::to_integer<std::uint32_t>(data[operand])
                | (std::to_integer<std::uint32_t>(data[operand + 1]) << 8)
                | (std::to_integer<std::uint32_t>(data[operand + 2]) << 16);
            const auto relative = (absolute - file_offset - static_cast<std::uint32_t>(operand) - 4) & 0xffffffu;
            for (unsigned j = 0; j < 3; ++j) data[operand + j] = static_cast<std::byte>((relative >> (j * 8)) & 255);
            if (flip_high_byte && (relative & 0x800000u)) data[operand + 3] ^= std::byte{255};
        }
        opcode += 5;
    }
}

// 4.1.8–5.1.x transforms every operand byte, even across buffers or at EOF.
struct OldCallDecoder {
    std::uint32_t adjustment = 0;
    unsigned remaining = 0;

    void decode(std::span<std::byte> bytes, std::uint32_t offset) {
        for (auto& byte : bytes) {
            if (remaining) {
                adjustment += std::to_integer<unsigned char>(byte);
                byte = static_cast<std::byte>(adjustment & 255);
                adjustment >>= 8;
                --remaining;
            } else if (byte == std::byte{0xe8} || byte == std::byte{0xe9}) {
                adjustment = 0u - (offset + 5);
                remaining = 4;
            }
            ++offset;
        }
    }
};
}

struct InnoPackage::Impl {
    io::Input input;
    Catalog catalog;
    enum class Schema { legacy, v600u, v610u, v630, v6401, v642, v643, v650, v652, v660, v661, v670, v7001, v7003, v711 } schema = Schema::v670;
    std::optional<inno::LegacyVersion> legacy;
    inno::Digest digest = inno::Digest::sha256;
    inno::CallFilter filter = inno::CallFilter::signed24;
    std::uint64_t payload_offset = 0, metadata_offset = 0;
    std::uint32_t slices_per_disk = 1;
    struct Volume { std::unique_ptr<io::Input> input; std::uint64_t base, header; };
    std::vector<Volume> volumes;
    codecs::Compression method = codecs::Compression::stored;
    using Location = inno::Location;
    std::vector<Location> locations;
    struct Chunk { std::uint64_t packed = 0, expanded = 0; codecs::Compression method{}; std::vector<std::size_t> locations; };
    std::map<std::uint64_t, Chunk> chunks;

    explicit Impl(const fs::path& path) : input(path) {
        catalog.input = input.path(); catalog.format = L"Inno Setup";
        const auto bytes = input.bytes();
        auto table_bytes = legacy_loader_table(bytes);
        const bool dos_table = !table_bytes.empty();
        if (!dos_table) table_bytes = pe_rcdata(bytes, 11111);
        io::Reader table(table_bytes); table.skip(12);
        bool loader64 = false;
        std::uint64_t declared_size;
        if (dos_table) {
            const auto revision = legacy_loader_revision(table_bytes);
            require(revision != 0, Status::unsupported, L"尚未支持此早期 Inno loader 偏移表。");
            declared_size = table.u32();
            table.skip(revision == 2 ? 20 : revision < 7 ? 16 : 12);
            metadata_offset = table.u32();
            payload_offset = table.u32();
            if (revision >= 6) {
                const auto crc = codecs::crc32(table_bytes.first(table.position()));
                require(table.u32() == crc, Status::corrupt, L"Inno loader 偏移表 CRC 不匹配。");
            }
            const auto table_offset = bytes.size() - table_bytes.size();
            require(table_offset <= declared_size && table.position() <= declared_size - table_offset,
                    Status::corrupt, L"Inno loader 偏移表超出声明范围。");
        } else {
            require(resource_loader(table_bytes), Status::unsupported, L"PE 资源不是 Inno 偏移表。");
            const auto loader_version = table.u32();
            require(loader_version == 1 || loader_version == 2, Status::unsupported,
                    L"尚未支持 Inno loader 版本：" + std::to_wstring(loader_version));
            loader64 = loader_version == 2;
            require(table_bytes.size() == (loader64 ? 64U : 44U), Status::corrupt, L"Inno loader 偏移表长度错误。");
            declared_size = loader64 ? table.u64() : table.u32();
            table.skip(loader64 ? 16 : 12);
            metadata_offset = loader64 ? table.u64() : table.u32();
            payload_offset = loader64 ? table.u64() : table.u32();
            if (loader64) table.skip(4);
            require(table.u32() == codecs::crc32(table_bytes.first(loader64 ? 60 : 40)), Status::corrupt, L"Inno loader 偏移表 CRC 不匹配。");
        }
        require(declared_size <= input.bytes().size() && metadata_offset < declared_size,
                Status::corrupt, L"Inno 声明长度或元数据偏移越界。");
        require(payload_offset <= metadata_offset, Status::corrupt, L"Inno 载荷范围无效。");
        const auto setup_data = io::slice(bytes, metadata_offset, declared_size - metadata_offset);
        io::Reader source(setup_data);
        const auto id_bytes = source.take(setup_data.front() == std::byte{'i'} ? 12 : 64);
        std::wstring version;
        bool terminated = false;
        for (const auto byte : id_bytes) {
            const auto c = std::to_integer<unsigned char>(byte);
            if (c == 0) terminated = true;
            else {
                require(!terminated && c < 128, Status::corrupt, L"Inno 数据版本标识损坏。");
                version += c;
            }
        }
        if (version == L"Inno Setup Setup Data (6.0.0) (u)") { schema = Schema::v600u; catalog.format_version = L"6.0.0 (u)"; }
        else if (version == L"Inno Setup Setup Data (6.1.0) (u)") { schema = Schema::v610u; catalog.format_version = L"6.1.0 (u)"; }
        else if (version == L"Inno Setup Setup Data (6.3.0)") { schema = Schema::v630; catalog.format_version = L"6.3.0"; }
        else if (version == L"Inno Setup Setup Data (6.4.0.1)") { schema = Schema::v6401; catalog.format_version = L"6.4.0.1"; }
        else if (version == L"Inno Setup Setup Data (6.4.2)") { schema = Schema::v642; catalog.format_version = L"6.4.2"; }
        else if (version == L"Inno Setup Setup Data (6.4.3)") { schema = Schema::v643; catalog.format_version = L"6.4.3"; }
        else if (version == L"Inno Setup Setup Data (6.5.0)") { schema = Schema::v650; catalog.format_version = L"6.5.0"; }
        else if (version == L"Inno Setup Setup Data (6.5.2)") { schema = Schema::v652; catalog.format_version = L"6.5.2"; }
        else if (version == L"Inno Setup Setup Data (6.6.0)") { schema = Schema::v660; catalog.format_version = L"6.6.0"; }
        else if (version == L"Inno Setup Setup Data (6.6.1)") { schema = Schema::v661; catalog.format_version = L"6.6.1"; }
        else if (version == L"Inno Setup Setup Data (6.7.0)") { schema = Schema::v670; catalog.format_version = L"6.7.0"; }
        else if (version == L"Inno Setup Setup Data (7.0.0.1)") { schema = Schema::v7001; catalog.format_version = L"7.0.0.1"; }
        else if (version == L"Inno Setup Setup Data (7.0.0.3)") { schema = Schema::v7003; catalog.format_version = L"7.0.0.3"; }
        else if (version == L"Inno Setup Setup Data (7.1.1)") { schema = Schema::v711; catalog.format_version = L"7.1.1"; }
        else {
            legacy = inno::legacy_version(version);
            require(legacy.has_value(), Status::unsupported, L"尚未支持此 Inno 数据版本：" + version);
            schema = Schema::legacy; catalog.format_version = legacy->display;
        }
        require(!dos_table || (legacy && legacy->number <= 50102), Status::unsupported, L"Inno loader 与数据版本的组合尚未支持：" + version);
        require(loader64 == (schema >= Schema::v650), Status::unsupported, L"Inno loader 与数据版本的组合尚未支持：" + version);
        if (schema >= Schema::v650) {
            const auto encryption_crc = source.u32();
            const auto encryption = source.take(49);
            require(codecs::crc32(encryption) == encryption_crc, Status::corrupt, L"Inno 加密描述 CRC 不匹配。");
            require(encryption[0] == std::byte{0}, Status::unsupported, L"当前不支持加密的 Inno 安装包。");
        }
        const auto frame = legacy && legacy->number < 40009 ? MetadataFrame::legacy :
            (schema >= Schema::v670 ? MetadataFrame::wide : MetadataFrame::narrow);
        const auto codec = legacy && legacy->number < 40106 ? codecs::Compression::deflate : codecs::Compression::lzma1;
        const auto metadata = metadata_block(source, frame, codec);
        const auto location_data = metadata_block(source, frame, codec);
        if (legacy) {
            auto parsed = inno::read_legacy_catalog(*legacy, metadata, location_data);
            locations = std::move(parsed.locations);
            catalog.missing_external_files = std::move(parsed.missing_external_files);
            method = parsed.method; digest = parsed.digest; filter = parsed.filter; slices_per_disk = parsed.slices_per_disk;
            require(!payload_offset || slices_per_disk == 1, Status::unsupported, L"Inno 内嵌包分卷参数无效。");
            std::vector<std::uint32_t> indices;
            for (const auto& file : parsed.files) {
                add_file(file.index, file.destination, file.conditions, file.type);
                indices.push_back(file.location);
            }
            finish_catalog(indices, parsed.generated);
        } else read_catalog(metadata, location_data);
    }

    void add_file(std::uint32_t index, const std::wstring& expression, const std::array<std::wstring, 4>& conditions, unsigned type) {
        Entry file;
        file.id = L"inno-" + std::to_wstring(index + 1);
        file.source_expression = expression;
        if (type && expression.empty()) file.path = type == 1 ? L"_inno/uninstall.exe" : L"_inno/regsvr.exe";
        else file.path = destination_path(expression, file.id, catalog, file.path_resolved);
        file.original_path = file.path;
        file.is_uninstaller = type == 1;
        constexpr std::array<const wchar_t*, 4> labels{L"Components=", L"Tasks=", L"Languages=", L"Check="};
        for (std::size_t c = 0; c < labels.size(); ++c) if (!conditions[c].empty()) {
            if (!file.conditions.empty()) file.conditions += L"; ";
            file.conditions += labels[c] + conditions[c];
        }
        catalog.files.push_back(std::move(file));
    }

    void read_catalog(io::Bytes metadata, io::Bytes location_data) {
        io::Reader reader(metadata);
        const bool modern = schema >= Schema::v670;
        const bool version7 = schema >= Schema::v7003;
        const bool old_tables = schema < Schema::v650;
        const bool sha1 = schema <= Schema::v630;
        const bool old_flags = schema <= Schema::v642;
        const unsigned modern_header_strings = schema == Schema::v711 ? 38 : 39; // 7.1.1 从 TSetupHeader 移除了 BaseFilename。
        const unsigned header_strings = schema <= Schema::v610u ? 30 : schema <= Schema::v6401 ? 32 :
            schema <= Schema::v643 ? 33 : modern ? modern_header_strings : 34;
        (void)strings(reader, header_strings, 4);
        std::array<std::uint32_t, 17> counts{};
        for (std::size_t i = 0; i < counts.size(); ++i) {
            if (old_tables && i == 7) continue; // 6.5 以前没有 ISSigKey 表
            counts[i] = reader.u32();
            require(counts[i] <= (i == 9 ? location_data.size() : metadata.size()), Status::corrupt, L"Inno 表条目数超过实际元数据范围。");
        }
        if (version7) reader.skip(4); // CompiledCodeVersion
        const unsigned header_tail = schema <= Schema::v630 ? 74 : old_tables ? 86 : modern ? 65 :
            schema == Schema::v661 ? 55 : schema == Schema::v660 ? 54 : schema == Schema::v650 ? 38 : 46;
        reader.skip(header_tail);
        slices_per_disk = reader.u32();
        require(slices_per_disk >= 1 && slices_per_disk <= 26 && (!payload_offset || slices_per_disk == 1), Status::unsupported,
            L"Inno 分卷参数或修改版头部布局不受支持（读取到 " + std::to_wstring(slices_per_disk) + L"）。");
        reader.skip(6);
        const auto compression = reader.u8();
        require(compression <= 4, Status::unsupported, L"Inno 使用了未知压缩方法。");
        method = static_cast<codecs::Compression>(compression);
        if (old_tables) {
            reader.skip(schema <= Schema::v610u ? 12 : 10); // 6.3 起架构改为头部字符串
            const auto options = reader.take(schema == Schema::v630 ? 7 : 6);
            const auto index = schema <= Schema::v630 ? 4 : 3;
            const auto mask = schema <= Schema::v630 ? 0x10 : 0x80;
            require((std::to_integer<unsigned>(options[index]) & mask) == 0, Status::unsupported, L"当前不支持加密的 Inno 安装包。");
        } else reader.skip(modern ? 18 : 16);
        struct Layout { unsigned strings, ansi, tail; };
        std::array<Layout, 8> prefix{{{4,4,19}, {2,0,4}, {0,1,0}, {4,0,30},
            {5,0,39}, {6,0,23}, {7,0,27}, {3,0,0}}};
        if (!modern) { prefix[4].tail = 42; prefix[5].tail = 26; }
        if (schema <= Schema::v652) prefix[0] = {6,4,21};
        for (std::size_t table = 0; table < prefix.size(); ++table) {
            for (std::uint32_t i = 0; i < counts[table]; ++i) {
                (void)strings(reader, prefix[table].strings, prefix[table].ansi);
                reader.skip(prefix[table].tail);
            }
        }
        std::vector<std::uint32_t> location_indices;
        unsigned generated = 0;
        for (std::uint32_t i = 0; i < counts[8]; ++i) {
            auto text = strings(reader, old_tables ? 10 : 15, old_tables ? 0 : 1);
            reader.skip(old_tables ? 20 : 33 + 20); // 外部验证描述、版本约束
            const auto location = reader.u32();
            reader.skip(4 + 8 + 2);
            if (version7) reader.skip(1);
            reader.skip(old_tables ? 4 : (modern ? 8 : 5));
            const auto type = reader.u8();
            require(type <= 1, Status::corrupt, L"Inno 文件类型无效。");
            if (type == 1) {
                require(location == 0xffffffffu, Status::unsupported, L"未知的 Inno 卸载程序记录。");
                ++generated;
                continue;
            }
            if (location == UINT32_MAX) {
                require(!text[0].empty(), Status::corrupt, L"Inno 包外文件缺少来源。");
                catalog.missing_external_files.push_back({std::move(text[0]), std::move(text[1]), {}});
                continue;
            }
            require(location < counts[9], Status::corrupt, L"Inno 文件引用了不存在的位置条目。");
            add_file(i, text[1], {text[4], text[5], text[6], text[7]}, type);
            location_indices.push_back(location);
        }
        const unsigned location_size = schema <= Schema::v610u ? 74 : schema == Schema::v630 ? 75 :
            schema <= Schema::v642 ? 87 : schema <= Schema::v650 ? 85 : 89;
        require(location_data.size() == static_cast<std::uint64_t>(counts[9]) * location_size, Status::corrupt, L"Inno 文件位置表长度错误。");
        io::Reader records(location_data);
        for (std::uint32_t i = 0; i < counts[9]; ++i) {
            const auto first = records.u32(), last = records.u32();
            require(first <= last && last <= INT_MAX && (!payload_offset || (first == 0 && last == 0)), Status::corrupt, L"Inno 文件分卷范围无效。");
            Location location{};
            location.first = first; location.last = last;
            location.start = schema <= Schema::v650 ? records.u32() : records.u64(); location.suboffset = records.u64();
            location.size = records.u64(); location.packed = records.u64();
            location.hash = inno::hex_string(records.take(sha1 ? 20 : 32));
            records.skip(16);
            if (old_flags) {
                const auto flags = records.u16();
                const auto allowed = schema <= Schema::v610u ? 0x7ffu : 0x1ffu;
                require((flags & ~allowed) == 0, Status::corrupt, L"Inno 文件位置标志无效。");
                if (schema >= Schema::v630) require(records.u8() <= 3, Status::corrupt, L"Inno 文件签名选项无效。");
                // 旧版 16 位 flags 的 CALL、加密、压缩位分别为 4、6、7。
                location.flags = static_cast<std::uint8_t>(((flags & 0x10) >> 2) | ((flags & 0xc0) >> 3));
            } else location.flags = records.u8();
            require((location.flags & ~31u) == 0, Status::corrupt, L"Inno 文件位置标志无效。");
            require((location.flags & 8) == 0, Status::unsupported, L"当前不支持 Inno 加密文件。");
            require(location.suboffset <= max_file_bytes && location.size <= max_file_bytes - location.suboffset,
                    Status::limit_exceeded, L"Inno 数据块展开超出 64 位文件范围。");
            locations.push_back(std::move(location));
        }
        digest = sha1 ? inno::Digest::sha1 : inno::Digest::sha256;
        finish_catalog(location_indices, generated);
    }

    void finish_catalog(const std::vector<std::uint32_t>& location_indices, unsigned generated) {
        require(!catalog.files.empty(), Status::unsupported, catalog.missing_external_files.empty() ?
                L"此 Inno 安装包没有内嵌静态文件。" : L"此 Inno 安装包仅有包外文件，没有可提取的内嵌文件。");
        if (!catalog.missing_external_files.empty()) {
            catalog.content_complete = false;
            catalog.notes.push_back(std::to_wstring(catalog.missing_external_files.size()) + L" 条文件记录的内容在安装包之外，来源及目标见 missingExternalFiles。");
        }
        if (generated) catalog.notes.push_back(L"安装时生成的卸载程序记录未作为内嵌文件提取：" + std::to_wstring(generated));
        if (!catalog.paths_resolved) catalog.notes.push_back(L"存在动态目录表达式，文件保存在 _unresolved，原表达式记录在 sourceExpression。");
        for (std::size_t i = 0; i < catalog.files.size(); ++i) {
            auto& location = locations[location_indices[i]];
            location.files.push_back(i);
            auto& file = catalog.files[i];
            file.size = location.size;
            switch (digest) {
            case inno::Digest::adler32: file.expected_adler32 = location.checksum; break;
            case inno::Digest::crc32: file.expected_crc32 = location.checksum; break;
            case inno::Digest::md5: file.expected_md5 = location.hash; break;
            case inno::Digest::sha1: file.expected_sha1 = location.hash; break;
            case inno::Digest::sha256: file.expected_sha256 = location.hash; break;
            }
            require(file.size <= max_file_bytes - catalog.total_size, Status::limit_exceeded, L"Inno 总输出超出 64 位文件范围。");
            catalog.total_size += file.size;
        }
        if (!payload_offset) {
            const auto last = std::max_element(locations.begin(), locations.end(), [](const auto& a, const auto& b) { return a.last < b.last; })->last;
            std::uint64_t base = 0, names = 0;
            for (std::uint32_t i = 0; i <= last; ++i) {
                control::checkpoint();
                const bool numbered = legacy && legacy->number < 20000;
                auto name = input.path().stem().wstring() + (numbered ? L"." : L"-") + std::to_wstring(i / slices_per_disk + 1);
                if (slices_per_disk != 1) name += static_cast<wchar_t>(L'a' + i % slices_per_disk);
                if (!numbered) name += L".bin";
                platform::validate_component(name);
                names = checked_size_sum(names, name.size() * sizeof(wchar_t) + sizeof(Volume));
                require(names <= metadata_limit, Status::limit_exceeded, L"Inno 分卷描述超过元数据预算。");
                const auto path = input.path().parent_path() / name;
                log::Scope step(L"inno.open_volume", &path);
                std::unique_ptr<io::Input> file;
                try { file = std::make_unique<io::Input>(path); }
                catch (const Failure& e) { throw Failure(e.status, L"读取 Inno 分卷失败：" + name + L"；" + e.message, e.native_code); }
                const std::uint64_t header = schema > Schema::v650 ? 16 : 12;
                require(file->size() >= header, Status::corrupt, L"Inno 分卷头被截断：" + name);
                std::array<std::byte, 16> data{}; file->read(0, std::span(data).first(static_cast<std::size_t>(header)));
                io::Reader fields(std::span<const std::byte>(data).first(static_cast<std::size_t>(header)));
                const auto magic = legacy && legacy->win16 ? 0x1a3631616b736469ULL :
                    (header == 16 ? 0x1a3233626b736469ULL : 0x1a3233616b736469ULL);
                require(fields.u64() == magic, Status::corrupt, L"Inno 分卷标识错误：" + name);
                const auto size = header == 16 ? fields.u64() : fields.u32();
                require(size == file->size(), Status::corrupt, L"Inno 分卷长度不符：" + name);
                volumes.push_back({std::move(file), base, header});
                base = checked_size_sum(base, size - header);
            }
            catalog.notes.push_back(L"静态读取同目录 Inno 外置分卷，共 " + std::to_wstring(volumes.size()) + L" 卷；SlicesPerDisk=" + std::to_wstring(slices_per_disk));
            for (auto& location : locations) {
                const auto& first = volumes[location.first]; const auto& last_volume = volumes[location.last];
                require(location.start >= first.header && location.start <= first.input->size() && first.input->size() - location.start >= 4,
                        Status::corrupt, L"Inno 分卷数据块起点无效。");
                std::array<std::byte, 4> signature{}; first.input->read(location.start, signature);
                require(io::Reader(signature).u32() == 0x1a626c7a, Status::corrupt, L"Inno 分卷数据块标识损坏。");
                location.start = checked_size_sum(first.base, location.start - first.header);
                const auto end = checked_size_sum(checked_size_sum(location.start, 4), location.packed);
                const auto volume_end = checked_size_sum(last_volume.base, last_volume.input->size() - last_volume.header);
                require(end <= volume_end && (location.first == location.last || end > last_volume.base), Status::corrupt, L"Inno 数据块长度与结束分卷不符。");
            }
        }
        const auto payload = payload_offset ? io::slice(input.bytes(), payload_offset, metadata_offset - payload_offset) : io::Bytes{};
        for (std::size_t i = 0; i < locations.size(); ++i) {
            const auto& location = locations[i];
            require(!location.files.empty(), Status::corrupt, L"Inno 位置表含未被文件清单引用的载荷。");
            if (payload_offset) {
                require(location.first == 0 && location.last == 0, Status::corrupt, L"Inno 内嵌载荷的分卷范围无效。");
                require(location.start <= payload.size() && payload.size() - location.start >= 4
                        && location.packed <= payload.size() - location.start - 4, Status::corrupt, L"Inno 文件数据块越界。");
                io::Reader signature(io::slice(payload, location.start, 4));
                require(signature.u32() == 0x1a626c7a, Status::corrupt, L"Inno 文件数据块标识损坏。");
            }
            auto [it, inserted] = chunks.try_emplace(location.start);
            auto& chunk = it->second;
            const auto compression = location.bzip ? codecs::Compression::bzip2 :
                ((location.flags & 16) ? method : codecs::Compression::stored);
            if (inserted) { chunk.packed = location.packed; chunk.method = compression; }
            require(chunk.packed == location.packed && chunk.method == compression, Status::corrupt, L"Inno 同一数据块描述不一致。");
            chunk.expanded = (std::max)(chunk.expanded, location.suboffset + location.size);
            chunk.locations.push_back(i);
        }
        std::uint64_t input_end = 0, expanded_total = 0;
        for (auto& [start, chunk] : chunks) {
            require(start >= input_end, Status::corrupt, L"Inno 压缩数据块互相重叠。");
            input_end = start + 4 + chunk.packed;
            require(chunk.expanded <= max_file_bytes - expanded_total, Status::limit_exceeded, L"Inno 数据块累计展开超出 64 位文件范围。");
            expanded_total += chunk.expanded;
            std::stable_sort(chunk.locations.begin(), chunk.locations.end(), [&](auto a, auto b) {
                if (locations[a].suboffset != locations[b].suboffset) return locations[a].suboffset < locations[b].suboffset;
                return locations[a].size < locations[b].size; // 同偏移的空文件先处理
            });
            std::uint64_t end = 0;
            for (const auto index : chunk.locations) {
                const auto& location = locations[index];
                require(location.suboffset >= end, Status::corrupt, L"Inno 文件数据范围互相重叠。");
                end = location.suboffset + location.size;
            }
        }
        plan_paths(catalog);
    }

    fs::path extract(const fs::path& parent) {
        io::Output output(parent.empty() ? input.path().parent_path() : parent, input.path().stem().wstring());
        std::array<std::byte, 65536> buffer{};
        for (const auto& [start, chunk] : chunks) {
            log::Scope chunk_step(L"inno.decode_chunk");
            log::detail(log::Level::info, L"inno.chunk", [&] { return L"offset=" + std::to_wstring(start) + L"; packedBytes=" + std::to_wstring(chunk.packed); });
            std::unique_ptr<io::TemporaryFile> joined;
            io::Bytes data;
            if (payload_offset) data = io::slice(input.bytes(), payload_offset + start + 4, chunk.packed);
            else {
                progress::Scope stage(progress::Phase::preparing, chunk.packed, L"读取 Inno 外置分卷");
                joined = std::make_unique<io::TemporaryFile>(L"inno-volume-cache");
                auto position = checked_size_sum(start, 4), remaining = chunk.packed;
                for (const auto& volume : volumes) {
                    const auto end = volume.base + volume.input->size() - volume.header;
                    if (position >= end || !remaining) continue;
                    require(position >= volume.base, Status::corrupt, L"Inno 分卷流范围无效。");
                    auto offset = position - volume.base + volume.header;
                    auto count = (std::min)(remaining, end - position);
                    while (count) {
                        const auto n = static_cast<std::size_t>((std::min)(count, static_cast<std::uint64_t>(buffer.size())));
                        auto part = std::span(buffer).first(n); volume.input->read(offset, part); joined->append(part);
                        count -= n; remaining -= n; position += n; offset += n; progress::advance(n);
                    }
                }
                require(!remaining, Status::corrupt, L"Inno 外置分卷数据不足。"); data = joined->bytes();
            }
            codecs::Stream stream(chunk.method, data);
            std::uint64_t position = 0;
            for (const auto index : chunk.locations) {
                const auto& location = locations[index];
                if (position < location.suboffset) {
                    progress::Scope stage(progress::Phase::decoding, location.suboffset - position, L"跳过数据块中的未提取内容");
                    while (position < location.suboffset) {
                        const auto size = static_cast<std::size_t>((std::min)(location.suboffset - position, static_cast<std::uint64_t>(buffer.size())));
                        stream.read_exact(std::span(buffer).first(size)); position += size;
                        progress::advance(size);
                    }
                }
                std::vector<platform::Handle> files;
                if (!location.files.empty()) progress::file(catalog.files[location.files.front()].path.native());
                for (auto entry : location.files) files.push_back(output.create_file(catalog.files[entry].path));
                std::uint64_t written = 0;
                std::uint32_t check = digest == inno::Digest::adler32 ? 1 : 0;
                OldCallDecoder old_decoder;
                while (written < location.size) {
                    const auto size = static_cast<std::size_t>((std::min)(location.size - written, static_cast<std::uint64_t>(buffer.size())));
                    auto bytes = std::span(buffer).first(size);
                    stream.read_exact(bytes);
                    if (location.flags & 4) {
                        if (filter == inno::CallFilter::full32) {
                            old_decoder.decode(bytes, static_cast<std::uint32_t>(written));
                        } else undo_call_filter(bytes, static_cast<std::uint32_t>(written), filter == inno::CallFilter::signed24);
                    }
                    const auto* raw = reinterpret_cast<const Bytef*>(bytes.data());
                    if (digest == inno::Digest::adler32) check = adler32_z(check, raw, bytes.size());
                    if (digest == inno::Digest::crc32) check = crc32_z(check, raw, bytes.size());
                    for (const auto& file : files) platform::write_payload(file.get(), bytes);
                    written += size; position += size;
                }
                for (auto& file : files) {
                    if (!FlushFileBuffers(file.get())) platform::io_failure(L"刷新 Inno 输出文件失败");
                    file.reset();
                }
                for (auto entry : location.files) {
                    auto& file = catalog.files[entry];
                    log::Scope step(L"file.verify", nullptr, &file.path);
                    file.sha256 = platform::sha256(output.full_path(file.path));
                    bool verified;
                    switch (digest) {
                    case inno::Digest::adler32: case inno::Digest::crc32: verified = check == location.checksum; break;
                    case inno::Digest::md5: verified = platform::md5(output.full_path(file.path)) == location.hash; break;
                    case inno::Digest::sha1: verified = platform::sha1(output.full_path(file.path)) == location.hash; break;
                    default: verified = file.sha256 == location.hash; break;
                    }
                    require(verified, Status::corrupt, L"Inno 文件包内摘要校验失败：" + file.source_expression);
                    file.source_hash_verified = true;
                    log::verified(file);
                }
            }
            stream.finish();
        }
        progress::Scope finalizing(progress::Phase::finalizing);
        const auto report = platform::utf8(catalog_json(catalog, true));
        {
            auto file = output.create_file(L"_extract-report.json");
            platform::write_all(file.get(), std::as_bytes(std::span(report)));
            if (!FlushFileBuffers(file.get())) platform::io_failure(L"保存 Inno 解包报告失败");
        }
        return output.commit();
    }
};
bool inno_dos_probe(io::Bytes input) {
    return legacy_loader_revision(legacy_loader_table(input)) != 0;
}
bool inno_probe(io::Bytes input) {
    try {
        const auto resource = pe_rcdata(input, 11111);
        return resource_loader(resource);
    } catch (const Failure& failure) {
        // 缺少资源表示未识别到 Inno；结构损坏等错误仍保留具体原因。
        if (failure.status != Status::unsupported) throw;
        return false;
    }
}
InnoPackage::InnoPackage(const fs::path& input) : impl_(std::make_unique<Impl>(input)) {}
InnoPackage::~InnoPackage() = default;
const Catalog& InnoPackage::catalog() const { return impl_->catalog; }
fs::path InnoPackage::extract(const fs::path& parent) { return impl_->extract(parent); }
} // namespace extract::formats
