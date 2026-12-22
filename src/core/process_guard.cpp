#include "process_guard.h"

#include <windows.h>
#include <tlhelp32.h>
#include <algorithm>
#include <set>

namespace gtmf::proc {

namespace {
std::wstring to_lower_w(std::wstring s) {
    for (auto& ch : s) {
        if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
    }
    return s;
}

std::string wide_to_utf8(const std::wstring& ws) {
    if (ws.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string out(len, '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), out.data(), len, nullptr, nullptr);
    return out;
}
} // namespace

std::vector<std::string> get_running_game_processes() {
    static const std::set<std::wstring> kTargets = {
        L"starter_x64.exe",
        L"gtmf_coop_bridge.exe",
    };

    std::set<std::string> found;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return {};

    PROCESSENTRY32W pe = {};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            std::wstring exe(pe.szExeFile);
            if (kTargets.count(to_lower_w(exe))) {
                found.insert(wide_to_utf8(exe));
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return std::vector<std::string>(found.begin(), found.end());
}

bool is_game_running() {
    return !get_running_game_processes().empty();
}

int terminate_game_processes() {
    static const std::set<std::wstring> kTargets = {
        L"starter_x64.exe",
        L"gtmf_coop_bridge.exe",
    };

    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;

    int killed = 0;
    PROCESSENTRY32W pe = {};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            std::wstring exe(pe.szExeFile);
            if (kTargets.count(to_lower_w(exe))) {
                HANDLE hp = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pe.th32ProcessID);
                if (hp) {
                    if (TerminateProcess(hp, 1)) {
                        WaitForSingleObject(hp, 1500);
                        ++killed;
                    }
                    CloseHandle(hp);
                }
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return killed;
}

} // namespace gtmf::proc
