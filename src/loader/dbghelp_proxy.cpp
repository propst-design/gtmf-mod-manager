// Universal engine-agnostic Plugin Loader (dbghelp.dll proxy) for Graviteam Tactics: Mius-Front.
//
// - Forwards all dbghelp.dll functions imported by base_main.codelib / base_shell.codelib
//   directly to the real Windows System32\dbghelp.dll (zero engine memory hooks!).
// - Scans `gtmf_plugins\*.dll`, `gtmf_plugins\*.asi`, and `gtmf_plugins\<mod>\*.dll|*.asi`
//   and loads every enabled plugin cleanly, logging diagnostics to `gtmf_plugins\loader.log`.
#define WIN32_LEAN_AND_MEAN
#define _IMAGEHLP_SOURCE_
#include <windows.h>
#include <dbghelp.h>

#include "../../sdk/gtmf_plugin_api.h"
#include "../core/version.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace {

std::mutex g_init_mtx;
HMODULE g_real_dbghelp = nullptr;
std::mutex g_log_mtx;
fs::path g_log_path;
std::atomic<bool> g_loader_started{false};

// Real System32\dbghelp.dll function pointers
using FnMiniDumpWriteDump = BOOL(WINAPI*)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE, PMINIDUMP_EXCEPTION_INFORMATION, PMINIDUMP_USER_STREAM_INFORMATION, PMINIDUMP_CALLBACK_INFORMATION);
using FnSymFromAddr = BOOL(WINAPI*)(HANDLE, DWORD64, PDWORD64, PSYMBOL_INFO);
using FnSymSetOptions = DWORD(WINAPI*)(DWORD);
using FnStackWalk64 = BOOL(WINAPI*)(DWORD, HANDLE, HANDLE, LPSTACKFRAME64, PVOID, PREAD_PROCESS_MEMORY_ROUTINE64, PFUNCTION_TABLE_ACCESS_ROUTINE64, PGET_MODULE_BASE_ROUTINE64, PTRANSLATE_ADDRESS_ROUTINE64);
using FnSymInitialize = BOOL(WINAPI*)(HANDLE, PCSTR, BOOL);
using FnSymFunctionTableAccess64 = PVOID(WINAPI*)(HANDLE, DWORD64);
using FnSymGetLineFromAddr64 = BOOL(WINAPI*)(HANDLE, DWORD64, PDWORD, PIMAGEHLP_LINE64);
using FnSymGetModuleBase64 = DWORD64(WINAPI*)(HANDLE, DWORD64);
using FnSymCleanup = BOOL(WINAPI*)(HANDLE);
using FnSymGetSymFromAddr64 = BOOL(WINAPI*)(HANDLE, DWORD64, PDWORD64, PIMAGEHLP_SYMBOL64);
using FnUnDecorateSymbolName = DWORD(WINAPI*)(PCSTR, PSTR, DWORD, DWORD);

HMODULE ensure_real_dbghelp() {
    if (g_real_dbghelp) return g_real_dbghelp;
    std::lock_guard<std::mutex> lk(g_init_mtx);
    if (g_real_dbghelp) return g_real_dbghelp;
    wchar_t sys_dir[MAX_PATH] = {};
    UINT n = GetSystemDirectoryW(sys_dir, MAX_PATH);
    if (n > 0 && n < MAX_PATH - 16) {
        std::wstring full(sys_dir);
        full += L"\\dbghelp.dll";
        g_real_dbghelp = LoadLibraryW(full.c_str());
    }
    return g_real_dbghelp;
}

template <typename Fn>
Fn resolve_sym(const char* name) {
    HMODULE h = ensure_real_dbghelp();
    return h ? reinterpret_cast<Fn>(GetProcAddress(h, name)) : nullptr;
}

void write_log_line(const char* tag, const std::string& msg) {
    std::lock_guard<std::mutex> lk(g_log_mtx);
    if (g_log_path.empty()) return;
    std::ofstream f(g_log_path, std::ios::app);
    if (!f) return;
    SYSTEMTIME st = {};
    GetLocalTime(&st);
    char ts[32];
    std::snprintf(ts, sizeof(ts), "%02u:%02u:%02u.%03u", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    f << "[" << ts << "] [" << (tag ? tag : "loader") << "] " << msg << "\n";
}

void __cdecl api_log_info(const char* plugin_name, const char* message) {
    write_log_line(plugin_name ? plugin_name : "plugin", message ? message : "");
}

std::wstring to_lower_w(std::wstring s) {
    for (auto& c : s) {
        if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
    }
    return s;
}

bool is_plugin_binary(const fs::path& p) {
    std::wstring ext = to_lower_w(p.extension().wstring());
    return ext == L".dll" || ext == L".asi";
}

std::string wide_to_utf8(const std::wstring& ws) {
    if (ws.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string out(len, '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), out.data(), len, nullptr, nullptr);
    return out;
}

void load_all_plugins(fs::path game_dir) {
    fs::path plugins_root = game_dir / L"gtmf_plugins";
    std::error_code ec;
    if (!fs::is_directory(plugins_root, ec)) return;

    g_log_path = plugins_root / L"loader.log";
    {
        std::lock_guard<std::mutex> lk(g_log_mtx);
        std::ofstream trunc(g_log_path, std::ios::trunc);
    }
    write_log_line("loader", std::string("GTMF Universal Plugin Loader v") + gtmf::kAppVersion +
                             " attached (PID=" + std::to_string(GetCurrentProcessId()) + ")");

    // Collect top-level plugins and one-level subfolder plugins in deterministic alphabetical order
    std::vector<fs::path> candidates;
    for (const auto& entry : fs::directory_iterator(plugins_root, ec)) {
        if (entry.is_regular_file(ec) && is_plugin_binary(entry.path())) {
            candidates.push_back(entry.path());
        } else if (entry.is_directory(ec)) {
            for (const auto& sub : fs::directory_iterator(entry.path(), ec)) {
                if (sub.is_regular_file(ec) && is_plugin_binary(sub.path())) {
                    candidates.push_back(sub.path());
                }
            }
        }
    }
    std::sort(candidates.begin(), candidates.end());

    std::wstring game_dir_w = game_dir.wstring();
    int loaded_count = 0;
    for (const auto& dll_path : candidates) {
        std::wstring pdir_w = dll_path.parent_path().wstring();
        // Add plugin directory temporarily to DLL search path so plugin-local dependencies resolve cleanly
        DLL_DIRECTORY_COOKIE cookie = AddDllDirectory(pdir_w.c_str());
        HMODULE mod = LoadLibraryExW(dll_path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DEFAULT_DIRS | LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR);
        if (!mod) {
            mod = LoadLibraryW(dll_path.c_str());
        }
        if (cookie) RemoveDllDirectory(cookie);

        std::string rel = wide_to_utf8(fs::relative(dll_path, plugins_root, ec).wstring());
        if (!mod) {
            write_log_line("loader", "FAILED to load " + rel + " (Win32 error " + std::to_string(GetLastError()) + ")");
            continue;
        }
        ++loaded_count;
        write_log_line("loader", "Loaded plugin: " + rel);

        auto init_fn = reinterpret_cast<GtmfPluginInitFn>(GetProcAddress(mod, "gtmf_plugin_init"));
        if (init_fn) {
            GtmfPluginLoaderInfoV1 info = {
                GTMF_LOADER_ABI_V1,
                gtmf::kAppVersion,
                game_dir_w.c_str(),
                pdir_w.c_str(),
                &api_log_info,
            };
            init_fn(&info);
            write_log_line("loader", "Initialized plugin via gtmf_plugin_init: " + rel);
        }
    }
    write_log_line("loader", "Plugin scan complete (" + std::to_string(loaded_count) + "/" +
                             std::to_string(candidates.size()) + " loaded).");
}

} // namespace

// ============================================================================
// Forwarded Win32 dbghelp.dll exports
// ============================================================================

extern "C" {

const char* __cdecl gtmf_plugin_loader_version() {
    return gtmf::kAppVersion;
}

BOOL WINAPI MiniDumpWriteDump(
    HANDLE hProcess, DWORD ProcessId, HANDLE hFile, MINIDUMP_TYPE DumpType,
    PMINIDUMP_EXCEPTION_INFORMATION ExceptionParam,
    PMINIDUMP_USER_STREAM_INFORMATION UserStreamParam,
    PMINIDUMP_CALLBACK_INFORMATION CallbackParam
) {
    auto fn = resolve_sym<FnMiniDumpWriteDump>("MiniDumpWriteDump");
    return fn ? fn(hProcess, ProcessId, hFile, DumpType, ExceptionParam, UserStreamParam, CallbackParam) : FALSE;
}

BOOL WINAPI SymFromAddr(HANDLE hProcess, DWORD64 Address, PDWORD64 Displacement, PSYMBOL_INFO Symbol) {
    auto fn = resolve_sym<FnSymFromAddr>("SymFromAddr");
    return fn ? fn(hProcess, Address, Displacement, Symbol) : FALSE;
}

DWORD WINAPI SymSetOptions(DWORD SymOptions) {
    auto fn = resolve_sym<FnSymSetOptions>("SymSetOptions");
    return fn ? fn(SymOptions) : 0;
}

BOOL WINAPI StackWalk64(
    DWORD MachineType, HANDLE hProcess, HANDLE hThread, LPSTACKFRAME64 StackFrame,
    PVOID ContextRecord, PREAD_PROCESS_MEMORY_ROUTINE64 ReadMemoryRoutine,
    PFUNCTION_TABLE_ACCESS_ROUTINE64 FunctionTableAccessRoutine,
    PGET_MODULE_BASE_ROUTINE64 GetModuleBaseRoutine,
    PTRANSLATE_ADDRESS_ROUTINE64 TranslateAddress
) {
    auto fn = resolve_sym<FnStackWalk64>("StackWalk64");
    return fn ? fn(MachineType, hProcess, hThread, StackFrame, ContextRecord, ReadMemoryRoutine,
                   FunctionTableAccessRoutine, GetModuleBaseRoutine, TranslateAddress)
              : FALSE;
}

BOOL WINAPI SymInitialize(HANDLE hProcess, PCSTR UserSearchPath, BOOL fInvadeProcess) {
    auto fn = resolve_sym<FnSymInitialize>("SymInitialize");
    return fn ? fn(hProcess, UserSearchPath, fInvadeProcess) : FALSE;
}

PVOID WINAPI SymFunctionTableAccess64(HANDLE hProcess, DWORD64 AddrBase) {
    auto fn = resolve_sym<FnSymFunctionTableAccess64>("SymFunctionTableAccess64");
    return fn ? fn(hProcess, AddrBase) : nullptr;
}

BOOL WINAPI SymGetLineFromAddr64(HANDLE hProcess, DWORD64 qwAddr, PDWORD pdwDisplacement, PIMAGEHLP_LINE64 Line64) {
    auto fn = resolve_sym<FnSymGetLineFromAddr64>("SymGetLineFromAddr64");
    return fn ? fn(hProcess, qwAddr, pdwDisplacement, Line64) : FALSE;
}

DWORD64 WINAPI SymGetModuleBase64(HANDLE hProcess, DWORD64 qwAddr) {
    auto fn = resolve_sym<FnSymGetModuleBase64>("SymGetModuleBase64");
    return fn ? fn(hProcess, qwAddr) : 0;
}

BOOL WINAPI SymCleanup(HANDLE hProcess) {
    auto fn = resolve_sym<FnSymCleanup>("SymCleanup");
    return fn ? fn(hProcess) : FALSE;
}

BOOL WINAPI SymGetSymFromAddr64(HANDLE hProcess, DWORD64 qwAddr, PDWORD64 pdwDisplacement, PIMAGEHLP_SYMBOL64 Symbol) {
    auto fn = resolve_sym<FnSymGetSymFromAddr64>("SymGetSymFromAddr64");
    return fn ? fn(hProcess, qwAddr, pdwDisplacement, Symbol) : FALSE;
}

DWORD WINAPI UnDecorateSymbolName(PCSTR name, PSTR outputString, DWORD maxStringLength, DWORD flags) {
    auto fn = resolve_sym<FnUnDecorateSymbolName>("UnDecorateSymbolName");
    return fn ? fn(name, outputString, maxStringLength, flags) : 0;
}

} // extern "C"

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hinst);
        wchar_t exe_buf[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, exe_buf, MAX_PATH);
        fs::path exe_path(exe_buf);
        std::wstring fname = to_lower_w(exe_path.filename().wstring());
        // Activate inside starter_x64.exe (or test_native.exe during automated loader verification!)
        bool is_target = (fname.find(L"starter_x64") != std::wstring::npos ||
                          fname.find(L"test_native") != std::wstring::npos);
        if (is_target && !g_loader_started.exchange(true)) {
            wchar_t dll_buf[MAX_PATH] = {};
            GetModuleFileNameW(hinst, dll_buf, MAX_PATH);
            fs::path base_dir = fs::path(dll_buf).parent_path();
            std::thread([base_dir]() { load_all_plugins(base_dir); }).detach();
        }
    }
    return TRUE;
}
