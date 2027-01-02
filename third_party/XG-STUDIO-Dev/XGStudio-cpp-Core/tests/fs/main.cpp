// Copyright 2026 XGstudio
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
//
// SPDX-License-Identifier: Apache-2.0

#include <xgfs/xgfs.h>

#include "../test_util.h"

int main() {
    std::string err;
    std::wstring dir = xgt::TempDir(L"fs");
    std::wstring file = dir + L"\\a.txt";

    XGT_CHECK(xgfs::EnsureDir(dir + L"\\sub", &err));
    XGT_CHECK(xgfs::IsDir(dir + L"\\sub"));

    // atomic write then read
    std::string payload(1000, 'x');
    XGT_CHECK(xgfs::WriteFileAtomic(file, payload, &err));
    XGT_CHECK(xgfs::Exists(file) && xgfs::IsFile(file));
    XGT_CHECK(!xgfs::EnsureDir(file, &err));       // an existing file is not a directory
    uint64_t bytes = 0;
    XGT_CHECK(xgfs::Size(file, bytes) && bytes == payload.size());
    std::string back;
    XGT_CHECK(xgfs::ReadFile(file, back, &err) && back == payload);

    // no stray temp file left behind in the directory
    uint64_t dirBytes = 0;
    XGT_CHECK(xgfs::DirSize(dir, dirBytes, &err) && dirBytes == payload.size());

    // path helpers
    XGT_CHECK(xgfs::FileName(file) == L"a.txt");
    XGT_CHECK(xgfs::Stem(file) == L"a");
    XGT_CHECK(xgfs::Extension(file) == L".txt");
    XGT_CHECK(xgfs::Parent(file) == dir);
    XGT_CHECK(xgfs::Join(dir, L"b.txt") == dir + L"\\b.txt");
    XGT_CHECK(xgfs::ReplaceExtension(file, L"log") == dir + L"\\a.log");

    // overwrite writes are atomic: old content must never be visible half-written
    XGT_CHECK(xgfs::WriteFileAtomic(file, std::string("second"), &err));
    XGT_CHECK(xgfs::ReadFile(file, back, &err) && back == "second");

    // RAII lock: shared locks coexist, exclusive locks wait and time out.
    {
        xgfs::FileLock shared1;
        xgfs::FileLock shared2;
        xgfs::FileLock exclusive;
        XGT_CHECK(shared1.Acquire(file, xgfs::FileLock::Mode::Shared, 100, &err));
        XGT_CHECK(shared2.Acquire(file, xgfs::FileLock::Mode::Shared, 100, &err));
        const ULONGLONG t0 = GetTickCount64();
        XGT_CHECK(!exclusive.Acquire(file, xgfs::FileLock::Mode::Exclusive, 100, &err));
        XGT_CHECK(GetTickCount64() - t0 >= 80);
        shared1.Release();
        shared2.Release();
        XGT_CHECK(exclusive.Acquire(file, xgfs::FileLock::Mode::Exclusive, 100, &err));
        XGT_CHECK(exclusive.Valid());
    }

    // Optimistic atomic write refuses a version changed by another writer.
    {
        xgfs::FileStamp stamp;
        XGT_CHECK(xgfs::GetFileStamp(file, stamp, &err) && stamp.exists);
        XGT_CHECK(xgfs::WriteFile(file, std::string("external"), &err));
        XGT_CHECK(!xgfs::WriteFileAtomicIfUnchanged(file, std::string("new"), stamp, &err));
        XGT_CHECK(err == "file changed externally");
        XGT_CHECK(xgfs::ReadFile(file, back, &err) && back == "external");

        const std::wstring absent = dir + L"\\absent.txt";
        xgfs::FileStamp missing;
        XGT_CHECK(xgfs::GetFileStamp(absent, missing, &err) && !missing.exists);
        XGT_CHECK(xgfs::WriteFileAtomicIfUnchanged(absent, std::string("created"), missing, &err));
        XGT_CHECK(xgfs::GetFileStamp(absent, stamp, &err) && stamp.exists);
        XGT_CHECK(!xgfs::WriteFileAtomicIfUnchanged(absent, std::string("stale"), missing, &err));
    }

    // Stale atomic-write artifacts are cleaned on the next write attempt.
    {
        const std::wstring stale = file + L".xgt-tmp-stale";
        XGT_CHECK(xgfs::WriteFile(stale, std::string("stale"), &err));
        int64_t now = 0;
        XGT_CHECK(xgfs::ModifiedTime(stale, now));
        XGT_CHECK(xgfs::SetModifiedTime(stale, now - 2ll * 24 * 60 * 60 * 1000));
        XGT_CHECK(xgfs::WriteFileAtomic(file, std::string("recovered"), &err));
        XGT_CHECK(!xgfs::Exists(stale));
        XGT_CHECK(xgfs::ReadFile(file, back, &err) && back == "recovered");
    }

    // Reparse points are deleted as links; recursive removal never follows them.
    {
        const std::wstring real = dir + L"\\real";
        const std::wstring link = dir + L"\\link";
        XGT_CHECK(xgfs::EnsureDir(real, &err));
        XGT_CHECK(xgfs::WriteFile(real + L"\\keep.txt", std::string("keep"), &err));
        if (CreateSymbolicLinkW(link.c_str(), real.c_str(), SYMBOLIC_LINK_FLAG_DIRECTORY)) {
            XGT_CHECK(xgfs::Remove(link, true, &err));
            XGT_CHECK(!xgfs::Exists(link));
            XGT_CHECK(xgfs::Exists(real + L"\\keep.txt"));
        }
    }

    // move / copy
    std::wstring copyPath = dir + L"\\c.txt";
    XGT_CHECK(xgfs::Copy(file, copyPath, false, &err));
    XGT_CHECK(xgfs::Exists(copyPath));

    // disk space is reportable for this drive
    uint64_t freeBytes = 0, totalBytes = 0;
    XGT_CHECK(xgfs::DiskSpace(dir, freeBytes, totalBytes, &err));
    XGT_CHECK(totalBytes > 0);

    // delete removes it
    XGT_CHECK(xgfs::Remove(file));
    XGT_CHECK(!xgfs::Exists(file));

    std::wstring roDir = dir + L"\\readonly";
    std::wstring roFile = roDir + L"\\data.bin";
    XGT_CHECK(xgfs::EnsureDir(roDir, &err));
    XGT_CHECK(xgfs::WriteFile(roFile, std::string("ro"), &err));
    XGT_CHECK(SetFileAttributesW(roFile.c_str(), FILE_ATTRIBUTE_READONLY) != FALSE);
    XGT_CHECK(xgfs::RemoveWithRetry(roDir, true, 1, 1, &err));
    XGT_CHECK(!xgfs::Exists(roDir));

    xgt::DropDir(dir);
    XGT_FINISH("fs");
}
