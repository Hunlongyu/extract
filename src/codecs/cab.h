#pragma once
#include "io/output.h"
#include "io/input.h"
#include <functional>
#include <map>
#include <optional>

namespace extract::codecs {
struct CabMember { std::string name; std::wstring decoded_name; std::uint64_t size; std::uint32_t offset = 0; std::uint16_t folder = 0; };
std::wstring cabinet_path(const std::string& name);
std::string cabinet_name(const std::wstring& name);
// MSI 内嵌流名区分大小写，磁盘文件名按 Windows 规则匹配。
class CabinetNames {
public:
    bool add(const std::wstring& name, std::size_t index, bool embedded);
    std::optional<std::size_t> find(const std::wstring& name) const;
private:
    struct FileNameLess {
        bool operator()(const std::wstring& a, const std::wstring& b) const;
    };
    std::map<std::wstring, std::size_t> streams_;
    std::map<std::wstring, std::size_t, FileNameLess> files_;
};
struct CabinetSource {
    io::Bytes bytes;
    bool embedded = false;
};
class CabinetSet {
public:
    // 所有视图由调用方持有读锁并保证生命周期；FDI 不能自行访问文件系统。
    using Resolver = std::function<CabinetSource(const std::wstring&)>;
    CabinetSet(CabinetSource first, std::string name, const Resolver& resolver);
    ~CabinetSet();
    const std::vector<CabMember>& members() const;
    std::size_t volume_count() const;
    void extract(std::span<Entry*> targets, io::Output& output);
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
std::vector<CabMember> cab_members(io::Bytes bytes);
void extract_cab(io::Bytes bytes, std::span<Entry*> targets, io::Output& output);
std::vector<std::byte> cab_member_bytes(io::Bytes bytes, std::size_t index, std::size_t limit);
void verify_file(Entry& entry, const fs::path& path);
}
