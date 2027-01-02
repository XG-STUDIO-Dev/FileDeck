// Copyright 2026 XGstudio
// SPDX-License-Identifier: Apache-2.0
//
// POSIX implementation of FileDeck file operations, Freedesktop trash,
// file clipboard integration and undo stubs.

#include "main/FileOperations.h"
#include "main/LocalDirectory.h"
#include "main/ShellMenu.h"

#include "linux/Compat.h"
#include "linux/Platform.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <unordered_set>

#include <QClipboard>
#include <QCoreApplication>
#include <QGuiApplication>
#include <QMimeData>
#include <QThread>
#include <QUrl>
#include <QVariant>

namespace filedeck {
namespace {

std::string Bytes(const std::wstring& path) { return platform::ToUtf8(path); }
std::wstring Wide(const std::string& bytes) { return platform::FromUtf8(bytes); }

std::wstring Join(const std::wstring& a, const std::wstring& b) {
    return platform::JoinPath(a, b);
}

std::wstring BaseName(const std::wstring& path) {
    return platform::LeafPath(path);
}

std::wstring DirName(const std::wstring& path) {
    return platform::ParentPath(path);
}

bool Lstat(const std::wstring& path, struct stat& st) {
    return ::lstat(Bytes(path).c_str(), &st) == 0;
}

bool PathExists(const std::wstring& path) {
    struct stat st{};
    return Lstat(path, st);
}

std::wstring JoinUnique(const std::wstring& directory, const std::wstring& name, bool directoryType) {
    std::wstring candidate = Join(directory, name);
    if (!PathExists(candidate)) return candidate;
    // split base / extension for files
    std::wstring stem = name, ext;
    if (!directoryType) {
        const auto dot = name.find_last_of(L'.');
        if (dot != std::wstring::npos && dot > 0) { stem = name.substr(0, dot); ext = name.substr(dot); }
    }
    for (int n = 2; n < 10000; ++n) {
        candidate = Join(directory, stem + L" (" + std::to_wstring(n) + L")" + ext);
        if (!PathExists(candidate)) return candidate;
    }
    return {};
}

bool CopyRegular(const std::wstring& src, const std::wstring& dst, std::wstring& error) {
    const int in = ::open(Bytes(src).c_str(), O_RDONLY | O_CLOEXEC);
    if (in < 0) { error = L"无法读取：" + src; return false; }
    struct stat st{};
    if (::fstat(in, &st) != 0) { ::close(in); error = L"无法读取：" + src; return false; }
    const int out = ::open(Bytes(dst).c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, st.st_mode & 07777);
    if (out < 0) {
        const int saved = errno;
        ::close(in);
        error = saved == EEXIST ? L"已存在同名项目" : (L"无法写入：" + dst);
        return false;
    }
    char buffer[65536];
    bool ok = true;
    for (;;) {
        const ssize_t n = ::read(in, buffer, sizeof(buffer));
        if (n < 0) { if (errno == EINTR) continue; ok = false; break; }
        if (n == 0) break;
        ssize_t off = 0;
        while (off < n) {
            const ssize_t w = ::write(out, buffer + off, static_cast<size_t>(n - off));
            if (w < 0) { if (errno == EINTR) continue; ok = false; break; }
            off += w;
        }
        if (!ok) break;
    }
    ::fchmod(out, st.st_mode & 07777);
    ::close(out);
    ::close(in);
    if (!ok) { error = L"复制失败：" + src; ::unlink(Bytes(dst).c_str()); return false; }
    return true;
}

bool CopyTree(const std::wstring& src, const std::wstring& dst, std::wstring& error, bool overwriteTarget = false) {
    struct stat st{};
    if (!Lstat(src, st)) { error = L"找不到项目：" + src; return false; }
    if (S_ISLNK(st.st_mode)) {
        if (PathExists(dst) && !overwriteTarget) { error = L"已存在同名项目"; return false; }
        char target[4096];
        const ssize_t n = ::readlink(Bytes(src).c_str(), target, sizeof(target) - 1);
        if (n < 0) { error = L"无法读取符号链接"; return false; }
        target[n] = '\0';
        if (::symlink(target, Bytes(dst).c_str()) != 0) { error = L"无法创建符号链接"; return false; }
        return true;
    }
    if (S_ISDIR(st.st_mode)) {
        if (::mkdir(Bytes(dst).c_str(), st.st_mode & 07777) != 0) {
            if (errno != EEXIST) { error = L"无法创建文件夹：" + dst; return false; }
        }
        DIR* dir = ::opendir(Bytes(src).c_str());
        if (!dir) { error = L"无法读取文件夹：" + src; return false; }
        bool ok = true;
        while (const dirent* ent = ::readdir(dir)) {
            const std::string name = ent->d_name;
            if (name == "." || name == "..") continue;
            if (!CopyTree(Join(src, Wide(name)), Join(dst, Wide(name)), error, false)) { ok = false; break; }
        }
        ::closedir(dir);
        if (!ok) return false;
        ::chmod(Bytes(dst).c_str(), st.st_mode & 07777);
        return true;
    }
    if (S_ISREG(st.st_mode)) {
        if (overwriteTarget) ::unlink(Bytes(dst).c_str());
        return CopyRegular(src, dst, error);
    }
    error = L"不支持的项目类型：" + src;
    return false;
}

bool RemoveTree(const std::wstring& path, std::wstring& error) {
    struct stat st{};
    if (!Lstat(path, st)) {
        if (errno == ENOENT) return true;
        error = L"无法访问：" + path;
        return false;
    }
    if (S_ISDIR(st.st_mode)) {
        DIR* dir = ::opendir(Bytes(path).c_str());
        if (!dir) { error = L"无法读取文件夹：" + path; return false; }
        bool ok = true;
        while (const dirent* ent = ::readdir(dir)) {
            const std::string name = ent->d_name;
            if (name == "." || name == "..") continue;
            if (!RemoveTree(Join(path, Wide(name)), error)) { ok = false; break; }
        }
        ::closedir(dir);
        if (!ok) return false;
        if (::rmdir(Bytes(path).c_str()) != 0) { error = L"文件夹仍有未删除的内容"; return false; }
        return true;
    }
    if (::unlink(Bytes(path).c_str()) != 0) {
        error = errno == EACCES ? L"没有操作权限" : L"无法删除：" + path;
        return false;
    }
    return true;
}

std::string UrlEncodePath(const std::string& bytes) {
    static const char hex[] = "0123456789ABCDEF";
    std::string out;
    for (unsigned char ch : bytes) {
        if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
            ch == '-' || ch == '_' || ch == '.' || ch == '~' || ch == '/') {
            out.push_back(static_cast<char>(ch));
        } else {
            out.push_back('%');
            out.push_back(hex[ch >> 4]);
            out.push_back(hex[ch & 15]);
        }
    }
    return out;
}

std::string DeletionDate() {
    const std::time_t now = std::time(nullptr);
    std::tm local{};
    ::localtime_r(&now, &local);
    char buffer[32];
    std::strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%S", &local);
    return buffer;
}

bool EnsureTrashDirs(std::wstring& error) {
    const std::wstring base = platform::TrashDir();
    // XDG_DATA_HOME (or ~/.local/share) may not exist yet on a fresh account;
    // create the whole chain instead of only the leaf directory.
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(Bytes(base + L"/files")), ec);
    if (!ec) std::filesystem::create_directories(std::filesystem::path(Bytes(base + L"/info")), ec);
    if (ec) {
        struct stat existing{};
        for (const auto& dir : {base, base + L"/files", base + L"/info"}) {
            if (::stat(Bytes(dir).c_str(), &existing) != 0 || !S_ISDIR(existing.st_mode)) {
                error = L"无法创建回收站目录：" + dir;
                return false;
            }
        }
    }
    for (const auto& dir : {base, base + L"/files", base + L"/info"}) {
        ::chmod(Bytes(dir).c_str(), 0700);
    }
    return true;
}

bool MoveToTrash(const std::wstring& absolutePath, std::wstring& error) {
    const std::wstring name = BaseName(absolutePath);
    if (name.empty()) { error = L"名称无效"; return false; }
    if (!EnsureTrashDirs(error)) return false;
    const std::wstring trash = platform::TrashDir();
    const std::wstring files = trash + L"/files";
    const std::wstring info = trash + L"/info";
    // Choose unused name in both files and info.
    std::wstring trashName = name;
    for (int n = 2; n < 100000; ++n) {
        if (!PathExists(Join(files, trashName)) && !PathExists(Join(info, trashName + L".trashinfo"))) break;
        std::wstring stem = name, ext;
        const auto dot = name.find_last_of(L'.');
        if (dot != std::wstring::npos && dot > 0) { stem = name.substr(0, dot); ext = name.substr(dot); }
        trashName = stem + L"." + std::to_wstring(n) + ext;
    }
    const std::wstring target = Join(files, trashName);
    const std::wstring infoPath = Join(info, trashName + L".trashinfo");
    std::string infoText = "[Trash Info]\nPath=" + UrlEncodePath(Bytes(absolutePath)) +
                           "\nDeletionDate=" + DeletionDate() + "\n";
    {
        std::ofstream record(Bytes(infoPath), std::ios::binary | std::ios::trunc);
        if (!record) { error = L"无法写入回收站记录"; return false; }
        record.write(infoText.data(), static_cast<std::streamsize>(infoText.size()));
        if (!record) { error = L"无法写入回收站记录"; ::unlink(Bytes(infoPath).c_str()); return false; }
    }
    if (::rename(Bytes(absolutePath).c_str(), Bytes(target).c_str()) != 0) {
        if (errno == EXDEV) {
            std::wstring copyError;
            if (!CopyTree(absolutePath, target, copyError)) {
                ::unlink(Bytes(infoPath).c_str());
                error = copyError.empty() ? L"无法移到回收站" : copyError;
                return false;
            }
            std::wstring removeError;
            if (!RemoveTree(absolutePath, removeError)) {
                std::wstring cleanup;
                RemoveTree(target, cleanup);
                ::unlink(Bytes(infoPath).c_str());
                error = removeError.empty() ? L"无法移到回收站" : removeError;
                return false;
            }
        } else {
            ::unlink(Bytes(infoPath).c_str());
            error = L"无法移到回收站：" + name;
            return false;
        }
    }
    return true;
}

std::wstring OriginalFromId(const RecycleInfo& item) {
    if (item.shellIdentity) return {};
    const std::string id = item.id;
    const auto first = id.find('\n');
    if (first == std::string::npos) return {};
    const auto second = id.find('\n', first + 1);
    if (second == std::string::npos) return {};
    return Wide(id.substr(second + 1));
}

std::wstring InfoPathFor(const std::wstring& parsingName) {
    const std::wstring name = BaseName(parsingName);
    return platform::TrashDir() + L"/info/" + name + L".trashinfo";
}

bool InTrash(const std::wstring& parsingName);

bool RestoreItem(const std::shared_ptr<const RecycleInfo>& item, std::wstring& error) {
    if (!item) return false;
    if (item->shellIdentity || !InTrash(item->parsingName)) {
        error = L"回收站内容已变化，请刷新后重试";
        return false;
    }
    if (!PathExists(item->parsingName)) { error = L"回收站内容已变化，请重新选择"; return false; }
    std::wstring original = OriginalFromId(*item);
    std::wstring folder = item->folder;
    std::wstring name = BaseName(original);
    if (original.empty()) {
        name = BaseName(item->parsingName);
        original = Join(folder, name);
    }
    struct stat parentStat{};
    if (folder.empty() || ::stat(Bytes(folder).c_str(), &parentStat) != 0 || !S_ISDIR(parentStat.st_mode)) {
        error = L"无法访问原位置：" + folder;
        return false;
    }
    struct stat contentStat{};
    if (!Lstat(item->parsingName, contentStat)) { error = L"回收站内容已变化，请重新选择"; return false; }
    const std::wstring destination = JoinUnique(folder, name, S_ISDIR(contentStat.st_mode));
    if (destination.empty()) { error = L"无法还原：" + name; return false; }
    if (::rename(Bytes(item->parsingName).c_str(), Bytes(destination).c_str()) != 0) {
        if (errno == EXDEV) {
            std::wstring copyError;
            if (!CopyTree(item->parsingName, destination, copyError)) {
                error = copyError.empty() ? L"无法还原：" + name : copyError;
                return false;
            }
            std::wstring removeError;
            if (!RemoveTree(item->parsingName, removeError)) {
                error = removeError.empty() ? L"无法还原：" + name : removeError;
                return false;
            }
        } else {
            error = L"无法还原：" + name;
            return false;
        }
    }
    ::unlink(Bytes(InfoPathFor(item->parsingName)).c_str());
    return true;
}

bool PurgeItem(const std::shared_ptr<const RecycleInfo>& item, std::wstring& error) {
    if (!item) return false;
    if (item->shellIdentity || !InTrash(item->parsingName)) {
        error = L"回收站内容已变化，请刷新后重试";
        return false;
    }
    if (!PathExists(item->parsingName)) { error = L"回收站内容已变化，请刷新后重试"; return false; }
    if (!RemoveTree(item->parsingName, error)) return false;
    ::unlink(Bytes(InfoPathFor(item->parsingName)).c_str());
    return true;
}

bool IsInside(const std::filesystem::path& parent, const std::filesystem::path& child) {
    auto p = parent.begin(), c = child.begin();
    for (; p != parent.end(); ++p, ++c) {
        if (c == child.end() || *p != *c) return false;
    }
    return true;
}

bool InTrash(const std::wstring& parsingName) {
    const auto trash = std::filesystem::path(Bytes(platform::TrashDir() + L"/files")).lexically_normal();
    const auto item = std::filesystem::path(Bytes(parsingName)).lexically_normal();
    return item != trash && IsInside(trash, item);
}

bool Transfer(const FileOperationRequest& request, FileOperationResult& result, bool move) {
    if (request.sources.empty()) { result.error = L"没有要传送的项目"; return false; }
    const std::wstring destinationDir = platform::NormalizePath(request.directory);
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(Bytes(destinationDir)), ec);
    struct stat destStat{};
    if (::stat(Bytes(destinationDir).c_str(), &destStat) != 0 || !S_ISDIR(destStat.st_mode)) {
        result.error = L"找不到目标文件夹";
        return false;
    }
    result.affectedDirectories.push_back(destinationDir);
    std::wstring firstError;
    for (const auto& rawSource : request.sources) {
        const std::wstring source = platform::NormalizePath(rawSource);
        struct stat st{};
        if (source.empty() || !Lstat(source, st)) {
            if (firstError.empty()) firstError = L"项目已不存在";
            continue;
        }
        const auto sourcePath = std::filesystem::path(Bytes(source));
        const auto destPath = std::filesystem::path(Bytes(destinationDir));
        if (IsInside(sourcePath, destPath)) {
            if (firstError.empty()) firstError = L"不能传送到项目本身或其子目录";
            continue;
        }
        const std::wstring name = BaseName(source);
        if (name.empty()) { if (firstError.empty()) firstError = L"名称无效"; continue; }
        if (move) {
            // Same-folder moves are no-ops, matching the Windows provider.
            if (sourcePath.parent_path() == destPath) { ++result.skipped; continue; }
            result.affectedDirectories.push_back(DirName(source));
        }
        if (!move) {
            const std::wstring target = JoinUnique(destinationDir, name, S_ISDIR(st.st_mode));
            if (target.empty()) { if (firstError.empty()) firstError = L"已存在同名项目"; continue; }
            std::wstring error;
            if (!CopyTree(source, target, error)) {
                if (firstError.empty()) firstError = error;
                continue;
            }
            ++result.completed;
        } else {
            // Move
            const std::wstring target = JoinUnique(destinationDir, name, S_ISDIR(st.st_mode));
            if (target.empty()) { if (firstError.empty()) firstError = L"已存在同名项目"; continue; }
            if (::rename(Bytes(source).c_str(), Bytes(target).c_str()) == 0) {
                ++result.completed;
                continue;
            }
            if (errno == EXDEV) {
                std::wstring error;
                if (!CopyTree(source, target, error)) {
                    if (firstError.empty()) firstError = error;
                    continue;
                }
                if (!RemoveTree(source, error)) {
                    std::wstring cleanup;
                    RemoveTree(target, cleanup);
                    if (firstError.empty()) firstError = error;
                    continue;
                }
                ++result.completed;
                continue;
            }
            if (firstError.empty()) firstError = L"无法移动：" + name;
        }
    }
    if (!firstError.empty()) result.error = firstError;
    return firstError.empty();
}

HRESULT Execute(FileOperationResult& result) {
    auto& request = result.request;
    switch (request.kind) {
    case FileOperationKind::Open: {
        if (request.names.empty() || request.names.size() != 1 || !IsValidFileName(request.names.front())) {
            result.error = L"名称无效";
            return E_INVALIDARG;
        }
        const std::wstring target = Join(request.directory, request.names.front());
        if (!PathExists(target)) { result.error = L"项目已不存在"; return E_FAIL; }
        struct stat st{};
        Lstat(target, st);
        if (S_ISDIR(st.st_mode)) {
            // Directories are normally navigated in-app; opening externally falls back to xdg-open.
            if (!platform::OpenExternal(target)) { result.error = L"无法打开"; return E_FAIL; }
        } else if (!platform::OpenExternal(target)) {
            result.error = L"无法打开"; return E_FAIL;
        }
        return S_OK;
    }
    case FileOperationKind::Rename: {
        if (request.names.size() != 1 || !IsValidFileName(request.names.front()) ||
            !IsValidFileName(request.newName)) {
            result.error = L"名称无效";
            return E_INVALIDARG;
        }
        const std::wstring source = Join(request.directory, request.names.front());
        const std::wstring target = Join(request.directory, request.newName);
        if (request.names.front() == request.newName) return S_OK;
        if (!PathExists(source)) { result.error = L"项目已不存在"; return E_FAIL; }
        bool caseOnly = false;
        {
            const std::wstring a = request.names.front(), b = request.newName;
            caseOnly = a.size() == b.size() && CompareStringOrdinal(a.data(), static_cast<int>(a.size()),
                       b.data(), static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
        }
        if (!caseOnly && PathExists(target)) { result.error = L"已存在同名项目"; return E_FAIL; }
        if (::rename(Bytes(source).c_str(), Bytes(target).c_str()) != 0) {
            result.error = errno == EACCES ? L"没有操作权限" : L"无法重命名";
            return E_FAIL;
        }
        result.affectedDirectories.push_back(request.directory);
        return S_OK;
    }
    case FileOperationKind::NewFolder: {
        for (int i = 1; i <= 10000; ++i) {
            request.newName = L"新建文件夹";
            if (i > 1) request.newName += L" (" + std::to_wstring(i) + L")";
            const std::wstring path = Join(request.directory, request.newName);
            if (::mkdir(Bytes(path).c_str(), 0777) == 0) {
                result.affectedDirectories.push_back(request.directory);
                return S_OK;
            }
            if (errno != EEXIST) { result.error = L"无法创建文件夹"; return E_FAIL; }
        }
        result.error = L"已存在同名项目";
        return E_FAIL;
    }
    case FileOperationKind::Recycle: {
        if (request.names.empty()) { result.error = L"名称无效"; return E_INVALIDARG; }
        std::wstring firstError;
        for (const auto& name : request.names) {
            if (!IsValidFileName(name)) { if (firstError.empty()) firstError = L"名称无效"; continue; }
            const std::wstring path = Join(request.directory, name);
            if (!PathExists(path)) { if (firstError.empty()) firstError = L"项目已不存在"; continue; }
            std::wstring error;
            if (!MoveToTrash(path, error)) { if (firstError.empty()) firstError = error; continue; }
            ++result.completed;
        }
        result.affectedDirectories.push_back(request.directory);
        result.affectedDirectories.push_back(kRecycleBinPath);
        if (!firstError.empty()) { result.error = firstError; return E_FAIL; }
        return S_OK;
    }
    case FileOperationKind::Copy:
    case FileOperationKind::Move: {
        if (request.directory.empty()) { result.error = L"找不到目标文件夹"; return E_FAIL; }
        return Transfer(request, result, request.kind == FileOperationKind::Move) ? S_OK : E_FAIL;
    }
    case FileOperationKind::Restore:
    case FileOperationKind::Purge: {
        if (request.directory != kRecycleBinPath || request.recycled.empty()) {
            result.error = L"回收站内容已变化，请刷新后重试";
            return E_INVALIDARG;
        }
        const bool restore = request.kind == FileOperationKind::Restore;
        std::wstring firstError;
        for (const auto& item : request.recycled) {
            std::wstring error;
            const bool ok = restore ? RestoreItem(item, error) : PurgeItem(item, error);
            if (!ok) {
                if (firstError.empty()) firstError = error;
                continue;
            }
            ++result.completed;
            if (restore && item) result.affectedDirectories.push_back(item->folder);
        }
        if (result.error.empty() && !firstError.empty()) result.error = firstError;
        return firstError.empty() ? S_OK : E_FAIL;
    }
    case FileOperationKind::QueryUndo:
        result.error = L"没有可撤销的系统文件操作";
        return S_FALSE;
    case FileOperationKind::Undo:
        result.error = L"当前平台不支持撤销系统文件操作";
        return E_FAIL;
    }
    return E_INVALIDARG;
}

} // namespace

bool IsValidFileName(std::wstring_view name) {
    if (name.empty() || name.size() > 255) return false;
    if (name == L"." || name == L"..") return false;
    for (const wchar_t ch : name) {
        if (ch == L'/' || ch == L'\0') return false;
    }
    return true;
}

HRESULT PurgePhysicalItems(FileOperationResult& result) {
    if (result.request.kind != FileOperationKind::Purge || result.request.directory != kRecycleBinPath)
        return E_INVALIDARG;
    std::wstring firstError;
    for (const auto& item : result.request.recycled) {
        std::wstring error;
        if (!PurgeItem(item, error)) { if (firstError.empty()) firstError = error; continue; }
        ++result.completed;
    }
    if (!firstError.empty()) result.error = firstError;
    return firstError.empty() ? S_OK : E_FAIL;
}

FileOperationQueue::FileOperationQueue(std::function<void()> notify, HWND owner)
    : notify_(std::move(notify)), owner_(owner), worker_(&FileOperationQueue::Run, this) {}

FileOperationQueue::~FileOperationQueue() {
    {
        std::lock_guard lock(mutex_);
        closing_ = true;
    }
    wake_.notify_one();
    if (worker_.joinable()) worker_.join();
}

void FileOperationQueue::Enqueue(FileOperationRequest request) {
    {
        std::lock_guard lock(mutex_);
        if (closing_) return;
        queue_.push_back(std::move(request));
    }
    wake_.notify_one();
}

std::deque<FileOperationResult> FileOperationQueue::Take() {
    std::lock_guard lock(mutex_);
    return std::exchange(results_, {});
}

void FileOperationQueue::Run() {
    for (;;) {
        FileOperationResult result;
        {
            std::unique_lock lock(mutex_);
            wake_.wait(lock, [&] { return closing_ || !queue_.empty(); });
            if (closing_) break;
            result.request = std::move(queue_.front());
            queue_.pop_front();
        }
        const HRESULT hr = Execute(result);
        if (result.error.empty() && FAILED(hr)) result.error = L"操作失败";
        bool notify;
        {
            std::lock_guard lock(mutex_);
            if (closing_) break;
            notify = results_.empty();
            results_.push_back(std::move(result));
        }
        if (notify && notify_) notify_();
    }
}

namespace {

std::mutex g_clipMutex;
ClipboardFiles g_processClipboard;
bool g_processHasClipboard = false;

bool OnGuiThread() {
    auto* app = QCoreApplication::instance();
    return app && QThread::currentThread() == app->thread();
}

void PublishToQtClipboard(const std::vector<std::wstring>& paths, bool move) {
    if (!OnGuiThread() || !qobject_cast<QGuiApplication*>(QCoreApplication::instance())) return;
    QClipboard* clipboard = QGuiApplication::clipboard();
    if (!clipboard) return;
    auto* mime = new QMimeData();
    QList<QUrl> urls;
    for (const auto& path : paths) urls.append(QUrl::fromLocalFile(QString::fromUtf8(Bytes(path).c_str())));
    mime->setUrls(urls);
    if (move) mime->setData("application/x-filedeck-move", QByteArray("1"));
    mime->setData("application/x-filedeck-files", QByteArray("1"));
    clipboard->setMimeData(mime);
}

bool ReadFromQtClipboard(ClipboardFiles& files) {
    if (!OnGuiThread() || !qobject_cast<QGuiApplication*>(QCoreApplication::instance())) return false;
    QClipboard* clipboard = QGuiApplication::clipboard();
    if (!clipboard) return false;
    const QMimeData* mime = clipboard->mimeData();
    if (!mime) return false;
    if (!mime->hasUrls() && !mime->hasFormat("application/x-filedeck-files")) return false;
    files = {};
    for (const QUrl& url : mime->urls()) {
        if (!url.isLocalFile()) continue;
        const QByteArray local = url.toLocalFile().toUtf8();
        files.paths.push_back(Wide(std::string(local.constData(), static_cast<size_t>(local.size()))));
    }
    if (files.paths.empty()) return false;
    files.move = mime->hasFormat("application/x-filedeck-move");
    return true;
}

} // namespace

bool SetClipboardFiles(const std::vector<std::wstring>& paths, bool move) {
    if (paths.empty()) return false;
    {
        std::lock_guard lock(g_clipMutex);
        g_processClipboard = {paths, move};
        g_processHasClipboard = true;
    }
    PublishToQtClipboard(paths, move);
    return true;
}

bool ReadClipboardFiles(ClipboardFiles& files) {
    // Prefer the in-process record so cut/copy remains reliable on every platform plugin.
    ClipboardFiles external;
    if (ReadFromQtClipboard(external)) {
        std::lock_guard lock(g_clipMutex);
        if (g_processHasClipboard) {
            bool same = external.paths == g_processClipboard.paths;
            if (same) {
                files = g_processClipboard;
                return true;
            }
            // clipboard was replaced externally
            g_processHasClipboard = false;
        }
        files = std::move(external);
        return true;
    }
    std::lock_guard lock(g_clipMutex);
    if (!g_processHasClipboard) return false;
    files = g_processClipboard;
    return true;
}

bool HasClipboardFiles() {
    {
        std::lock_guard lock(g_clipMutex);
        if (g_processHasClipboard) return true;
    }
    ClipboardFiles files;
    return ReadFromQtClipboard(files);
}

} // namespace filedeck
