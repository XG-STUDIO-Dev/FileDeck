#include "main/RemoteClient.h"
#include "main/GitHubClone.h"
#include "main/GitHubPath.h"
#include "linux/Platform.h"
#include <QApplication>
#include <atomic>
#include <chrono>
#include <optional>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <unistd.h>

using namespace filedeck;
using namespace std::chrono_literals;
static int failures = 0;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); ++failures; } } while (0)

int main(int argc, char** argv) {
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication app(argc, argv);
    std::string sidecar;
    if (const char* env = std::getenv("FILEDECK_SIDECAR"); env && *env) sidecar = env;
    {
        char buffer[4096];
        const ssize_t n = ::readlink("/proc/self/exe", buffer, sizeof(buffer) - 1);
        if (n > 0) {
            buffer[n] = '\0';
            sidecar = (std::filesystem::path(buffer).parent_path() / "filedeck-sidecar").string();
        }
    }
    qputenv("FILEDECK_SIDECAR", sidecar.c_str());
    std::error_code tempEc;
    auto tempBase = std::filesystem::temp_directory_path(tempEc);
    if (tempEc) tempBase = "/tmp";
    std::string tmpl = (tempBase / "filedeck-net-smoke-XXXXXX").string();
    char* made = ::mkdtemp(tmpl.data());
    if (!made) return 1;
    const std::string root = made;
    const std::wstring wroot = platform::FromUtf8(root);

    RemoteClient client([] {});
    CHECK(client.WaitReady(15000));
    if (!client.WaitReady(15000)) {
        std::fprintf(stderr, "sidecar not ready: %s\n", platform::ToUtf8(client.LastError()).c_str());
        return 1;
    }
    // GitHub listing through the Go sidecar.
    const std::wstring dirPath = MakeGitHubPath(L"XG-STUDIO-Dev", L"FileDeck", L"main", L"");
    const uint64_t ticket = client.GitHubList(dirPath);
    CHECK(ticket > 0);
    RemoteListResult listing;
    bool gotListing = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (std::chrono::steady_clock::now() < deadline && !gotListing) {
        for (const auto& r : client.TakeListings()) {
            if (r.ticket == ticket) { listing = r; gotListing = true; }
        }
        if (!gotListing) std::this_thread::sleep_for(20ms);
    }
    CHECK(gotListing);
    if (gotListing) {
        std::fprintf(stderr, "github list: error='%s' rows=%zu complete=%d detail='%s'\n",
                     platform::ToUtf8(listing.error).c_str(), listing.rows.size(), (int)listing.complete,
                     platform::ToUtf8(listing.detail).c_str());
        CHECK(listing.error.empty() && listing.complete && !listing.rows.empty());
        bool foundReadme = false, foundSrcDir = false;
        for (const auto& row : listing.rows) {
            if (row->name == L"README.md" && !row->directory) foundReadme = true;
            if (row->name == L"src" && row->directory) foundSrcDir = true;
        }
        CHECK(foundReadme && foundSrcDir);
    }
    // GitHub file download through the sidecar.
    const std::wstring filePath = MakeGitHubPath(L"XG-STUDIO-Dev", L"FileDeck", L"main", L"README.md");
    const uint64_t download = client.GitHubDownload(filePath, wroot);
    CHECK(download > 0);
    GitHubDownloadResult dl;
    bool gotDownload = false;
    const auto deadline2 = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (std::chrono::steady_clock::now() < deadline2 && !gotDownload) {
        for (const auto& r : client.TakeGitHubDownloads()) {
            if (r.ticket == download) { dl = r; gotDownload = true; }
        }
        if (!gotDownload) std::this_thread::sleep_for(20ms);
    }
    CHECK(gotDownload);
    if (gotDownload) {
        std::fprintf(stderr, "github download: error='%s' complete=%d dest='%s'\n",
                     platform::ToUtf8(dl.error).c_str(), (int)dl.complete, platform::ToUtf8(dl.destination).c_str());
        CHECK(dl.error.empty() && dl.complete);
        std::ifstream f(root + "/README.md", std::ios::binary);
        std::string content((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        CHECK(!content.empty());
        CHECK(!std::filesystem::exists(root + "/.filedeck-" + std::to_string(::getpid()) + "-" + std::to_string(download) + ".part"));
    }
    // Listing for a connection that does not exist reports an error from the sidecar.
    const uint64_t bad = client.List(999, L".", L"sftp://999/.");
    CHECK(bad > 0);
    RemoteListResult badResult;
    bool gotBad = false;
    const auto deadline3 = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < deadline3 && !gotBad) {
        for (const auto& r : client.TakeListings()) if (r.ticket == bad) { badResult = r; gotBad = true; }
        if (!gotBad) std::this_thread::sleep_for(20ms);
    }
    CHECK(gotBad && !badResult.error.empty());
    if (gotBad) std::fprintf(stderr, "bad-list error: %s\n", platform::ToUtf8(badResult.error).c_str());
    // Download to a missing directory fails cleanly.
    const uint64_t missing = client.GitHubDownload(filePath, wroot + L"/does-not-exist");
    GitHubDownloadResult missingResult;
    bool gotMissing = false;
    const auto deadline4 = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    while (std::chrono::steady_clock::now() < deadline4 && !gotMissing) {
        for (const auto& r : client.TakeGitHubDownloads()) if (r.ticket == missing) { missingResult = r; gotMissing = true; }
        if (!gotMissing) std::this_thread::sleep_for(20ms);
    }
    CHECK(gotMissing && !missingResult.error.empty() && !missingResult.complete);

    // End-to-end HTTPS clone through CloneTask + libgit2.
    {
        CloneTask task;
        std::atomic<int> cloneNotify{0};
                task.Start(CloneRequest{L"XG-STUDIO-Dev/FileDeck", wroot + L"/clones", true}, [&] { ++cloneNotify; });
        std::optional<CloneUpdate> finalUpdate;
        const auto deadline5 = std::chrono::steady_clock::now() + std::chrono::seconds(120);
        int updates = 0;
        while (std::chrono::steady_clock::now() < deadline5) {
            if (auto u = task.Take()) {
                ++updates;
                if (u->finished) { finalUpdate = std::move(u); break; }
            }
            std::this_thread::sleep_for(20ms);
        }
        CHECK(finalUpdate.has_value());
        if (finalUpdate) {
            std::fprintf(stderr, "github clone: msg='%s' path='%s' percent=%d\n",
                         platform::ToUtf8(finalUpdate->message).c_str(), platform::ToUtf8(finalUpdate->path).c_str(),
                         finalUpdate->percent);
            CHECK(finalUpdate->finished && finalUpdate->path == wroot + L"/clones/FileDeck");
            CHECK(std::filesystem::exists(root + "/clones/FileDeck/README.md"));
            CHECK(std::filesystem::exists(root + "/clones/FileDeck/.git"));
            CHECK(std::filesystem::exists(root + "/clones/FileDeck/src/main/Main.cpp"));
            CHECK(finalUpdate->message.find(L"克隆完成") != std::wstring::npos);
            CHECK(updates >= 2 && cloneNotify.load() > 0);
        }
    }

    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::printf(failures == 0 ? "NET TESTS PASSED\n" : "%d NET TESTS FAILED\n", failures);
    return failures == 0 ? 0 : 1;
}
