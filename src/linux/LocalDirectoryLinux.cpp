// Copyright 2026 XGstudio
// SPDX-License-Identifier: Apache-2.0

#include "main/LocalDirectory.h"

#include "linux/Compat.h"
#include "linux/Platform.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <map>
#include <poll.h>
#include <sstream>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include <unordered_set>
#include <utility>

namespace filedeck {
namespace {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

constexpr uint32_t kWatchMask = IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO |
                                IN_ATTRIB | IN_CLOSE_WRITE | IN_DELETE_SELF | IN_MOVE_SELF;

bool Before(const Row& a, const Row& b) {
    if (a->directory != b->directory) return a->directory;
    const int order = CompareStringOrdinal(a->name.data(), static_cast<int>(a->name.size()),
                                           b->name.data(), static_cast<int>(b->name.size()), TRUE);
    return order == CSTR_EQUAL ? a->name < b->name : order == CSTR_LESS_THAN;
}

uint32_t ErrnoToError(int error) {
    switch (error) {
    case ENOENT: return ERROR_FILE_NOT_FOUND;
    case ENOTDIR: return ERROR_PATH_NOT_FOUND;
    case EACCES:
    case EPERM: return ERROR_ACCESS_DENIED;
    case ENODEV:
    case ENXIO: return ERROR_NOT_READY;
    case EIO: return 5;
    default: return static_cast<uint32_t>(error);
    }
}

std::wstring JoinNative(const std::wstring& base, const std::wstring& name) {
    return platform::JoinPath(base, name);
}

Row MakeRow(const std::wstring& parent, const std::wstring& name) {
    const std::wstring full = JoinNative(parent, name);
    const std::string fullBytes = platform::PathBytes(full);
    struct stat st{};
    if (::lstat(fullBytes.c_str(), &st) != 0) return nullptr;
    uint32_t attrs = 0;
    bool directory = false;
    if (S_ISDIR(st.st_mode)) { directory = true; attrs |= FILE_ATTRIBUTE_DIRECTORY; }
    if (S_ISLNK(st.st_mode)) {
        attrs |= FILE_ATTRIBUTE_REPARSE_POINT;
        // Symlinks to directories behave like directories (navigate on open),
        // matching how Windows exposes directory symlinks/junctions.
        struct stat target{};
        if (::stat(fullBytes.c_str(), &target) == 0 && S_ISDIR(target.st_mode)) {
            directory = true;
            attrs |= FILE_ATTRIBUTE_DIRECTORY;
        }
    }
    if (!name.empty() && name.front() == L'.' && name != L"." && name != L"..") attrs |= FILE_ATTRIBUTE_HIDDEN;
    if (!(st.st_mode & S_IWUSR)) attrs |= FILE_ATTRIBUTE_READONLY;
    const uint64_t modified = platform::UnixTimeToFileTime(st.st_mtim.tv_sec, st.st_mtim.tv_nsec);
    return std::make_shared<Entry>(name, static_cast<uint64_t>(st.st_size), directory, modified, attrs);
}

void ApplyChanges(Listing& list, const std::unordered_set<std::wstring>& names) {
    std::erase_if(list.rows, [&](const Row& row) { return names.contains(row->name); });
    const auto kept = list.rows.size();
    for (const auto& name : names) {
        if (auto row = MakeRow(list.path, name)) list.rows.push_back(std::move(row));
    }
    list.SortBatch(kept);
}

std::wstring DecodeUrl(std::wstring_view text) {
    std::string bytes = platform::PathBytes(text);
    std::string out;
    out.reserve(bytes.size());
    auto hex = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (size_t i = 0; i < bytes.size(); ++i) {
        if (bytes[i] == '%' && i + 2 < bytes.size()) {
            const int hi = hex(bytes[i + 1]), lo = hex(bytes[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>(hi * 16 + lo));
                i += 2;
                continue;
            }
        }
        out.push_back(bytes[i]);
    }
    return platform::FromUtf8(out);
}

uint64_t ParseTrashDate(const std::string& value) {
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, s = 0;
    if (std::sscanf(value.c_str(), "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &h, &mi, &s) < 3) return 0;
    std::tm tm{};
    tm.tm_year = y - 1900; tm.tm_mon = mo - 1; tm.tm_mday = d;
    tm.tm_hour = h; tm.tm_min = mi; tm.tm_sec = s;
    const std::time_t epoch = ::mktime(&tm);
    return platform::UnixTimeToFileTime(epoch, 0);
}

struct TrashMeta {
    bool valid = false;
    std::wstring original;
    uint64_t deleted = 0;
};

TrashMeta ReadTrashInfo(const std::wstring& infoPath) {
    TrashMeta meta;
    std::ifstream file(platform::PathBytes(infoPath), std::ios::binary);
    if (!file) return meta;
    std::string line;
    bool header = false;
    while (std::getline(file, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line == "[Trash Info]") { header = true; continue; }
        if (line.rfind("Path=", 0) == 0) {
            meta.original = DecodeUrl(platform::FromUtf8(line.substr(5)));
            meta.valid = !meta.original.empty();
        } else if (line.rfind("DeletionDate=", 0) == 0) {
            meta.deleted = ParseTrashDate(line.substr(13));
        }
    }
    if (!header) meta.valid = false;
    return meta;
}

} // namespace

void Listing::SortBatch(size_t sorted) {
    const auto middle = rows.begin() + static_cast<std::ptrdiff_t>(sorted);
    if (!std::is_sorted(middle, rows.end(), Before)) std::sort(middle, rows.end(), Before);
    if (sorted && middle != rows.end() && Before(*middle, middle[-1]))
        std::inplace_merge(rows.begin(), middle, rows.end(), Before);
    sortedByName = true;
}

LocalDirectory::LocalDirectory(std::function<void()> notify)
    : notify_(std::move(notify)), worker_(&LocalDirectory::Run, this) {}

LocalDirectory::~LocalDirectory() {
    {
        std::lock_guard lock(mutex_);
        closing_ = true;
        ++generation_;
    }
    wake_.notify_one();
    if (worker_.joinable()) worker_.join();
}

void LocalDirectory::Open(std::wstring path) {
    {
        std::lock_guard lock(mutex_);
        request_ = std::move(path);
        ++generation_;
        pending_.reset();
    }
    wake_.notify_one();
}

Snapshot LocalDirectory::Take() {
    std::lock_guard lock(mutex_);
    return std::exchange(pending_, nullptr);
}

void LocalDirectory::Publish(Snapshot snapshot, uint64_t generation) {
    bool notify;
    {
        std::lock_guard lock(mutex_);
        if (generation != generation_) return;
        notify = !pending_;
        pending_.swap(snapshot);
    }
    if (notify && notify_) notify_();
}

void LocalDirectory::PublishBatch(Listing& list, size_t& sorted, uint64_t generation) {
    {
        std::lock_guard lock(mutex_);
        if (pending_ && pending_->rows.size() >= 64) return;
    }
    list.SortBatch(sorted);
    sorted = list.rows.size();
    Publish(std::make_shared<const Listing>(list), generation);
}

void LocalDirectory::Run() {
    uint64_t current = 0;
    for (;;) {
        std::unique_lock lock(mutex_);
        wake_.wait(lock, [&] { return closing_ || current != generation_; });
        if (closing_) return;
        current = generation_;
        auto path = request_;
        lock.unlock();
        if (path.empty()) continue;
        if (path == kComputerPath) BrowseComputer(current);
        else if (path == kRecycleBinPath) BrowseRecycleBin(current);
        else {
            if (path.rfind(L"~/", 0) == 0) path = platform::ExpandUserPath(path);
            if (!platform::IsAbsolutePath(path)) {
                std::error_code ec;
                auto abs = std::filesystem::absolute(std::filesystem::path(platform::PathBytes(path)), ec);
                if (!ec) path = platform::PathFromBytes(abs.string());
            }
            Browse(platform::NormalizePath(path), current);
        }
    }
}

void LocalDirectory::BrowseComputer(uint64_t generation) {
    Listing list;
    list.path = kComputerPath;
    std::ifstream mounts("/proc/mounts");
    std::string line;
    std::unordered_set<std::string> seen;
    std::vector<std::pair<std::wstring, DriveInfo>> entries;
    while (std::getline(mounts, line)) {
        std::istringstream stream(line);
        std::string device, rawMount, fstype;
        if (!(stream >> device >> rawMount >> fstype)) continue;
        static const std::unordered_set<std::string> pseudo{
            "proc", "sysfs", "devtmpfs", "devpts", "tmpfs", "cgroup", "cgroup2", "pstore", "autofs",
            "mqueue", "hugetlbfs", "debugfs", "securityfs", "tracefs", "configfs", "fusectl", "bpf",
            "ramfs", "efivarfs", "rpc_pipefs", "nfsd", "overlay", "squashfs", "nsfs", "binfmt_misc"};
        if (pseudo.contains(fstype)) continue;
        if (fstype.rfind("fuse.", 0) == 0 || fstype.rfind("fuse", 0) == 0) continue;
        if (rawMount.rfind("/proc", 0) == 0 || rawMount.rfind("/sys", 0) == 0 ||
            rawMount.rfind("/dev", 0) == 0 || rawMount.rfind("/run", 0) == 0) continue;
        // Decode octal escapes used in /proc/mounts.
        std::string mount;
        for (size_t i = 0; i < rawMount.size(); ++i) {
            if (rawMount[i] == '\\' && i + 3 < rawMount.size()) {
                mount.push_back(static_cast<char>((rawMount[i + 1] - '0') * 64 +
                                                  (rawMount[i + 2] - '0') * 8 + (rawMount[i + 3] - '0')));
                i += 3;
            } else mount.push_back(rawMount[i]);
        }
        if (!seen.insert(mount).second) continue;
        struct statvfs vfs{};
        uint64_t freeBytes = 0, total = 0;
        if (::statvfs(mount.c_str(), &vfs) == 0) {
            freeBytes = static_cast<uint64_t>(vfs.f_bavail) * vfs.f_frsize;
            total = static_cast<uint64_t>(vfs.f_blocks) * vfs.f_frsize;
        }
        DriveInfo info;
        if (fstype == "ext4" || fstype == "xfs" || fstype == "btrfs" || fstype == "f2fs" || fstype == "vfat" || fstype == "exfat" || fstype == "ntfs3")
            info.type = L"本地磁盘";
        else if (fstype == "nfs" || fstype == "nfs4" || fstype == "cifs" || fstype == "smb3" || fstype == "sshfs")
            info.type = L"网络驱动器";
        else info.type = L"驱动器";
        info.type += L" · " + platform::FromUtf8(fstype);
        info.freeBytes = freeBytes;
        const std::wstring mountWide = platform::FromUtf8(mount);
        info.title = mount == "/" ? L"根目录 (/)"
                                  : platform::LeafPath(mountWide) + L" (" + mountWide + L")";
        entries.emplace_back(mountWide, std::move(info));
        list.drives.emplace(mountWide, std::move(entries.back().second));
        entries.back().second = {};
        list.rows.push_back(std::make_shared<Entry>(mountWide, total ? total : 1, true, 0, FILE_ATTRIBUTE_DIRECTORY));
    }
    if (list.rows.empty()) {
        DriveInfo info;
        info.type = L"本地磁盘";
        info.title = L"根目录 (/)";
        list.drives.emplace(L"/", info);
        list.rows.push_back(std::make_shared<Entry>(L"/", 1, true, 0, FILE_ATTRIBUTE_DIRECTORY));
    }
    if (generation != generation_) return;
    list.SortBatch(0);
    list.complete = true;
    Publish(std::make_shared<Listing>(std::move(list)), generation);
}

void LocalDirectory::BrowseRecycleBin(uint64_t generation) {
    Listing list;
    list.path = kRecycleBinPath;
    const std::wstring base = platform::TrashDir();
    const std::wstring filesDir = base + L"/files";
    const std::wstring infoDir = base + L"/info";
    DIR* dir = ::opendir(platform::PathBytes(filesDir).c_str());
    size_t sorted = 0;
    if (!dir) {
        // 尚未使用过回收站：返回空目录而非错误。
        list.complete = true;
        list.SortBatch(sorted);
        Publish(std::make_shared<Listing>(std::move(list)), generation);
        return;
    }
    while (const dirent* ent = ::readdir(dir)) {
        if (generation != generation_) { ::closedir(dir); return; }
        const std::string rawName = ent->d_name;
        if (rawName == "." || rawName == "..") continue;
        const std::wstring name = platform::FromUtf8(rawName);
        const std::wstring contentPath = filesDir + L"/" + name;
        const std::wstring infoPath = infoDir + L"/" + name + L".trashinfo";
        const TrashMeta meta = ReadTrashInfo(infoPath);
        struct stat st{};
        if (::lstat(platform::PathBytes(contentPath).c_str(), &st) != 0) continue;
        bool valid = meta.valid;
        std::wstring original = meta.original;
        if (!valid) {
            // .trashinfo 中 Path 可能指向目录内，或文件名大小写不同；按 base name 匹配。
            DIR* info = ::opendir(platform::PathBytes(infoDir).c_str());
            if (info) {
                while (const dirent* ie = ::readdir(info)) {
                    const std::string in = ie->d_name;
                    if (in.size() <= 10 || in.rfind(".trashinfo") != in.size() - 10) continue;
                    if (in.substr(0, in.size() - 10) != rawName) continue;
                    const TrashMeta candidate = ReadTrashInfo(infoDir + L"/" + platform::FromUtf8(in));
                    if (candidate.valid) { valid = true; original = candidate.original; break; }
                }
                ::closedir(info);
            }
        }
        if (!valid) {
            ++list.unreadableRecycled;
            continue;
        }
        const uint32_t index = static_cast<uint32_t>(list.recycled.size());
        const std::wstring originalName = platform::LeafPath(original);
        const std::wstring folder = platform::ParentPath(original);
        const std::wstring id = contentPath + L"\n" + std::to_wstring(meta.deleted) + L"\n" + original;
        list.recycled.push_back(std::make_shared<RecycleInfo>(platform::ToUtf8(id), folder, contentPath, false));
        uint32_t flags = 0;
        if (S_ISDIR(st.st_mode)) flags |= FILE_ATTRIBUTE_DIRECTORY;
        if (S_ISLNK(st.st_mode)) flags |= FILE_ATTRIBUTE_REPARSE_POINT;
        list.rows.push_back(std::make_shared<Entry>(originalName.empty() ? name : originalName,
            static_cast<uint64_t>(st.st_size), S_ISDIR(st.st_mode), meta.deleted, flags, index));
    }
    ::closedir(dir);
    if (generation != generation_) return;
    list.SortBatch(sorted);
    list.complete = true;
    if (list.unreadableRecycled)
        list.detail = std::to_wstring(list.unreadableRecycled) +
                      L" 个回收站项目无法读取，暂不能清空，请按 F5 重试。";
    Publish(std::make_shared<Listing>(std::move(list)), generation);
}

void LocalDirectory::Browse(const std::wstring& path, uint64_t generation) {
    while (generation == generation_) {
        Listing list;
        list.path = path;
        const std::string bytes = platform::PathBytes(path);
        int watchFd = ::inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        int watch = -1;
        if (watchFd >= 0) {
            watch = ::inotify_add_watch(watchFd, bytes.c_str(), kWatchMask);
            if (watch < 0) { ::close(watchFd); watchFd = -1; }
            else list.watching = true;
        }
        DIR* dir = ::opendir(bytes.c_str());
        if (!dir) {
            list.error = ErrnoToError(errno);
            list.watching = false;
            // Failed listings are final snapshots, matching the Windows provider;
            // without complete=true the UI stays on the "正在读取…" placeholder.
            list.complete = true;
        } else {
            size_t sorted = 0;
            Clock::time_point next;
            while (const dirent* ent = ::readdir(dir)) {
                if (generation != generation_) { ::closedir(dir); if (watchFd >= 0) ::close(watchFd); return; }
                const std::wstring name = platform::FromUtf8(ent->d_name);
                if (name == L"." || name == L"..") continue;
                if (auto row = MakeRow(path, name)) {
                    list.rows.push_back(std::move(row));
                    if (list.rows.size() == 1) next = Clock::now() + 16ms;
                    if (Clock::now() >= next) {
                        PublishBatch(list, sorted, generation);
                        if (generation != generation_) { ::closedir(dir); if (watchFd >= 0) ::close(watchFd); return; }
                        next = Clock::now() + 16ms;
                    }
                }
            }
            ::closedir(dir);
            list.SortBatch(sorted);
            list.complete = true;
        }
        if (generation != generation_) { if (watchFd >= 0) ::close(watchFd); return; }
        if (list.error) list.watching = false;
        Snapshot latest = std::make_shared<Listing>(std::move(list));
        Publish(latest, generation);
        if (!latest->watching || watchFd < 0) {
            if (watchFd >= 0) ::close(watchFd);
            return;
        }
        while (generation == generation_) {
            pollfd pfd{watchFd, POLLIN, 0};
            const int ready = ::poll(&pfd, 1, 40);
            // Check whether the directory was replaced or removed.
            if (generation != generation_) break;
            if (ready <= 0) {
                if (ready < 0 && errno != EINTR) break;
                // Detect directory removal when polling times out.
                struct stat st{};
                if (::stat(bytes.c_str(), &st) != 0) {
                    auto stopped = std::make_shared<Listing>(*latest);
                    stopped->error = ErrnoToError(errno);
                    stopped->watching = false;
                    Publish(std::move(stopped), generation);
                    break;
                }
                continue;
            }
            bool rebuilt = false;
            std::unordered_set<std::wstring> changed;
            auto relist = [&] {
                DIR* reread = ::opendir(bytes.c_str());
                if (!reread) return;
                Listing fresh;
                fresh.path = path;
                fresh.watching = true;
                size_t sortedFresh = 0;
                while (const dirent* ent = ::readdir(reread)) {
                    const std::wstring name = platform::FromUtf8(ent->d_name);
                    if (name == L"." || name == L"..") continue;
                    if (auto row = MakeRow(path, name)) fresh.rows.push_back(std::move(row));
                }
                ::closedir(reread);
                // Re-arm the watch: the directory inode may have been replaced.
                ::inotify_add_watch(watchFd, bytes.c_str(), kWatchMask);
                fresh.SortBatch(sortedFresh);
                fresh.complete = true;
                latest = std::make_shared<Listing>(std::move(fresh));
                Publish(latest, generation);
            };
            alignas(inotify_event) char buffer[8192];
            for (;;) {
                const ssize_t n = ::read(watchFd, buffer, sizeof(buffer));
                if (n <= 0) break;
                size_t offset = 0;
                while (offset + sizeof(inotify_event) <= static_cast<size_t>(n)) {
                    const auto* event = reinterpret_cast<const inotify_event*>(buffer + offset);
                    offset += sizeof(inotify_event) + event->len;
                    if (event->mask & IN_Q_OVERFLOW) {
                        relist();
                        rebuilt = true;
                        break;
                    }
                    if (event->mask & (IN_DELETE_SELF | IN_MOVE_SELF | IN_IGNORED)) {
                        // Re-establish the watch on the new inode if the directory still exists.
                        struct stat st{};
                        if (::stat(bytes.c_str(), &st) != 0) {
                            rebuilt = true;
                            break;
                        }
                        relist();
                        rebuilt = true;
                        break;
                    }
                    if (event->len && event->name[0])
                        changed.insert(platform::FromUtf8(event->name));
                }
                if (rebuilt) break;
            }
            if (rebuilt) continue;
            if (changed.empty()) continue;
            auto updated = std::make_shared<Listing>(*latest);
            ApplyChanges(*updated, changed);
            latest = std::move(updated);
            Publish(latest, generation);
        }
        if (watchFd >= 0) ::close(watchFd);
        return;
    }
}

} // namespace filedeck
