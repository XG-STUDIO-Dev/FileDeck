// Copyright 2026 XGstudio
// SPDX-License-Identifier: Apache-2.0

#include "main/ShellIcons.h"

#include "linux/Compat.h"
#include "linux/Platform.h"

#include <QColor>
#include <QImage>
#include <QPainter>
#include <QPainterPath>

#include <algorithm>
#include <cwctype>
#include <fstream>
#include <sstream>
#include <string_view>
#include <sys/stat.h>
#include <unordered_set>
#include <utility>

namespace filedeck {
namespace {

constexpr size_t kMaxQueue = 512;

std::wstring LowerExt(std::wstring_view name) {
    const auto dot = name.rfind(L'.');
    if (dot == name.npos || dot + 1 >= name.size() || dot == 0) return {};
    if (name.find(L'/', dot) != name.npos) return {};
    std::wstring ext(name.substr(dot));
    for (auto& ch : ext) ch = static_cast<wchar_t>(std::towlower(ch));
    return ext;
}

bool HasOwnIcon(const std::wstring& ext) {
    static const std::unordered_set<std::wstring> set{
        L".desktop", L".sh", L".appimage", L".run", L".bin"};
    return set.contains(ext);
}

bool IsMountPoint(const std::wstring& path) {
    static std::mutex mutex;
    static std::unordered_set<std::string> mounts;
    static bool loaded = false;
    std::string key = platform::ToUtf8(path);
    while (key.size() > 1 && key.back() == '/') key.pop_back();
    if (key.empty()) key = "/";
    {
        std::lock_guard lock(mutex);
        if (!loaded) {
            std::ifstream file("/proc/mounts");
            std::string line;
            while (std::getline(file, line)) {
                std::istringstream stream(line);
                std::string device, rawMount;
                if (!(stream >> device >> rawMount)) continue;
                std::string decoded;
                for (size_t i = 0; i < rawMount.size(); ++i) {
                    if (rawMount[i] == '\\' && i + 3 < rawMount.size()) {
                        decoded.push_back(static_cast<char>((rawMount[i + 1] - '0') * 64 +
                                                            (rawMount[i + 2] - '0') * 8 + (rawMount[i + 3] - '0')));
                        i += 3;
                    } else decoded.push_back(rawMount[i]);
                }
                mounts.insert(decoded);
            }
            loaded = true;
        }
        if (mounts.contains(key)) return true;
    }
    return false;
}

QColor AccentForExt(const std::wstring& ext) {
    if (ext == L".txt" || ext == L".md" || ext == L".log" || ext == L".rst") return QColor(0x4C, 0x8B, 0xF5);
    if (ext == L".pdf") return QColor(0xE0, 0x4F, 0x4F);
    if (ext == L".png" || ext == L".jpg" || ext == L".jpeg" || ext == L".gif" || ext == L".bmp" || ext == L".svg" ||
        ext == L".webp" || ext == L".ico") return QColor(0x3B, 0xA5, 0x5D);
    if (ext == L".zip" || ext == L".7z" || ext == L".rar" || ext == L".tar" || ext == L".gz" || ext == L".xz" ||
        ext == L".bz2" || ext == L".zst") return QColor(0xD9, 0x8A, 0x2B);
    if (ext == L".mp3" || ext == L".flac" || ext == L".wav" || ext == L".ogg" || ext == L".m4a" || ext == L".opus")
        return QColor(0xD0, 0x5B, 0xA8);
    if (ext == L".mp4" || ext == L".mkv" || ext == L".avi" || ext == L".mov" || ext == L".webm" || ext == L".flv")
        return QColor(0x8B, 0x5C, 0xF6);
    if (ext == L".c" || ext == L".cpp" || ext == L".h" || ext == L".hpp" || ext == L".py" || ext == L".js" ||
        ext == L".ts" || ext == L".go" || ext == L".rs" || ext == L".java" || ext == L".json" || ext == L".xml" ||
        ext == L".html" || ext == L".css" || ext == L".sh" || ext == L".yaml" || ext == L".yml" || ext == L".toml")
        return QColor(0x17, 0x8C, 0x8C);
    if (ext == L".doc" || ext == L".docx" || ext == L".odt") return QColor(0x2B, 0x6C, 0xD9);
    if (ext == L".xls" || ext == L".xlsx" || ext == L".ods" || ext == L".csv") return QColor(0x1E, 0x8E, 0x3E);
    if (ext == L".ppt" || ext == L".pptx" || ext == L".odp") return QColor(0xC9, 0x5A, 0x1F);
    if (ext == L".exe" || ext == L".desktop" || ext == L".sh" || ext == L".appimage" || ext == L".run")
        return QColor(0x6B, 0x72, 0x80);
    return QColor(0x6E, 0x86, 0xA8);
}

void PaintFolder(QPainter& p, QRectF r) {
    const qreal u = r.width() / 16.0;
    const auto base = QColor(0xD9, 0x8C, 0x1E);
    const auto light = QColor(0xF7, 0xC4, 0x5E);
    const auto front = QColor(0xFF, 0xD5, 0x78);
    p.setPen(Qt::NoPen);
    p.setBrush(base);
    p.drawRoundedRect(QRectF(r.x() + u * 1, r.y() + u * 2, u * 6, u * 3.5), u * 1, u * 1);
    p.drawRoundedRect(QRectF(r.x() + u * 1, r.y() + u * 3.5, u * 14, u * 10), u * 1.2, u * 1.2);
    p.setBrush(light);
    p.drawRoundedRect(QRectF(r.x() + u * 1.4, r.y() + u * 4.2, u * 13.2, u * 3), u * .8, u * .8);
    p.setBrush(front);
    p.drawRoundedRect(QRectF(r.x() + u * 1, r.y() + u * 6, u * 14, u * 7.5), u * 1.2, u * 1.2);
    p.setBrush(QColor(255, 255, 255, 60));
    p.drawRoundedRect(QRectF(r.x() + u * 2, r.y() + u * 6.8, u * 12, u * 1.1), u * .5, u * .5);
}

void PaintFile(QPainter& p, QRectF r, const QColor& accent, qreal u) {
    const QRectF page(r.x() + u * 2.5, r.y() + u * 1, u * 11, u * 14);
    const qreal fold = u * 3.2;
    QPainterPath body;
    body.moveTo(page.left(), page.top());
    body.lineTo(page.right() - fold, page.top());
    body.lineTo(page.right(), page.top() + fold);
    body.lineTo(page.right(), page.bottom());
    body.lineTo(page.left(), page.bottom());
    body.closeSubpath();
    p.setPen(QPen(QColor(0x90, 0x9A, 0xA8), std::max<qreal>(0.8, u * .55)));
    p.setBrush(QColor(0xFA, 0xFB, 0xFD));
    p.drawPath(body);
    // folded corner
    QPainterPath corner;
    corner.moveTo(page.right() - fold, page.top());
    corner.lineTo(page.right() - fold, page.top() + fold);
    corner.lineTo(page.right(), page.top() + fold);
    corner.closeSubpath();
    p.setBrush(QColor(0xDC, 0xE2, 0xEC));
    p.drawPath(corner);
    // colored band
    p.setPen(Qt::NoPen);
    p.setBrush(accent);
    p.drawRoundedRect(QRectF(page.left() + u * 1.3, page.top() + u * 6.3, u * 7.2, u * 1.7), u * .8, u * .8);
    p.setBrush(QColor(0xC2, 0xCC, 0xD8));
    p.drawRoundedRect(QRectF(page.left() + u * 1.4, page.top() + u * 9.2, u * 7.8, u * 1.1), u * .5, u * .5);
    p.drawRoundedRect(QRectF(page.left() + u * 1.4, page.top() + u * 11.2, u * 5.6, u * 1.1), u * .5, u * .5);
}

void PaintDrive(QPainter& p, QRectF r) {
    const qreal u = r.width() / 16.0;
    p.setPen(Qt::NoPen);
    p.setBrush(QColor(0x46, 0x50, 0x5E));
    p.drawRoundedRect(QRectF(r.x() + u * 1.2, r.y() + u * 4.2, u * 13.6, u * 8.4), u * 1.8, u * 1.8);
    p.setBrush(QColor(0x6B, 0x78, 0x8B));
    p.drawRoundedRect(QRectF(r.x() + u * 1.2, r.y() + u * 4.2, u * 13.6, u * 3.2), u * 1.8, u * 1.8);
    p.setBrush(QColor(0xE6, 0xED, 0xF5));
    p.drawRoundedRect(QRectF(r.x() + u * 3, r.y() + u * 9.2, u * 8.6, u * 1.1), u * .5, u * .5);
    p.setBrush(QColor(0x43, 0xD1, 0x7A));
    p.drawEllipse(QRectF(r.x() + u * 12.0, r.y() + u * 9.0, u * 1.8, u * 1.8));
}

std::shared_ptr<const ShellIconImage> MakeIcon(const ShellIconKey& key) {
    if (key.source == ShellIconKey::Source::Item) {
        struct stat check{};
        if (::lstat(platform::ToUtf8(key.name).c_str(), &check) != 0) return nullptr;
    }
    const bool mount = key.source == ShellIconKey::Source::Item && key.name.rfind(L"/", 0) == 0 && IsMountPoint(key.name);
    const int size = key.source == ShellIconKey::Source::Item ? (key.smallIcon ? 16 : 48)
                                                              : (key.smallIcon ? 16 : 32);
    enum Kind { Folder, File, Drive, Exec } kind = File;
    QColor accent = QColor(0x6E, 0x86, 0xA8);
    if (key.source == ShellIconKey::Source::Item) {
        if (mount) {
            kind = Drive;
        } else {
            struct stat st{};
            const std::string bytes = platform::ToUtf8(key.name);
            const bool isDir = ::stat(bytes.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
            if (isDir) {
                kind = Folder;
            } else {
                const std::wstring leaf = platform::LeafPath(key.name);
                const std::wstring ext = LowerExt(leaf);
                accent = AccentForExt(ext);
                if (ext == L".sh" || ext == L".run" || ext == L".appimage" || ext == L".bin") kind = Exec;
            }
        }
    } else if (key.source == ShellIconKey::Source::FolderType) {
        kind = Folder;
    } else {
        const std::wstring ext = key.name;
        accent = AccentForExt(ext);
        if (ext == L".sh" || ext == L".run" || ext == L".appimage" || ext == L".bin") kind = Exec;
    }
    QImage image(size, size, QImage::Format_ARGB32_Premultiplied);
    image.fill(Qt::transparent);
    {
        QPainter painter(&image);
        painter.setRenderHint(QPainter::Antialiasing, true);
        const QRectF r(0.5, 0.5, size - 1.0, size - 1.0);
        const qreal u = size / 16.0;
        if (kind == Folder) PaintFolder(painter, r);
        else if (kind == Drive) PaintDrive(painter, r);
        else if (kind == Exec) {
            PaintFile(painter, r, QColor(0x6B, 0x72, 0x80), u);
            // small play/gear mark
            painter.setPen(Qt::NoPen);
            painter.setBrush(QColor(0xFF, 0xFF, 0xFF));
            QPainterPath tri;
            tri.moveTo(r.x() + u * 6.2, r.y() + u * 4.6);
            tri.lineTo(r.x() + u * 9.2, r.y() + u * 6.4);
            tri.lineTo(r.x() + u * 6.2, r.y() + u * 8.2);
            tri.closeSubpath();
            painter.setBrush(QColor(0xFF, 0xD5, 0x78));
            painter.drawPath(tri);
        } else {
            PaintFile(painter, r, accent, u);
        }
    }
    auto result = std::make_shared<ShellIconImage>();
    result->width = size;
    result->height = size;
    result->bgra.resize(static_cast<size_t>(size) * size * 4);
    const uchar* bits = image.constBits();
    const size_t rowBytes = static_cast<size_t>(image.bytesPerLine());
    for (int y = 0; y < size; ++y) {
        std::memcpy(result->bgra.data() + static_cast<size_t>(y) * size * 4, bits + y * rowBytes,
                    static_cast<size_t>(size) * 4);
    }
    result->pixelHash = std::hash<std::string_view>{}(
        {reinterpret_cast<const char*>(result->bgra.data()), result->bgra.size()});
    return result;
}

} // namespace

ShellIconKey ShellIconKey::ForEntry(std::wstring_view parent, std::wstring_view name, bool directory, bool smallIcon) {
    std::wstring ext;
    if (!directory) {
        const auto dot = name.rfind(L'.');
        if (dot != name.npos && dot + 1 < name.size() && name.find(L'/', dot) == name.npos) {
            ext = name.substr(dot);
            for (auto& ch : ext) ch = static_cast<wchar_t>(std::towlower(ch));
        }
    }
    if (!parent.empty() && (directory || HasOwnIcon(ext))) {
        std::wstring path(parent);
        if (path.back() != L'/' && path.back() != L'\\') path.push_back(L'/');
        path.append(name);
        return {Source::Item, std::move(path), false};
    }
    return {directory ? Source::FolderType : Source::FileType, std::move(ext), smallIcon};
}

ShellIcons::ShellIcons(std::function<void()> notify, size_t capacity)
    : notify_(std::move(notify)), capacity_(capacity ? capacity : 1), worker_([this] { Run(); }) {}

ShellIcons::~ShellIcons() {
    {
        std::lock_guard lock(mutex_);
        stopping_ = true;
    }
    wake_.notify_all();
    if (worker_.joinable()) worker_.join();
}

std::shared_ptr<const ShellIconImage> ShellIcons::Get(const ShellIconKey& key) {
    std::lock_guard lock(mutex_);
    if (const auto it = cache_.find(key); it != cache_.end()) {
        order_.splice(order_.begin(), order_, it->second.order);
        return it->second.image;
    }
    if (pending_.contains(key)) return nullptr;
    if (queue_.size() >= kMaxQueue) {
        for (const auto& queued : queue_) pending_.erase(queued);
        queue_.clear();
    }
    pending_.insert(key);
    queue_.push_back(key);
    wake_.notify_one();
    return nullptr;
}

void ShellIcons::StoreLocked(const ShellIconKey& key, std::shared_ptr<const ShellIconImage> image) {
    order_.push_front(key);
    cache_[key] = Entry{std::move(image), order_.begin()};
    while (cache_.size() > capacity_) {
        cache_.erase(order_.back());
        order_.pop_back();
    }
}

void ShellIcons::Run() {
    for (;;) {
        ShellIconKey key;
        {
            std::unique_lock lock(mutex_);
            wake_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
            if (stopping_) break;
            key = std::move(queue_.front());
            queue_.pop_front();
        }
        auto image = MakeIcon(key);
        {
            std::lock_guard lock(mutex_);
            pending_.erase(key);
            if (stopping_) break;
            StoreLocked(key, std::move(image));
        }
        if (notify_) notify_();
    }
}

} // namespace filedeck
