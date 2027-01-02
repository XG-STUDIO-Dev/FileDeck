#include "main/Diagnostics.h"
#include "main/FileDrag.h"
#include "main/FileOperations.h"
#include "main/GitHubPath.h"
#include "main/GitHubClone.h"
#include "main/LocalDirectory.h"
#include "main/RemoteClient.h"
#include "main/ShellIcons.h"
#include "main/ShellMenu.h"
#include "main/TerminalProcess.h"
#include "linux/Platform.h"
#include "linux/Xgfs.h"
#include <xgui/Platform.h>

#include <QApplication>
#include <QClipboard>
#include <QMimeData>
#include <QUrl>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <thread>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <csignal>

using namespace std::chrono_literals;
using namespace filedeck;

static int failures = 0;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); ++failures; } } while(0)

static std::wstring W(const std::string& s) { return platform::FromUtf8(s); }
static std::string U(const std::wstring& s) { return platform::ToUtf8(s); }

static std::string MakeTempRoot(const char* prefix) {
    std::error_code ec;
    auto base = std::filesystem::temp_directory_path(ec);
    if (ec) base = "/tmp";
    std::string templ = (base / prefix).string() + "-XXXXXX";
    std::vector<char> buffer(templ.begin(), templ.end());
    buffer.push_back('\0');
    char* made = ::mkdtemp(buffer.data());
    return made ? std::string(made) : std::string();
}

static std::string SidecarPath() {
    if (const char* env = std::getenv("FILEDECK_SIDECAR"); env && *env) return env;
    char buffer[4096];
    const ssize_t n = ::readlink("/proc/self/exe", buffer, sizeof(buffer) - 1);
    if (n <= 0) return "filedeck-sidecar";
    buffer[n] = '\0';
    return (std::filesystem::path(buffer).parent_path() / "filedeck-sidecar").string();
}

static bool WaitUntil(std::function<bool()> fn, int ms = 5000) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < end) {
        if (fn()) return true;
        std::this_thread::sleep_for(10ms);
    }
    return fn();
}

int main(int argc, char** argv) {
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication app(argc, argv);

    const std::string root = MakeTempRoot("filedeck-smoke");
    CHECK(!root.empty());
    if (root.empty()) return 1;
    const std::wstring wroot = W(root);
    const auto join = [](const std::wstring& a, const std::wstring& b) { return platform::JoinPath(a, b); };
    // Keep trash and config strictly inside the temporary root.
    const std::string xdgRoot = root + "-xdg";
    ::setenv("XDG_DATA_HOME", (xdgRoot + "/data").c_str(), 1);
    ::setenv("XDG_CONFIG_HOME", (xdgRoot + "/config").c_str(), 1);
    std::filesystem::create_directories(xdgRoot + "/data");
    std::filesystem::create_directories(xdgRoot + "/config");

    CHECK(InstallDiagnostics(join(wroot, L"dumps")));

    // ---- LocalDirectory ----
    {
        std::mutex m;
        std::condition_variable cv;
        LocalDirectory provider([&] { cv.notify_all(); });
        auto wait = [&](std::function<bool(const Listing&)> match) -> Snapshot {
            Snapshot found;
            const auto end = std::chrono::steady_clock::now() + 5s;
            while (std::chrono::steady_clock::now() < end && !found) {
                {
                    std::unique_lock lock(m);
                    cv.wait_for(lock, 50ms);
                }
                if (auto s = provider.Take()) {
                    if (s->path != kComputerPath && s->path != kRecycleBinPath && !s->error) CHECK(s->sortedByName);
                    if (match(*s)) found = s;
                }
            }
            return found;
        };
        CHECK(xgfs::EnsureDir(join(wroot, L"sub")));
        auto findRow = [](const Listing& l, const std::wstring& name) -> Row {
            for (const auto& row : l.rows) if (row->name == name) return row;
            return {};
        };
        provider.Open(wroot);
        auto s = wait([&](const Listing& l) { return l.path == wroot && l.complete && l.watching && l.rows.size() == 2 && findRow(l, L"dumps") && findRow(l, L"sub"); });
        CHECK(s != nullptr);
        CHECK(xgfs::WriteFile(join(wroot, L"a.txt"), "hello"));
        s = wait([&](const Listing& l) { auto r = findRow(l, L"a.txt"); return l.complete && l.rows.size() == 3 && r && r->size == 5; });
        CHECK(s != nullptr);
        CHECK(xgfs::WriteFile(join(wroot, L".hidden"), "x"));
        s = wait([&](const Listing& l) { auto r = findRow(l, L".hidden"); return l.complete && l.rows.size() == 4 && r && (r->attributes & FILE_ATTRIBUTE_HIDDEN); });
        CHECK(s != nullptr);
        CHECK(xgfs::Remove(join(wroot, L".hidden"), false));
        s = wait([&](const Listing& l) { return l.complete && l.rows.size() == 3; });
        CHECK(s != nullptr);
        // Failed listings must be final snapshots so the UI shows an error instead of "正在读取…".
        provider.Open(join(wroot, L"missing-dir"));
        s = wait([&](const Listing& l) {
            return l.path == join(wroot, L"missing-dir") && l.complete && l.error == ERROR_FILE_NOT_FOUND && !l.watching;
        });
        CHECK(s != nullptr);
        {
            const auto locked = join(wroot, L"locked");
            CHECK(xgfs::EnsureDir(locked));
            CHECK(::chmod(platform::PathBytes(locked).c_str(), 0) == 0);
            provider.Open(locked);
            s = wait([&](const Listing& l) {
                return l.path == locked && l.complete && l.error == ERROR_ACCESS_DENIED && !l.watching;
            });
            CHECK(s != nullptr);
            ::chmod(platform::PathBytes(locked).c_str(), 0755);
        }
        provider.Open(kComputerPath);
        auto c = wait([](const Listing& l) { return l.path == kComputerPath && l.complete && !l.rows.empty(); });
        CHECK(c && !c->drives.empty());
        if (c) {
            bool foundRoot = false;
            for (const auto& row : c->rows) {
                CHECK(row->directory && c->drives.contains(row->name));
                if (row->name == L"/") foundRoot = true;
            }
            CHECK(foundRoot);
        }
        provider.Open(kRecycleBinPath);
        auto rb = wait([](const Listing& l) { return l.path == kRecycleBinPath && l.complete; });
        CHECK(rb != nullptr);
    }

    // ---- FileOperations ----
    {
        std::mutex m;
        std::condition_variable cv;
        bool done = false;
        FileOperationQueue queue([&] {
            { std::lock_guard lock(m); done = true; }
            cv.notify_all();
        });
        auto run = [&](FileOperationRequest req) -> FileOperationResult {
            { std::lock_guard lock(m); done = false; }
            req.origin = 77;
            queue.Enqueue(std::move(req));
            std::unique_lock lock(m);
            CHECK(cv.wait_for(lock, 5s, [&] { return done; }));
            auto results = queue.Take();
            CHECK(results.size() == 1);
            if (results.empty()) return {};
            auto r = std::move(results.front());
            CHECK(r.request.origin == 77);
            return r;
        };
        const auto opsDir = join(wroot, L"ops");
        CHECK(xgfs::EnsureDir(opsDir));
        CHECK(IsValidFileName(L"a.txt") && !IsValidFileName(L"a/b") && !IsValidFileName(L"..") && !IsValidFileName(L""));
        auto r = run({FileOperationKind::NewFolder, opsDir});
        CHECK(r.error.empty() && r.request.newName == L"新建文件夹");
        CHECK(xgfs::IsDir(join(opsDir, L"新建文件夹")));
        auto r2 = run({FileOperationKind::NewFolder, opsDir});
        CHECK(r2.error.empty() && r2.request.newName == L"新建文件夹 (2)");
        r = run({FileOperationKind::Rename, opsDir, {L"新建文件夹 (2)"}, L"改名"});
        CHECK(r.error.empty() && xgfs::IsDir(join(opsDir, L"改名")));
        CHECK(xgfs::WriteFile(join(opsDir, L"src.txt"), "payload"));
        const auto dst = join(opsDir, L"dst");
        CHECK(xgfs::EnsureDir(dst));
        r = run({FileOperationKind::Copy, dst, {}, {}, {join(opsDir, L"src.txt")}});
        CHECK(r.error.empty() && r.completed == 1);
        std::string data;
        CHECK(xgfs::ReadFile(join(dst, L"src.txt"), data) && data == "payload");
        r = run({FileOperationKind::Copy, dst, {}, {}, {join(opsDir, L"src.txt")}});
        CHECK(r.error.empty() && xgfs::Exists(join(dst, L"src (2).txt")));
        r = run({FileOperationKind::Move, dst, {}, {}, {join(opsDir, L"src.txt")}});
        CHECK(r.error.empty() && !xgfs::Exists(join(opsDir, L"src.txt")) && xgfs::Exists(join(dst, L"src (3).txt")));
        CHECK(ValidTransfer({join(dst, L"src.txt")}, join(opsDir, L"sub2")));
        CHECK(!ValidTransfer({join(dst, L"src.txt")}, join(dst, L"src.txt")));
        CHECK(!ValidTransfer({dst}, dst + L"/inner"));

        // Recycle
        r = run({FileOperationKind::Recycle, opsDir, {L"改名"}});
        CHECK(r.error.empty() && !xgfs::Exists(join(opsDir, L"改名")));
        std::mutex lm; std::condition_variable lcv;
        LocalDirectory provider([&] { lcv.notify_all(); });
        provider.Open(kRecycleBinPath);
        Snapshot rb;
        for (int i = 0; i < 200 && !rb; ++i) {
            { std::unique_lock lock(lm); lcv.wait_for(lock, 50ms); }
            if (auto s = provider.Take()) {
                if (s->path == kRecycleBinPath && s->complete) rb = s;
            }
        }
        CHECK(rb != nullptr);
        std::shared_ptr<const RecycleInfo> item;
        if (rb) {
            for (const auto& row : rb->rows) {
                if (row->name == L"改名") item = rb->recycled[row->recycleIndex];
            }
        }
        CHECK(item && item->folder == opsDir && !item->shellIdentity);
        if (item) {
            CHECK(xgfs::IsDir(item->parsingName));
            r = run({FileOperationKind::Restore, kRecycleBinPath, {}, {}, {}, 0, {}, {item}});
            CHECK(r.error.empty() && r.completed == 1 && xgfs::IsDir(join(opsDir, L"改名")) && !xgfs::Exists(item->parsingName));
            // recycle again then purge
            CHECK(xgfs::WriteFile(join(opsDir, L"trashme.txt"), "bye"));
            r = run({FileOperationKind::Recycle, opsDir, {L"trashme.txt"}});
            CHECK(r.error.empty());
            provider.Open(kRecycleBinPath);
            rb.reset();
            for (int i = 0; i < 200 && !rb; ++i) {
                { std::unique_lock lock(lm); lcv.wait_for(lock, 50ms); }
                if (auto s = provider.Take()) if (s->path == kRecycleBinPath && s->complete) rb = s;
            }
            std::shared_ptr<const RecycleInfo> trashed;
            if (rb) for (const auto& row : rb->rows) if (row->name == L"trashme.txt") trashed = rb->recycled[row->recycleIndex];
            CHECK(trashed != nullptr);
            if (trashed) {
                const auto path = trashed->parsingName;
                r = run({FileOperationKind::Purge, kRecycleBinPath, {}, {}, {}, 0, {}, {trashed}, true});
                CHECK(r.error.empty() && r.completed == 1 && !xgfs::Exists(path));
            }
        }

        // ---- Cross-filesystem (EXDEV) move and recycle fall back to copy + delete ----
        {
            struct stat tmpStat{}, homeStat{};
            const auto home = platform::HomeDir();
            const bool crossDevice = !home.empty() && ::stat(root.c_str(), &tmpStat) == 0 &&
                                     ::stat(platform::PathBytes(home).c_str(), &homeStat) == 0 &&
                                     tmpStat.st_dev != homeStat.st_dev;
            if (crossDevice) {
                const std::wstring otherRoot = join(home, L".filedeck-xdev-smoke-" + std::to_wstring(::getpid()));
                std::error_code ignored;
                std::filesystem::remove_all(std::filesystem::path(platform::PathBytes(otherRoot)), ignored);
                CHECK(xgfs::EnsureDir(otherRoot));
                const auto src = join(otherRoot, L"cross.txt");
                CHECK(xgfs::WriteFile(src, "cross-device"));
                const auto destDir = join(opsDir, L"xdev-dst");
                CHECK(xgfs::EnsureDir(destDir));
                auto r = run({FileOperationKind::Move, destDir, {}, {}, {src}});
                std::string moved;
                CHECK(r.error.empty() && r.completed == 1 && !xgfs::Exists(src) &&
                      xgfs::ReadFile(join(destDir, L"cross.txt"), moved) && moved == "cross-device");
                // Directory tree across devices too.
                const auto tree = join(otherRoot, L"tree");
                CHECK(xgfs::EnsureDir(join(tree, L"sub")));
                CHECK(xgfs::WriteFile(join(tree, L"sub/deep.txt"), "deep"));
                const auto treeDst = join(opsDir, L"xdev-tree-dst");
                CHECK(xgfs::EnsureDir(treeDst));
                r = run({FileOperationKind::Move, treeDst, {}, {}, {tree}});
                CHECK(r.error.empty() && r.completed == 1 && !xgfs::Exists(tree) &&
                      xgfs::ReadFile(join(treeDst, L"tree/sub/deep.txt"), moved) && moved == "deep");
                // Recycle from the other filesystem writes into the (tmpfs) trash via copy + delete.
                const auto trashSrc = join(otherRoot, L"trash-cross.txt");
                CHECK(xgfs::WriteFile(trashSrc, "trash-cross"));
                r = run({FileOperationKind::Recycle, otherRoot, {L"trash-cross.txt"}});
                CHECK(r.error.empty() && r.completed == 1 && !xgfs::Exists(trashSrc));
                CHECK(xgfs::ReadFile(join(platform::TrashDir(), L"files/trash-cross.txt"), moved) && moved == "trash-cross");
                CHECK(xgfs::Exists(join(platform::TrashDir(), L"info/trash-cross.txt.trashinfo")));
                std::filesystem::remove_all(std::filesystem::path(platform::PathBytes(otherRoot)), ignored);
            } else {
                std::fprintf(stderr, "SKIP cross-device tests: home and temp share a filesystem\n");
            }
        }

        // ---- Read-only destination and unreadable source produce errors, not crashes ----
        {
            const auto readonlyDir = join(opsDir, L"readonly");
            CHECK(xgfs::EnsureDir(readonlyDir));
            const auto payload = join(opsDir, L"payload.txt");
            CHECK(xgfs::WriteFile(payload, "payload"));
            CHECK(::chmod(platform::PathBytes(readonlyDir).c_str(), 0555) == 0);
            auto r = run({FileOperationKind::Copy, readonlyDir, {}, {}, {payload}});
            ::chmod(platform::PathBytes(readonlyDir).c_str(), 0755);
            // root can write into 0555 directories; only assert when the process is unprivileged.
            if (::geteuid() != 0) CHECK(!r.error.empty());
            const auto lockedDir = join(opsDir, L"locked-src");
            CHECK(xgfs::EnsureDir(lockedDir));
            const auto secret = join(lockedDir, L"secret.txt");
            CHECK(xgfs::WriteFile(secret, "secret"));
            CHECK(::chmod(platform::PathBytes(lockedDir).c_str(), 0) == 0);
            r = run({FileOperationKind::Copy, join(opsDir, L"xdev-dst"), {}, {}, {secret}});
            CHECK(::chmod(platform::PathBytes(lockedDir).c_str(), 0755) == 0);
            if (::geteuid() != 0) CHECK(!r.error.empty() && !xgfs::Exists(join(opsDir, L"xdev-dst/secret.txt")));
        }
    }

    // ---- Clipboard ----
    {
        const std::vector<std::wstring> paths{W("/tmp/a b.txt"), W("/tmp/中文.txt")};
        CHECK(SetClipboardFiles(paths, true));
        ClipboardFiles out;
        CHECK(ReadClipboardFiles(out) && out.move && out.paths == paths);
        CHECK(HasClipboardFiles());
        auto* mime = new QMimeData();
        QList<QUrl> urls;
        urls.append(QUrl::fromLocalFile(QString::fromUtf8("/tmp/ext.txt")));
        mime->setUrls(urls);
        QGuiApplication::clipboard()->setMimeData(mime);
        CHECK(ReadClipboardFiles(out) && !out.move && out.paths.size() == 1 && out.paths[0] == W("/tmp/ext.txt"));
        CHECK(SetClipboardFiles({}, true) == false);
    }

    // ---- ShellMenu ----
    {
        std::atomic<int> notified{0};
        ShellMenu menu([&] { ++notified; });
        ShellTarget target;
        target.directory = wroot;
        Row row = std::make_shared<Entry>(L"file.txt", 1, false);
        target.rows.push_back(row);
        ShellRequest req{};
        req.kind = ShellRequest::Load;
        req.session = 9;
        req.target = target;
        menu.Post(req);
        auto updates = menu.Take();
        CHECK(updates.size() == 1 && updates[0].kind == ShellUpdate::Items && updates[0].session == 9 && !updates[0].items.empty());
        CHECK(notified.load() == 1);
        UINT copyCmd = 0;
        for (const auto& item : updates[0].items) if (item.title == L"复制路径") copyCmd = item.command;
        CHECK(copyCmd != 0);
        ShellRequest choose{};
        choose.kind = ShellRequest::Choose;
        choose.session = 9;
        choose.id = copyCmd;
        menu.Post(choose);
        updates = menu.Take();
        CHECK(updates.size() == 1 && updates[0].kind == ShellUpdate::Invoked);
        CHECK(xgui::ClipboardText() == join(wroot, L"file.txt"));
        std::wstring label;
        CHECK(ShellUndo(nullptr, wroot, false, label) == E_NOTIMPL);
    }

    // ---- ShellIcons ----
    {
        const auto dir = join(wroot, L"icons");
        CHECK(xgfs::EnsureDir(dir));
        CHECK(xgfs::EnsureDir(join(dir, L"sub")));
        CHECK(xgfs::WriteFile(join(dir, L"note.txt"), "hello"));
        std::atomic<int> notified{0};
        ShellIcons icons([&] { ++notified; });
        const auto text = ShellIconKey::ForEntry(dir, L"note.txt", false, true);
        const auto other = ShellIconKey::ForEntry(L"/elsewhere", L"REPORT.TXT", false, true);
        CHECK(text.source == ShellIconKey::Source::FileType && text.name == L".txt" && text == other);
        CHECK(!icons.Get(text));
        CHECK(WaitUntil([&] { return icons.Get(text) != nullptr; }));
        auto image = icons.Get(text);
        CHECK(image && image->width == 16 && image->height == 16 && image->bgra.size() == 16*16*4);
        if (image) {
            bool premul = true;
            for (size_t i = 0; i < image->bgra.size(); i += 4)
                if (image->bgra[i] > image->bgra[i+3] || image->bgra[i+1] > image->bgra[i+3] || image->bgra[i+2] > image->bgra[i+3]) premul = false;
            CHECK(premul);
        }
        CHECK(icons.Get(other) == image);
        const auto folderKey = ShellIconKey::ForEntry(dir, L"sub", true, false);
        CHECK(folderKey.source == ShellIconKey::Source::Item);
        CHECK(!icons.Get(folderKey));
        CHECK(WaitUntil([&] { return icons.Get(folderKey) != nullptr; }));
        CHECK(icons.Get(folderKey) && icons.Get(folderKey)->width == 48);
        const auto missing = ShellIconKey::ForEntry(dir, L"missing.bin", false, false);
        icons.Get(missing);
        std::this_thread::sleep_for(100ms);
        const int before = notified.load();
        CHECK(icons.Get(missing) == nullptr);
        CHECK(notified.load() >= before);
        // invalidate by deleting? cache remains; just ensure no crash
    }

    // ---- TerminalProcess ----
    {
        std::atomic<int> notified{0};
        TerminalProcess proc([&] { ++notified; });
        const std::wstring script = W("/bin/sh -c 'printf hello; sleep 0.1'");
        CHECK(proc.StartAsync(wroot, 80, 24, script));
        std::string out;
        const auto end = std::chrono::steady_clock::now() + 5s;
        while (std::chrono::steady_clock::now() < end && !proc.Started()) std::this_thread::sleep_for(10ms);
        while (std::chrono::steady_clock::now() < end && proc.Running()) {
            out += proc.TakeOutput();
            std::this_thread::sleep_for(20ms);
        }
        out += proc.TakeOutput();
        CHECK(out.find("hello") != std::string::npos);
        CHECK(WaitUntil([&] { return !proc.Running(); }));
        CHECK(proc.ExitCode() == 0);
        CHECK(proc.Resize(100, 30) == false);
        CHECK(notified.load() > 0);

        TerminalProcess shell([&] { ++notified; });
        CHECK(shell.Start(wroot, 80, 24, W("/bin/sh")));
        CHECK(WaitUntil([&] { return shell.Started(); }));
        CHECK(shell.Running());
        shell.Write("printf $((6*7))\n");
        std::string o2;
        for (int i = 0; i < 200 && o2.find("42") == std::string::npos; ++i) {
            o2 += shell.TakeOutput();
            std::this_thread::sleep_for(20ms);
        }
        CHECK(o2.find("42") != std::string::npos);
        CHECK(shell.Resize(90, 25));
        shell.Stop();
        CHECK(!shell.Running());
    }

    // ---- RemoteClient ----
    {
        qputenv("FILEDECK_SIDECAR", SidecarPath().c_str());
        std::atomic<int> notified{0};
        {
            RemoteClient client([&] { ++notified; });
            CHECK(client.WaitReady(15000));
            if (!client.LastError().empty()) std::fprintf(stderr, "remote last error: %s\n", U(client.LastError()).c_str());
            CHECK(client.Connect(L"127.0.0.1", 1, L"tester", L"pw") > 0);
            bool failed = false;
            std::wstring error, target;
            const auto end = std::chrono::steady_clock::now() + 15s;
            while (std::chrono::steady_clock::now() < end && !failed) {
                for (const auto& event : client.TakeEvents()) {
                    if (!event.error.empty()) { failed = true; error = event.error; target = event.target; }
                }
                if (!failed) std::this_thread::sleep_for(20ms);
            }
            CHECK(failed && target == L"tester@127.0.0.1:1" && !error.empty());
            CHECK(client.Connections().empty());
            CHECK(notified.load() > 0);
        }
    }

    // ---- GitHub path helpers ----
    {
        GitHubLocation loc;
        CHECK(ParseGitHubPath(MakeGitHubPath(L"owner", L"repo", L"feature/x", L"dir/中文 名.txt"), loc));
        CHECK(loc.owner == L"owner" && loc.repo == L"repo" && loc.ref == L"feature/x" &&
              loc.path == L"dir/中文 名.txt");
        CHECK(MakeGitHubPath(L"owner", L"repo", L"feature/x", L"dir/中文 名.txt") ==
              L"github://owner/repo@feature%2Fx/dir/%E4%B8%AD%E6%96%87%20%E5%90%8D.txt");
        const auto parsed = ParseGitHubInput(L"https://github.com/XG-STUDIO-Dev/FileDeck/tree/main/src/linux?tab=1");
        CHECK(parsed && *parsed == MakeGitHubPath(L"XG-STUDIO-Dev", L"FileDeck", L"main", L"src/linux"));
        CHECK(CloneRepositoryName(L"git@github.com:XG-STUDIO-Dev/FileDeck.git") == L"XG-STUDIO-Dev/FileDeck");
        CHECK(!ParseGitHubInput(L"https://github.com/onlyowner"));
        CHECK(!ParseGitHubInput(L"https://github.com/a/b/blob"));
        CHECK(GitHubJoin(L"github://a/b", L"x%20y") == L"github://a/b/x%2520y");
        CHECK(GitHubLeaf(MakeGitHubPath(L"a", L"b", {}, L"dir/file.txt")) == L"file.txt");
        CHECK(GitHubPathParts(MakeGitHubPath(L"a", L"b", {}, L"dir/file.txt")) ==
              (std::vector<std::wstring>{L"dir", L"file.txt"}));
        CHECK(!ParseGitHubPath(L"github://a/b/..", loc));
        CHECK(!ParseGitHubPath(L"github://a/b/%2e%2e", loc));
        CHECK(DefaultCloneDirectory().ends_with(L"/FileDeck/GitHub/Clone"));
    }

    // ---- libgit2 local clone through the production clone path ----
    {
        const auto repoDir = join(wroot, L"repo");
        CHECK(xgfs::EnsureDir(repoDir));
        CHECK(platform::RunCommand(wroot, {L"git", L"init", repoDir}, 10000).code == 0);
        CHECK(xgfs::WriteFile(join(repoDir, L"hello.txt"), "cloned"));
        CHECK(platform::RunCommand(repoDir, {L"git", L"add", L"."}, 10000).code == 0);
        CHECK(platform::RunCommand(repoDir, {L"git", L"-c", L"user.email=t@example.com", L"-c", L"user.name=tester",
                                              L"commit", L"-m", L"init"}, 10000).code == 0);
        const auto cloneBase = join(wroot, L"clones");
        CHECK(xgfs::EnsureDir(cloneBase));
        CloneRequest request{L"local/sample", cloneBase, false};
        std::vector<clone_detail::Source> sources{{L"local", U(repoDir)}};
        std::vector<CloneUpdate> updates;
        std::stop_source stop;
        const auto result = clone_detail::CloneFromSources(request, sources, stop.get_token(),
                                                           [&](CloneUpdate update) { updates.push_back(std::move(update)); });
        CHECK(result.finished && result.path == join(cloneBase, L"sample"));
        std::string cloned;
        CHECK(xgfs::ReadFile(join(cloneBase, L"sample/hello.txt"), cloned) && cloned == "cloned");
        CHECK(xgfs::IsDir(join(cloneBase, L"sample/.git")));
        CHECK(updates.size() >= 2 && updates.back().percent == 100);
        // Second clone into a conflicting directory fails cleanly without touching the first.
        const auto duplicate = clone_detail::CloneFromSources(request, sources, stop.get_token(), [](CloneUpdate) {});
        CHECK(duplicate.finished && duplicate.path.empty());
        CHECK(xgfs::ReadFile(join(cloneBase, L"sample/hello.txt"), cloned) && cloned == "cloned");
        // Cancellation before starting.
        std::stop_source cancelled;
        cancelled.request_stop();
        CloneRequest cancelledRequest{L"local/cancelled", cloneBase, false};
        const auto aborted = clone_detail::CloneFromSources(cancelledRequest, sources, cancelled.get_token(), [](CloneUpdate) {});
        CHECK(aborted.finished && aborted.path.empty() && aborted.message.find(L"取消") != std::wstring::npos);
    }

    // ---- TerminalProcess: Stop must not hang on a signal-ignoring shell ----
    {
        std::atomic<int> notified{0};
        TerminalProcess stubborn([&] { ++notified; });
        CHECK(stubborn.Start(wroot, 80, 24, W("/bin/sh -c \"trap '' HUP TERM; sleep 30\"")));
        CHECK(WaitUntil([&] { return stubborn.Started() && stubborn.Running(); }));
        const auto begin = std::chrono::steady_clock::now();
        stubborn.Stop();
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - begin).count();
        CHECK(!stubborn.Running());
        CHECK(elapsed < 3000);
        if (elapsed >= 3000) std::fprintf(stderr, "stubborn stop took %lld ms\n", static_cast<long long>(elapsed));
        // Stop on an already stopped process is a no-op.
        stubborn.Stop();
        CHECK(!stubborn.Running());
    }

    // ---- Crash handler writes a dump through the production diagnostics path ----
    {
        const auto dumpDir = join(wroot, L"crash-dumps");
        const pid_t pid = ::fork();
        if (pid == 0) {
            (void)InstallDiagnostics(dumpDir);
            ::raise(SIGSEGV);
            ::_exit(3);
        }
        int status = 0;
        CHECK(pid > 0 && ::waitpid(pid, &status, 0) == pid);
        CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV);
        std::error_code ignored;
        int dumps = 0;
        bool headerOk = false;
        for (const auto& entry : std::filesystem::directory_iterator(platform::PathBytes(dumpDir), ignored)) {
            ++dumps;
            std::ifstream file(entry.path(), std::ios::binary);
            const std::string content((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
            if (content.find("FileDeck crash dump") != std::string::npos) headerOk = true;
        }
        CHECK(dumps == 1 && headerOk);
    }

    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::filesystem::remove_all(xdgRoot, ec);
    if (failures == 0) std::printf("ALL SMOKE TESTS PASSED\n");
    else std::printf("%d SMOKE TESTS FAILED\n", failures);
    return failures == 0 ? 0 : 1;
}
