#include "main/Diagnostics.h"

#include <windows.h>
#include <xgcore/xgcore.h>

namespace filedeck {

bool InstallDiagnostics(const std::wstring& dumpDir) {
    const auto id = xgsecure::RandomHex(8);
    xgcrash::Options options;
    // Core 按文件名排序轮换转储，时间必须排在随机会话 ID 前面。
    FILETIME time{};
    GetSystemTimeAsFileTime(&time);
    options.appName = L"FileDeck-" + std::to_wstring((uint64_t{time.dwHighDateTime} << 32) | time.dwLowDateTime);
    if (!id.empty()) options.appName += L"-" + std::wstring(id.begin(), id.end());
    options.dumpDir = dumpDir;
    if (!xgcrash::Install(options)) return false;

    std::string info = "FileDeck session=" + id + " Core=" + xgcore::VersionString();
    for (const auto& module : xgcore::Modules()) info += ' ' + module;
    OutputDebugStringA((info + '\n').c_str());
    return true;
}

}
