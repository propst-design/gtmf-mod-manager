#include "../sdk/gtmf_plugin_api.h"

#include <filesystem>
#include <fstream>

namespace fs = std::filesystem;

extern "C" __declspec(dllexport) void __cdecl gtmf_plugin_init(const GtmfPluginLoaderInfoV1* info) {
    if (!info || info->abi_version != GTMF_LOADER_ABI_V1) return;
    if (info->log_info) {
        info->log_info("dummy_plugin", "Hello from dummy_plugin via GTMF Universal Plugin Loader!");
    }
    if (info->plugin_dir) {
        fs::path marker = fs::path(info->plugin_dir) / L"init_ok.txt";
        std::ofstream f(marker, std::ios::trunc);
        f << "OK:" << (info->loader_version ? info->loader_version : "");
    }
}

BOOL WINAPI DllMain(HINSTANCE, DWORD, LPVOID) {
    return TRUE;
}
