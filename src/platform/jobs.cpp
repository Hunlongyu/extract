#include "platform/jobs.h"
#include "platform/log.h"
#include <shlobj.h>
#include <shellapi.h>

namespace extract::platform {
namespace {
fs::path local_data() {
    PWSTR value = nullptr;
    const HRESULT result = SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &value);
    if (FAILED(result)) throw Failure(Status::io_error, L"无法定位本地任务记录目录。");
    struct Guard { PWSTR p; ~Guard() { CoTaskMemFree(p); } } guard{value};
    return absolute_path(value);
}
void replace_text(const fs::path& directory, const wchar_t* name, const std::wstring& text) {
    const auto temporary = directory / (L"." + unique_id() + L".tmp");
    Handle file(CreateFileW(extended_path(temporary).c_str(), GENERIC_WRITE | DELETE, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, CREATE_NEW,
                            FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!file) io_failure(L"无法创建任务记录");
    try {
        const auto bytes = utf8(text);
        write_all(file.get(), std::as_bytes(std::span(bytes)));
        if (!FlushFileBuffers(file.get())) io_failure(L"无法保存任务记录");
        const auto deadline = GetTickCount64() + 2000;
        for (;;) {
            const DWORD renamed = rename_in_place(file.get(), name, true, true);
            if (renamed == ERROR_SUCCESS) break;
            // A reader from an older Extract or another application may deny delete sharing.
            if ((renamed != ERROR_SHARING_VIOLATION && renamed != ERROR_ACCESS_DENIED) || GetTickCount64() >= deadline)
                io_failure(L"无法提交任务记录：" + std::wstring(name), renamed);
            Sleep(10);
        }
    } catch (...) {
        file.reset();
        DeleteFileW(extended_path(temporary).c_str());
        throw;
    }
}
std::wstring read_text(const fs::path& path) {
    // A committed record is immutable. The writer may still hold its write/delete handle.
    Handle file(CreateFileW(extended_path(path).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                            OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!file) io_failure(L"无法打开任务记录");
    FILE_ATTRIBUTE_TAG_INFO attributes{};
    if (!GetFileInformationByHandleEx(file.get(), FileAttributeTagInfo, &attributes, sizeof(attributes))) io_failure(L"无法检查任务记录");
    require((attributes.FileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) == 0,
            Status::unsafe_path, L"任务记录不能是链接或目录。");
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file.get(), &size)) io_failure(L"无法读取任务记录长度");
    require(size.QuadPart > 0 && size.QuadPart < 65536, Status::corrupt, L"任务记录长度无效。");
    std::string bytes(static_cast<std::size_t>(size.QuadPart), '\0');
    DWORD read = 0;
    if (!ReadFile(file.get(), bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr) || read != bytes.size()) io_failure(L"任务记录读取不完整");
    const int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(), static_cast<int>(bytes.size()), nullptr, 0);
    require(length > 0, Status::corrupt, L"任务记录编码无效。");
    std::wstring text(static_cast<std::size_t>(length), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(), static_cast<int>(bytes.size()), text.data(), length) != length)
        io_failure(L"任务记录解码失败");
    return text;
}
std::wstring event_name(std::wstring_view id) { return L"Local\\Hunlongyu.Extract.Cancel." + std::wstring(id); }
void recover(const fs::path& directory, std::wstring_view id) {
    if (read_text(directory / L"state.txt") != L"running") return;
    Handle active(OpenEventW(SYNCHRONIZE, FALSE, event_name(id).c_str()));
    if (active || GetLastError() != ERROR_FILE_NOT_FOUND) return;
    // 父进程已结束：不重跑安装包，也不从可修改的磁盘记录推导删除权限。
    const auto note = L"上次任务被中断，不能视为解包完成。已提交的文件保留；残留临时目录请结合日志检查。\r\n";
    replace_text(directory, L"interrupted.txt", note);
    replace_text(directory, L"state.txt", L"interrupted");
    try { replace_text(directory, L"summary.txt", note + read_text(directory / L"summary.txt")); } catch (...) {}
    replace_text(directory, L"open-target.txt", directory.wstring());
    log::write(log::Level::warning, L"job.recovered", id);
}
}

fs::path jobs_directory() { return local_data() / L"Extract" / L"jobs"; }

JobRecord::JobRecord() : id_(unique_id()) {
    cancel_ = Handle(CreateEventW(nullptr, TRUE, FALSE, event_name(id_).c_str()));
    if (!cancel_) io_failure(L"无法创建任务取消事件");
    require(GetLastError() != ERROR_ALREADY_EXISTS, Status::internal_error, L"任务标识冲突。");
    auto path = local_data();
    locks_ = lock_ancestors(path);
    for (const auto& component : {std::wstring(L"Extract"), std::wstring(L"jobs"), id_}) {
        path /= component;
        if (!CreateDirectoryW(extended_path(path).c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS)
            io_failure(L"无法创建任务记录目录");
        locks_.push_back(lock_directory(path));
    }
    directory_ = path;
    log::detail(log::Level::info, L"job.created", [&] { return L"job=" + id_ + L"; directory=" + directory_.wstring(); });
    update(L"任务正在执行。\r\n");
    replace_text(directory_, L"open-target.txt", directory_.wstring());
    replace_text(directory_, L"state.txt", L"running");
    replace_text(directory_.parent_path(), L"latest.txt", id_);
}

void JobRecord::finish(const std::wstring& summary, const fs::path& open_target) {
    update(summary);
    replace_text(directory_, L"open-target.txt", (open_target.empty() ? directory_ : open_target).wstring());
    replace_text(directory_, L"state.txt", L"finished");
}
void JobRecord::update(const std::wstring& summary) {
    replace_text(directory_, L"summary.txt", summary + L"\r\n详细日志：" + log::location() + L"\r\n");
}

bool valid_job_id(std::wstring_view id) noexcept {
    if (id.size() != 36) return false;
    for (std::size_t i = 0; i < id.size(); ++i) {
        const wchar_t c = id[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) { if (c != L'-') return false; }
        else if (!((c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f') || (c >= L'A' && c <= L'F'))) return false;
    }
    return true;
}

void open_job(std::wstring_view id) {
    require(valid_job_id(id), Status::unsafe_path, L"通知任务标识无效。");
    const auto directory = jobs_directory() / id;
    auto guards = lock_ancestors(directory);
    if (GetFileAttributesW(extended_path(directory / L"state.txt").c_str()) != INVALID_FILE_ATTRIBUTES) recover(directory, id);
    const auto target = absolute_path(read_text(directory / L"open-target.txt"));
    auto target_guards = lock_ancestors(target);
    const auto result = reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", target.c_str(), nullptr, nullptr, SW_SHOWNORMAL));
    if (result <= 32) io_failure(L"无法打开结果目录", static_cast<DWORD>(result));
}

void open_last_job() {
    const auto directory = jobs_directory();
    auto guards = lock_ancestors(directory);
    open_job(read_text(directory / L"latest.txt"));
}

void cancel_job(std::wstring_view id) {
    require(valid_job_id(id), Status::unsafe_path, L"取消任务标识无效。");
    Handle event(OpenEventW(EVENT_MODIFY_STATE, FALSE, event_name(id).c_str()));
    if (!event) io_failure(L"任务已结束或不存在");
    if (!SetEvent(event.get())) io_failure(L"无法请求取消任务");
    log::write(log::Level::info, L"job.cancel_requested", id);
}
void cancel_last_job() {
    const auto directory = jobs_directory(); const auto guards = lock_ancestors(directory);
    cancel_job(read_text(directory / L"latest.txt"));
}
void recover_last_job() noexcept {
    try {
        const auto root = jobs_directory(); const auto guards = lock_ancestors(root);
        const auto id = read_text(root / L"latest.txt");
        require(valid_job_id(id), Status::unsafe_path, L"任务记录标识无效。");
        const auto directory = root / id; const auto locks = lock_ancestors(directory);
        if (GetFileAttributesW(extended_path(directory / L"state.txt").c_str()) != INVALID_FILE_ATTRIBUTES) recover(directory, id);
    } catch (...) { /* 无旧任务、旧版记录或记录不可读，不影响新任务。 */ }
}
} // namespace extract::platform
