#pragma once

#include <windows.h>

#include <array>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <optional>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace extract {
namespace fs = std::filesystem;
enum class Layout { compact, original };

enum class Status { unsupported, corrupt, io_error, unsafe_path, limit_exceeded, internal_error, cancelled, timeout, worker_crashed };

struct Failure final : std::exception {
    Status status;
    std::wstring message;
    DWORD native_code;
    Failure(Status s, std::wstring m, DWORD code = 0)
        : status(s), message(std::move(m)), native_code(code) {}
    const char* what() const noexcept override { return "Extract failure"; }
};

inline void require(bool condition, Status status, const std::wstring& message) {
    if (!condition) throw Failure(status, message);
}

struct Entry {
    std::wstring id;
    fs::path original_path;
    fs::path path;
    std::uint64_t size = 0;
    std::optional<std::array<DWORD, 4>> msi_hash;
    std::wstring sha256;
    std::wstring source_expression;
    std::wstring conditions;
    std::wstring expected_sha256;
    std::wstring expected_sha1;
    std::wstring expected_md5;
    std::wstring expected_sha512;
    std::optional<std::uint32_t> expected_crc32;
    std::optional<std::uint32_t> expected_adler32;
    bool source_hash_verified = false;
    std::wstring block_hash_algorithm;
    bool block_hash_verified = false;
    bool path_resolved = true;
    bool is_uninstaller = false;
    std::wstring package_id;
};

struct MissingExternalFile {
    std::wstring source_expression;
    std::wstring destination_expression;
    std::wstring package_id;
};

struct Catalog {
    std::wstring format = L"MSI";
    std::wstring format_version;
    fs::path input;
    std::wstring layout = L"static logical directories";
    std::wstring requested_layout = L"original";
    std::wstring path_base = L"report-directory";
    std::wstring cabinet;
    std::vector<Entry> files;
    std::vector<MissingExternalFile> missing_external_files;
    std::uint64_t total_size = 0;
    bool paths_resolved = true;
    bool content_complete = true;
    bool package_crc_present = false;
    bool package_crc_verified = false;
    struct Nested {
        fs::path input;
        fs::path output;
        std::wstring format;
        std::wstring status;
        std::wstring message;
        fs::path report;
    };
    std::vector<Nested> nested_packages;
    bool nested_scanned = false;
    bool nested_complete = true;
    std::uint64_t tree_total_bytes = 0;
    std::size_t tree_file_count = 0;
    std::vector<std::wstring> notes;
    // Static observations only: instruction order is not a simulated execution trace.
    struct RuntimeAction {
        std::size_t instruction = 0;
        std::wstring kind;
        std::wstring target;
        bool target_resolved = false;
        bool waits = false;
        bool recursive = false;
    };
    std::vector<RuntimeAction> runtime_actions;
    std::wstring runtime_notice;
    struct CompiledScript {
        fs::path text_path = L"_extract-script/nsis-script.txt";
        fs::path metadata_path = L"_extract-script/nsis-header.bin";
        std::size_t instruction_count = 0;
        std::uint64_t metadata_size = 0;
        std::wstring metadata_sha256;
        std::uint64_t text_size = 0;
        std::wstring text_sha256;
    };
    std::optional<CompiledScript> compiled_script;
    bool keep_output_root = false;
    bool has_multiple_destinations() const;
    bool required_paths_resolved() const;
};

// Windows 文件位置采用有符号 64 位整数；这不是产品的包大小预算。
inline constexpr std::uint64_t max_file_bytes = (std::numeric_limits<std::int64_t>::max)();
inline std::uint64_t checked_size_sum(std::uint64_t total, std::uint64_t size) {
    require(total <= max_file_bytes && size <= max_file_bytes - total, Status::corrupt, L"声明的累计大小超出 64 位文件范围。");
    return total + size;
}

std::wstring catalog_json(const Catalog& catalog, bool extracted);
int exit_code(Status status) noexcept;
} // namespace extract
