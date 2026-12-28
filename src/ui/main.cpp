#define UNICODE
#define _UNICODE
#define WIN32_LEAN_AND_MEAN

#include <windows.h>
#include <dwmapi.h>
#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>

#include "../core/crash_reporter.h"
#include "../core/i18n_detect.h"
#include "../core/ini_config.h"
#include "../core/mod_manager.h"
#include "../core/process_guard.h"
#include "../core/steam_detect.h"
#include "../core/updater.h"
#include "../core/version.h"
#include "resources.h"

#include "../../third_party/json/json.hpp"
#include "../../third_party/webview2/WebView2.h"

#include <atomic>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {

constexpr UINT_PTR kTimerPollGame = 1;
constexpr UINT kMsgUpdateChecked      = WM_APP + 1;
constexpr UINT kMsgUpdateStatus       = WM_APP + 2;
constexpr UINT kMsgUpdateDone         = WM_APP + 3;
constexpr UINT kMsgCatalogLoaded      = WM_APP + 4;
constexpr UINT kMsgCatalogInstallDone = WM_APP + 5;
constexpr UINT kMsgCrashUploadDone    = WM_APP + 6;
constexpr UINT kMsgDownloadProgress   = WM_APP + 7;
constexpr UINT kMsgJobDone            = WM_APP + 8;

// Minimal zero-dependency COM callback wrapper for WebView2 handlers
template <typename Interface, typename Fn>
class ComCallback final : public Interface {
public:
    explicit ComCallback(Fn fn) : fn_(std::move(fn)) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == __uuidof(Interface)) {
            *ppv = static_cast<Interface*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = --ref_;
        if (r == 0) delete this;
        return r;
    }

    template <typename... Args>
    HRESULT STDMETHODCALLTYPE Invoke(Args... args) {
        return fn_(args...);
    }

private:
    std::atomic<ULONG> ref_{1};
    Fn fn_;
};

// Concrete handler classes (needed so virtual Invoke signatures match exact COM vtable!)
template <typename Fn>
class EnvCompletedHandler final : public ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler {
public:
    explicit EnvCompletedHandler(Fn fn) : fn_(std::move(fn)) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler) {
            *ppv = this; AddRef(); return S_OK;
        }
        *ppv = nullptr; return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override { ULONG r = --ref_; if (!r) delete this; return r; }
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT res, ICoreWebView2Environment* env) override { return fn_(res, env); }
private:
    std::atomic<ULONG> ref_{1};
    Fn fn_;
};

template <typename Fn>
class CtrlCompletedHandler final : public ICoreWebView2CreateCoreWebView2ControllerCompletedHandler {
public:
    explicit CtrlCompletedHandler(Fn fn) : fn_(std::move(fn)) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_ICoreWebView2CreateCoreWebView2ControllerCompletedHandler) {
            *ppv = this; AddRef(); return S_OK;
        }
        *ppv = nullptr; return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override { ULONG r = --ref_; if (!r) delete this; return r; }
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT res, ICoreWebView2Controller* ctrl) override { return fn_(res, ctrl); }
private:
    std::atomic<ULONG> ref_{1};
    Fn fn_;
};

template <typename Fn>
class WebMsgHandler final : public ICoreWebView2WebMessageReceivedEventHandler {
public:
    explicit WebMsgHandler(Fn fn) : fn_(std::move(fn)) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_ICoreWebView2WebMessageReceivedEventHandler) {
            *ppv = this; AddRef(); return S_OK;
        }
        *ppv = nullptr; return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override { ULONG r = --ref_; if (!r) delete this; return r; }
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2* sender, ICoreWebView2WebMessageReceivedEventArgs* args) override {
        return fn_(sender, args);
    }
private:
    std::atomic<ULONG> ref_{1};
    Fn fn_;
};

std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring out(len, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), len);
    return out;
}

std::string wide_to_utf8(const std::wstring& ws) {
    if (ws.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string out(len, '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), out.data(), len, nullptr, nullptr);
    return out;
}

fs::path get_exe_path() {
    wchar_t buf[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return fs::path(buf);
}

fs::path get_exe_dir() {
    return get_exe_path().parent_path();
}

std::string load_embedded_text_resource(int res_id) {
    HRSRC res = FindResourceW(nullptr, MAKEINTRESOURCEW(res_id), RT_RCDATA);
    if (!res) return {};
    HGLOBAL hglob = LoadResource(nullptr, res);
    if (!hglob) return {};
    DWORD sz = SizeofResource(nullptr, res);
    const char* ptr = static_cast<const char*>(LockResource(hglob));
    return std::string(ptr, sz);
}

std::string load_embedded_html(bool light_theme) {
    std::string html = load_embedded_text_resource(IDR_HTML_UI);
    if (html.empty()) return "<html><body style='background:#131619;color:#fff'>Missing UI resource</body></html>";
    std::string i18n_js = load_embedded_text_resource(IDR_I18N_JS);
    const std::string marker = "/*__I18N_JS__*/";
    auto pos = html.find(marker);
    if (pos != std::string::npos) {
        html.replace(pos, marker.size(), i18n_js);
    }
    const std::string root = "<html lang=\"en\">";
    if (light_theme && (pos = html.find(root)) != std::string::npos) {
        html.replace(pos, root.size(), "<html lang=\"en\" class=\"light\">");
    }
    return html;
}

std::vector<uint8_t> load_embedded_plugin_loader() {
    HRSRC res = FindResourceW(nullptr, MAKEINTRESOURCEW(IDR_PLUGIN_LOADER), RT_RCDATA);
    if (!res) return {};
    HGLOBAL hglob = LoadResource(nullptr, res);
    if (!hglob) return {};
    DWORD sz = SizeofResource(nullptr, res);
    const uint8_t* ptr = static_cast<const uint8_t*>(LockResource(hglob));
    return std::vector<uint8_t>(ptr, ptr + sz);
}

std::wstring pick_folder_dialog(HWND owner, const wchar_t* title) {
    IFileOpenDialog* dlg = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) return {};
    DWORD opts = 0;
    dlg->GetOptions(&opts);
    dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
    dlg->SetTitle(title);
    std::wstring result;
    if (SUCCEEDED(dlg->Show(owner))) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(dlg->GetResult(&item)) && item) {
            PWSTR p = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &p)) && p) {
                result = p;
                CoTaskMemFree(p);
            }
            item->Release();
        }
    }
    dlg->Release();
    return result;
}

std::vector<std::wstring> pick_archives_dialog(HWND owner) {
    IFileOpenDialog* dlg = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) return {};
    DWORD opts = 0;
    dlg->GetOptions(&opts);
    dlg->SetOptions(opts | FOS_ALLOWMULTISELECT | FOS_FORCEFILESYSTEM);
    dlg->SetTitle(L"Select Mod Archive (.gt3ext, .gt2extension, .zip)");
    COMDLG_FILTERSPEC filters[] = {
        {L"Graviteam Mod Archives (*.gt3ext;*.gt2extension;*.zip)", L"*.gt3ext;*.gt2extension;*.zip"},
        {L"All Files (*.*)", L"*.*"},
    };
    dlg->SetFileTypes(2, filters);

    std::vector<std::wstring> results;
    if (SUCCEEDED(dlg->Show(owner))) {
        IShellItemArray* arr = nullptr;
        if (SUCCEEDED(dlg->GetResults(&arr)) && arr) {
            DWORD count = 0;
            arr->GetCount(&count);
            for (DWORD i = 0; i < count; ++i) {
                IShellItem* item = nullptr;
                if (SUCCEEDED(arr->GetItemAt(i, &item)) && item) {
                    PWSTR p = nullptr;
                    if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &p)) && p) {
                        results.emplace_back(p);
                        CoTaskMemFree(p);
                    }
                    item->Release();
                }
            }
            arr->Release();
        }
    }
    dlg->Release();
    return results;
}

std::wstring save_zip_dialog(HWND owner, const std::wstring& default_name) {
    IFileSaveDialog* dlg = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) return {};
    COMDLG_FILTERSPEC filters[] = {
        {L"Diagnostic Bundle (*.zip)", L"*.zip"},
    };
    dlg->SetFileTypes(1, filters);
    dlg->SetDefaultExtension(L"zip");
    dlg->SetFileName(default_name.c_str());
    dlg->SetTitle(L"Save Privacy-Scrubbed Diagnostic Bundle");
    std::wstring result;
    if (SUCCEEDED(dlg->Show(owner))) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(dlg->GetResult(&item)) && item) {
            PWSTR p = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &p)) && p) {
                result = p;
                CoTaskMemFree(p);
            }
            item->Release();
        }
    }
    dlg->Release();
    return result;
}

struct AppHost {
    HWND hwnd = nullptr;
    ICoreWebView2Controller* controller = nullptr;
    ICoreWebView2* webview = nullptr;

    fs::path exe_dir;
    fs::path app_data_dir;
    fs::path config_path;
    fs::path game_dir;
    std::string game_title = "Graviteam Tactics: Mius-Front";
    std::string steam_app_id = "312980";
    std::unordered_map<std::string, std::string> custom_store_dirs;
    std::unique_ptr<gtmf::ModManager> manager; // owned by the worker thread while job_running
    std::vector<std::string> last_running;

    // ---- Background file work ------------------------------------------------------------
    // All ModManager calls run one at a time on a worker thread so copying large mods never
    // freezes the window. The UI thread must read `snap` instead of `manager`.
    struct ManagerSnapshot {
        bool valid = false;
        std::vector<gtmf::ModRecord> mods;
        std::vector<gtmf::PresetRecord> presets;
        std::vector<gtmf::DetectedMod> unmanaged;
        std::unordered_map<std::string, std::string> health;
        std::unordered_map<std::string, std::vector<std::string>> missing;
        std::unordered_map<std::string, std::vector<gtmf::AddonConflictInfo>> conflicts;
        std::vector<std::string> merged_tables;
        fs::path store_dir;
        uint64_t store_size = 0;
        bool auto_merge = true;
        bool plugin_loader_active = false;
        int plugin_count = 0;
    };
    using JobDone = std::function<void()>;
    struct Job {
        std::string key;      // i18n label while running; empty = silent
        json params = json::object();
        bool refresh = true;  // retake the snapshot afterwards
        std::function<JobDone(gtmf::ModManager&)> work; // worker thread; returns the UI-thread follow-up
    };
    ManagerSnapshot snap;
    std::deque<Job> jobs;
    Job current_job;
    bool job_running = false;
    bool close_pending = false;
    std::thread job_thread;
    ManagerSnapshot job_snap; // handed over by joining job_thread
    JobDone job_done;

    static ManagerSnapshot take_snapshot(const gtmf::ModManager& m) {
        ManagerSnapshot s;
        s.mods = m.mods();
        s.presets = m.presets();
        s.store_dir = m.store_dir();
        s.auto_merge = m.auto_merge_enabled();
        s.valid = true;
        try {
            for (const auto& mod : s.mods) {
                s.health[mod.id] = m.check_mod_health(mod);
                s.missing[mod.id] = m.missing_requirements(mod);
            }
            s.conflicts = m.analyze_addon_conflicts();
            s.unmanaged = m.scan_unmanaged_mods();
            s.merged_tables = m.merged_tables();
            s.plugin_loader_active = m.plugin_loader_active();
            s.plugin_count = m.enabled_plugin_count();
            s.store_size = m.store_size_bytes();
        } catch (const std::exception&) {
            // A file vanished mid-scan: the core lists above are still correct
        }
        return s;
    }

    bool jobs_active() const { return job_running || !jobs.empty(); }

    void post_json(const json& msg) {
        if (webview) webview->PostWebMessageAsJson(utf8_to_wide(msg.dump()).c_str());
    }

    void enqueue_job(Job job) {
        jobs.push_back(std::move(job));
        start_next_job();
    }

    void enqueue_refresh(JobDone done) {
        Job job;
        job.work = [done](gtmf::ModManager&) { return done; };
        enqueue_job(std::move(job));
    }

    void start_next_job() {
        if (job_running || jobs.empty() || !manager) return;
        current_job = std::move(jobs.front());
        jobs.pop_front();
        job_running = true;
        if (!current_job.key.empty()) {
            post_json({{"type", "job"}, {"data", {{"key", current_job.key}, {"params", current_job.params}}}});
        }
        HWND target = hwnd;
        job_thread = std::thread([this, target]() {
            std::string error;
            try {
                job_done = current_job.work(*manager);
            } catch (const std::exception& ex) {
                error = ex.what();
            } catch (...) {
                error = "Unexpected error.";
            }
            if (!error.empty()) job_done = [this, error]() { push_state(error, "error"); };
            // A failed job may still have changed files, so refresh then too
            if (current_job.refresh || !error.empty()) {
                current_job.refresh = true;
                job_snap = take_snapshot(*manager);
            }
            PostMessageW(target, kMsgJobDone, 0, 0);
        });
    }

    void finish_job() {
        if (job_thread.joinable()) job_thread.join();
        job_running = false;
        if (current_job.refresh) snap = std::move(job_snap);
        if (!current_job.key.empty()) post_json({{"type", "job"}, {"data", nullptr}});
        JobDone done = std::move(job_done);
        job_done = nullptr;
        current_job = {};
        try {
            if (done) done();
        } catch (const std::exception& ex) {
            push_state(ex.what(), "error");
        }
        start_next_job();
        if (close_pending && !jobs_active()) DestroyWindow(hwnd);
    }

    // Returns false while files are still being changed; the window then closes by itself afterwards.
    bool request_close() {
        if (!jobs_active()) return true;
        close_pending = true;
        push_state_i18n("status_closing", {}, "Finishing file changes, then closing...", "info");
        return false;
    }

    std::string mod_name(const std::string& id) const {
        for (const auto& m : snap.mods) {
            if (m.id == id) return m.name;
        }
        return id;
    }

    // Async GitHub Mod Catalog & 1-click installer state
    struct PendingGitHubInstall {
        uint64_t seq = 0;
        bool ok = false;
        std::string error;
        fs::path temp_zip;
        std::string preferred_id;
        std::string repo;
        std::string tag;
        std::string name;
        std::string author;
    };
    std::mutex catalog_mtx;
    std::vector<gtmf::updater::CatalogModEntry> catalog_entries;
    PendingGitHubInstall pending_gh_install;
    std::atomic<bool> catalog_loading{false};
    std::atomic<bool> catalog_loaded_once{false};
    std::atomic<bool> catalog_manual_refresh{false};
    std::atomic<bool> catalog_installing{false};
    std::string catalog_installing_repo;
    // Identifies the current download. Cancelling bumps it, so a late worker result is discarded.
    std::atomic<uint64_t> download_seq{0};
    std::atomic<uint64_t> download_got{0};
    std::atomic<uint64_t> download_total{0};

    // UI-thread-only sequential "Update All" queue
    bool batch_updating = false;
    bool batch_stop = false;            // cancel requested while a mod was being installed
    bool installing_files = false;      // download finished; files are being swapped in
    std::vector<gtmf::updater::PendingModUpdate> batch_queue;
    size_t batch_index = 0;
    int batch_succeeded = 0;
    std::vector<std::string> batch_failed_names;
    std::string batch_last_error;

    struct PendingLoadoutApply {
        bool active = false;
        gtmf::LoadoutSpec spec;
        std::string preset_name;
    } pending_loadout;

    static void copy_utf8_to_clipboard(HWND owner, const std::string& text) {
        if (!OpenClipboard(owner)) return;
        EmptyClipboard();
        std::wstring w = utf8_to_wide(text);
        HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, (w.size() + 1) * sizeof(wchar_t));
        if (hMem) {
            void* p = GlobalLock(hMem);
            if (p) {
                memcpy(p, w.c_str(), (w.size() + 1) * sizeof(wchar_t));
                GlobalUnlock(hMem);
                SetClipboardData(CF_UNICODETEXT, hMem);
            } else {
                GlobalFree(hMem);
            }
        }
        CloseClipboard();
    }

    void start_fetch_catalog(bool force) {
        if (catalog_loading.exchange(true)) return;
        if (!force && catalog_loaded_once.load()) {
            catalog_loading.store(false);
            push_state();
            return;
        }
        HWND target = hwnd;
        push_state();
        std::thread([this, target]() {
            auto entries = gtmf::updater::fetch_mod_catalog(gtmf::kGitHubRepo);
            for (auto& e : entries) {
                e = gtmf::updater::fetch_repo_mod_release(e);
            }
            {
                std::lock_guard<std::mutex> lk(catalog_mtx);
                catalog_entries = std::move(entries);
            }
            catalog_loaded_once.store(true);
            catalog_loading.store(false);
            if (target && IsWindow(target)) PostMessageW(target, kMsgCatalogLoaded, 0, 0);
        }).detach();
    }

    void start_github_download(
        const gtmf::updater::CatalogModEntry& base,
        const std::string& preferred_id,
        const std::string& status_msg
    ) {
        {
            std::lock_guard<std::mutex> lk(catalog_mtx);
            catalog_installing_repo = base.repo;
        }
        HWND target = hwnd;
        uint64_t seq = ++download_seq;
        push_state(status_msg, "info");
        std::thread([this, target, base, preferred_id, seq]() {
            PendingGitHubInstall res;
            res.seq = seq;
            res.repo = base.repo;
            res.preferred_id = preferred_id;
            res.name = base.name;
            res.author = base.author;

            auto rel = base.asset_url.empty() ? gtmf::updater::fetch_repo_mod_release(base) : base;
            if (rel.asset_url.empty()) {
                res.error = rel.error.empty() ? ("No downloadable release archive found for " + base.repo) : rel.error;
            } else {
                res.tag = rel.latest_tag;
                if (res.name.empty()) res.name = rel.name;
                wchar_t tmp_base[MAX_PATH] = {};
                GetTempPathW(MAX_PATH, tmp_base);
                std::wstring ext = L".zip";
                std::string aname = rel.asset_name;
                if (aname.size() >= 7 && _stricmp(aname.c_str() + aname.size() - 7, ".gt3ext") == 0) ext = L".gt3ext";
                res.temp_zip = fs::path(tmp_base) / (L"gtmf_gh_mod_" + std::to_wstring(GetCurrentProcessId()) + L"_" + std::to_wstring(seq) + ext);
                std::string err;
                ULONGLONG last_post = 0;
                auto on_progress = [&](uint64_t got, uint64_t total) {
                    if (download_seq.load() != seq) return false;
                    ULONGLONG now = GetTickCount64();
                    if (now - last_post >= 100 || got == total) {
                        last_post = now;
                        download_got.store(got);
                        download_total.store(total);
                        if (target && IsWindow(target)) PostMessageW(target, kMsgDownloadProgress, static_cast<WPARAM>(seq), 0);
                    }
                    return true;
                };
                if (gtmf::updater::download_mod_archive(rel.asset_url, res.temp_zip, err, on_progress)) {
                    res.ok = true;
                } else {
                    res.error = "Download failed: " + err;
                }
            }

            {
                std::lock_guard<std::mutex> lk(catalog_mtx);
                if (download_seq.load() != seq) { // cancelled while we were working
                    std::error_code ec;
                    if (!res.temp_zip.empty()) fs::remove(res.temp_zip, ec);
                    return;
                }
                pending_gh_install = std::move(res);
            }
            if (target && IsWindow(target)) PostMessageW(target, kMsgCatalogInstallDone, 0, 0);
        }).detach();
    }

    void cancel_download() {
        if (!catalog_installing.load()) return;
        if (installing_files) { // too late for this mod, but the rest of a batch can stop
            batch_stop = batch_updating;
            return;
        }
        {
            std::lock_guard<std::mutex> lk(catalog_mtx);
            ++download_seq;
            catalog_installing_repo.clear();
        }
        catalog_installing.store(false);
        if (batch_updating) {
            batch_updating = false;
            batch_queue.clear();
            push_state_i18n("status_batch_cancelled", {{"n", batch_succeeded}},
                "Update All cancelled (" + std::to_string(batch_succeeded) + " mod(s) already updated).", "info");
        } else {
            push_state_i18n("status_download_cancelled", {}, "Download cancelled.", "info");
        }
    }

    // Swaps the downloaded archive in on the worker thread, then continues any batch
    void install_download(const PendingGitHubInstall& res) {
        if (!res.ok || !manager) {
            finish_install(false, res.error.empty() ? "GitHub mod download failed." : res.error, {}, "");
            return;
        }
        installing_files = true;
        Job job;
        job.key = "job_installing";
        job.params = {{"name", res.name.empty() ? res.repo : res.name}};
        job.work = [this, res](gtmf::ModManager& m) -> JobDone {
            gtmf::ModRecord rec;
            std::string err;
            try {
                rec = m.install_or_update_from_github(res.temp_zip, res.preferred_id, res.repo, res.tag, res.name, res.author, true);
            } catch (const std::exception& ex) {
                err = ex.what();
                if (err.empty()) err = "GitHub mod update failed.";
            }
            std::error_code ec;
            fs::remove(res.temp_zip, ec);
            std::string ver = res.tag.empty() ? rec.version : res.tag;
            return [this, err, rec, ver]() { finish_install(err.empty(), err, rec, ver); };
        };
        enqueue_job(std::move(job));
    }

    void finish_install(bool ok, const std::string& err, const gtmf::ModRecord& rec, const std::string& ver) {
        installing_files = false;
        {
            std::lock_guard<std::mutex> lk(catalog_mtx);
            catalog_installing_repo.clear();
        }
        catalog_installing.store(false);
        if (batch_updating) {
            if (ok) {
                ++batch_succeeded;
            } else if (batch_index < batch_queue.size()) {
                batch_failed_names.push_back(batch_queue[batch_index].mod_name);
                batch_last_error = err;
            }
            ++batch_index;
            start_next_batch_update();
        } else if (!ok) {
            push_state(err, "error");
        } else if (rec.enabled) {
            push_state_i18n("status_mod_installed_enabled", {{"name", rec.name}, {"ver", ver}}, "Installed & enabled '" + rec.name + "' (" + ver + ").", "ok");
        } else {
            push_state_i18n("status_mod_updated_disabled", {{"name", rec.name}, {"ver", ver}}, "Updated '" + rec.name + "' (" + ver + ", kept disabled).", "ok");
        }
    }

    void push_download_progress() {
        if (!webview || !catalog_installing.load()) return;
        json msg = {{"type", "download_progress"}, {"data", {{"got", download_got.load()}, {"total", download_total.load()}}}};
        webview->PostWebMessageAsJson(utf8_to_wide(msg.dump()).c_str());
    }

    void start_github_install(const std::string& repo_input, const std::string& preferred_id_in = "") {
        if (!manager) {
            push_state("Please select your game folder first.", "warn");
            return;
        }
        if (!gtmf::proc::get_running_game_processes().empty()) {
            push_state("Close Graviteam Tactics before installing or updating mods.", "error");
            return;
        }
        if (batch_updating || catalog_installing.exchange(true)) return;

        // Normalize repo (accepts "owner/repo" or "https://github.com/owner/repo")
        std::string repo = repo_input;
        const std::string gh_prefix = "https://github.com/";
        if (repo.rfind(gh_prefix, 0) == 0) repo = repo.substr(gh_prefix.size());
        while (!repo.empty() && repo.back() == '/') repo.pop_back();
        // Strip trailing /releases... if pasted from browser
        auto slash1 = repo.find('/');
        if (slash1 != std::string::npos) {
            auto slash2 = repo.find('/', slash1 + 1);
            if (slash2 != std::string::npos) repo = repo.substr(0, slash2);
        }

        gtmf::updater::CatalogModEntry base;
        base.id = preferred_id_in;
        base.repo = repo;
        {
            std::lock_guard<std::mutex> lk(catalog_mtx);
            for (const auto& e : catalog_entries) {
                if (_stricmp(e.repo.c_str(), repo.c_str()) == 0) {
                    base = e;
                    break;
                }
            }
        }

        start_github_download(base, base.id, "Downloading latest release from " + repo + "...");
    }

    void start_next_batch_update() {
        if (batch_stop && batch_index < batch_queue.size()) {
            batch_stop = false;
            batch_updating = false;
            batch_queue.clear();
            push_state_i18n("status_batch_cancelled", {{"n", batch_succeeded}},
                "Update All cancelled (" + std::to_string(batch_succeeded) + " mod(s) already updated).", "info");
            return;
        }
        batch_stop = false;
        if (batch_index >= batch_queue.size()) {
            std::string summary;
            std::string kind = "ok";
            if (batch_failed_names.empty()) {
                summary = "Updated " + std::to_string(batch_succeeded) +
                          (batch_succeeded == 1 ? " mod" : " mods") + " to latest GitHub releases.";
            } else {
                std::string joined;
                for (size_t i = 0; i < batch_failed_names.size(); ++i) {
                    if (i > 0) joined += ", ";
                    joined += batch_failed_names[i];
                }
                if (batch_succeeded > 0) {
                    summary = "Updated " + std::to_string(batch_succeeded) + " of " +
                              std::to_string(batch_queue.size()) + " mods. Failed: " + joined + ".";
                    kind = "warn";
                } else {
                    summary = "Update All failed (" + joined + "): " +
                              (batch_last_error.empty() ? "unknown error" : batch_last_error);
                    kind = "error";
                }
            }
            batch_updating = false;
            batch_queue.clear();
            if (pending_loadout.active) {
                auto spec = std::move(pending_loadout.spec);
                std::string pname = std::move(pending_loadout.preset_name);
                pending_loadout.active = false;
                Job job;
                job.key = "job_applying_loadout";
                job.work = [this, spec = std::move(spec), pname = std::move(pname)](gtmf::ModManager& m) -> JobDone {
                    auto diff = m.analyze_loadout(spec);
                    m.apply_loadout_order(diff.matched_ids, pname);
                    size_t applied_n = diff.matched_ids.size();
                    size_t manual_n = diff.missing_manual.size();
                    return [this, applied_n, manual_n]() {
                        if (manual_n == 0) {
                            push_state_i18n("status_loadout_applied", {{"n", applied_n}},
                                "Applied Co-op loadout (" + std::to_string(applied_n) + " mod(s) enabled in exact order).", "ok");
                        } else {
                            push_state_i18n("status_loadout_partial", {{"n", applied_n}, {"missing", manual_n}},
                                "Applied " + std::to_string(applied_n) + " mod(s); " + std::to_string(manual_n) + " manual mod(s) still missing.", "warn");
                        }
                    };
                };
                enqueue_job(std::move(job));
                return;
            }
            if (batch_failed_names.empty()) {
                push_state_i18n("status_batch_all_ok", {{"n", batch_succeeded}}, summary, kind);
            } else if (batch_succeeded > 0) {
                std::string joined;
                for (size_t i = 0; i < batch_failed_names.size(); ++i) {
                    if (i > 0) joined += ", ";
                    joined += batch_failed_names[i];
                }
                push_state_i18n("status_batch_partial", {{"ok", batch_succeeded}, {"tot", batch_queue.size()}, {"failed", joined}}, summary, kind);
            } else {
                std::string joined;
                for (size_t i = 0; i < batch_failed_names.size(); ++i) {
                    if (i > 0) joined += ", ";
                    joined += batch_failed_names[i];
                }
                push_state_i18n("status_batch_failed", {{"failed", joined}, {"err", batch_last_error.empty() ? "unknown error" : batch_last_error}}, summary, kind);
            }
            return;
        }

        if (!gtmf::proc::get_running_game_processes().empty()) {
            batch_updating = false;
            batch_queue.clear();
            push_state_i18n(
                "status_batch_stopped_running",
                {{"n", batch_succeeded}},
                "Stopped Update All: Graviteam Tactics is running (" + std::to_string(batch_succeeded) + " mod(s) updated before stopping).",
                "error"
            );
            return;
        }

        const auto& item = batch_queue[batch_index];
        if (catalog_installing.exchange(true)) return;
        std::string status = "Updating " + std::to_string(batch_index + 1) + "/" +
                             std::to_string(batch_queue.size()) + ": " + item.mod_name +
                             " (" + item.catalog_entry.latest_tag + ")...";
        start_github_download(item.catalog_entry, item.mod_id, status);
    }

    void start_update_all() {
        if (!manager) {
            push_state("Please select your game folder first.", "warn");
            return;
        }
        if (!gtmf::proc::get_running_game_processes().empty()) {
            push_state("Close Graviteam Tactics before installing or updating mods.", "error");
            return;
        }
        if (catalog_installing.load() || batch_updating) return;
        if (catalog_loading.load()) {
            push_state("Wait for GitHub release check to finish...", "info");
            return;
        }

        std::vector<gtmf::updater::ModUpdateCandidate> candidates;
        candidates.reserve(snap.mods.size());
        for (const auto& m : snap.mods) {
            candidates.push_back({m.id, m.name, m.source_repo, m.installed_tag, m.version, m.source_note});
        }

        std::vector<gtmf::updater::CatalogModEntry> catalog_snap;
        {
            std::lock_guard<std::mutex> lk(catalog_mtx);
            catalog_snap = catalog_entries;
        }

        auto queue = gtmf::updater::collect_updatable_mods(candidates, catalog_snap);
        if (queue.empty()) {
            push_state_i18n("status_all_up_to_date", {}, "All tracked mods are already up to date.", "ok");
            return;
        }

        batch_queue = std::move(queue);
        batch_updating = true;
        batch_index = 0;
        batch_succeeded = 0;
        batch_failed_names.clear();
        batch_last_error.clear();
        start_next_batch_update();
    }

    bool crash_reporting_opt_in = false;
    bool crash_alerts_enabled = true;
    std::string custom_crash_endpoint;
    std::string language_pref = "auto";
    bool light_theme = false;
    bool game_was_running = false;
    bool has_session_run = false;
    gtmf::crash::SessionBaseline session_baseline;
    gtmf::crash::DetectedIncident pending_incident;

    // Async crash report upload state
    std::mutex crash_mtx;
    std::atomic<bool> crash_uploading{false};
    gtmf::crash::UploadResult pending_upload_result;
    std::string last_report_id;

    std::string effective_crash_endpoint() const {
        return !custom_crash_endpoint.empty() ? custom_crash_endpoint : std::string(gtmf::kCrashReportEndpoint);
    }

    gtmf::crash::ReportRequest make_crash_request(const json& req) const {
        gtmf::crash::ReportRequest r;
        r.kind = req.value("kind", pending_incident.detected ? pending_incident.kind : "bug");
        r.coop_role = req.value("coop_role", "");
        r.user_note = req.value("user_note", "");
        r.include_minidump = req.value("include_minidump", false);
        r.app_version = gtmf::kAppVersion;
        r.game_title = game_title;
        r.has_session_baseline = has_session_run;
        r.session_baseline = session_baseline;
        if (manager) {
            r.auto_merge_enabled = snap.auto_merge;
            r.merged_tables = snap.merged_tables;
            r.plugin_loader_active = snap.plugin_loader_active;
            int rank = 0;
            for (const auto& m : snap.mods) {
                int my_rank = 0;
                if (m.enabled && (m.kind == "addon" || m.kind == "hybrid")) my_rank = ++rank;
                r.mods.push_back({m.id, m.name, m.kind, !m.installed_tag.empty() ? m.installed_tag : m.version, m.enabled, my_rank});
            }
        }
        return r;
    }

    void start_crash_upload(const json& req) {
        if (game_dir.empty()) {
            push_state_i18n("status_select_game_first", {}, "Select your game folder before sending a report.", "warn");
            return;
        }
        std::string endpoint = effective_crash_endpoint();
        if (endpoint.empty()) {
            push_state_i18n("status_crash_no_endpoint", {}, "Crash report server URL is not configured yet. Use 'Save .zip Locally' instead.", "warn");
            return;
        }
        if (crash_uploading.exchange(true)) return;
        gtmf::crash::ReportRequest r = make_crash_request(req);
        fs::path gd = game_dir;
        HWND target = hwnd;
        push_state_i18n("status_crash_sending", {}, "Scrubbing logs & sending report...", "info");
        std::thread([this, target, gd, r, endpoint]() {
            gtmf::crash::UploadResult res;
            try { // an exception leaving this thread would close the whole app
                auto built = gtmf::crash::build_crash_report(gd, r);
                res = gtmf::crash::upload_crash_report(endpoint, built);
            } catch (...) {
                res = {};
                res.error = "Could not build the crash report.";
            }
            {
                std::lock_guard<std::mutex> lk(crash_mtx);
                pending_upload_result = std::move(res);
            }
            if (target && IsWindow(target)) PostMessageW(target, kMsgCrashUploadDone, 0, 0);
        }).detach();
    }

    // Async auto-updater state
    std::mutex update_mtx;
    gtmf::updater::ReleaseInfo update_info;
    gtmf::updater::ApplyResult update_apply_res;
    std::string pending_update_status;
    std::atomic<bool> update_checking{false};
    std::atomic<bool> update_applying{false};
    bool update_manual_check = false;

    void start_update_check(bool manual) {
        if (update_checking.exchange(true)) return;
        update_manual_check = manual;
        HWND target = hwnd;
        std::thread([this, target]() {
            auto info = gtmf::updater::check_latest_release(gtmf::kAppVersion, gtmf::kGitHubRepo);
            {
                std::lock_guard<std::mutex> lk(update_mtx);
                update_info = std::move(info);
            }
            update_checking.store(false);
            if (target && IsWindow(target)) {
                PostMessageW(target, kMsgUpdateChecked, 0, 0);
            }
        }).detach();
    }

    void start_apply_update() {
        if (update_applying.exchange(true)) return;
        gtmf::updater::ReleaseInfo snap;
        {
            std::lock_guard<std::mutex> lk(update_mtx);
            snap = update_info;
        }
        HWND target = hwnd;
        fs::path exe_p = get_exe_path();
        push_state("Starting update to " + snap.tag_name + "...", "info");
        std::thread([this, target, snap, exe_p]() {
            auto res = gtmf::updater::download_and_apply_update(snap, exe_p, [&](const std::string& msg) {
                {
                    std::lock_guard<std::mutex> lk(update_mtx);
                    pending_update_status = msg;
                }
                if (target && IsWindow(target)) PostMessageW(target, kMsgUpdateStatus, 0, 0);
            });
            {
                std::lock_guard<std::mutex> lk(update_mtx);
                update_apply_res = std::move(res);
            }
            update_applying.store(false);
            if (target && IsWindow(target)) {
                PostMessageW(target, kMsgUpdateDone, 0, 0);
            }
        }).detach();
    }

    void init_paths(const std::wstring& cli_game_dir) {
        exe_dir = get_exe_dir();
        app_data_dir = gtmf::steam::get_app_data_dir(exe_dir);
        fs::create_directories(app_data_dir);
        config_path = app_data_dir / L"config.json";

        // Load saved config.json first (including custom storage folders)
        std::string saved_game_dir;
        if (fs::is_regular_file(config_path)) {
            try {
                std::ifstream f(config_path);
                json cfg = json::parse(f);
                saved_game_dir = cfg.value("game_dir", "");
                crash_reporting_opt_in = cfg.value("crash_reporting_opt_in", false);
                crash_alerts_enabled = cfg.value("crash_alerts_enabled", true);
                custom_crash_endpoint = cfg.value("crash_report_endpoint", "");
                std::string lang = cfg.value("language", "auto");
                language_pref = gtmf::is_valid_language_pref(lang) ? lang : "auto";
                light_theme = cfg.value("theme", "dark") == "light";
                if (cfg.contains("store_dirs") && cfg["store_dirs"].is_object()) {
                    for (auto it = cfg["store_dirs"].begin(); it != cfg["store_dirs"].end(); ++it) {
                        if (it.value().is_string()) {
                            custom_store_dirs[it.key()] = it.value().get<std::string>();
                        }
                    }
                }
            } catch (...) {}
        }

        // 1. CLI override if passed
        if (!cli_game_dir.empty() && gtmf::steam::is_valid_game_dir(cli_game_dir)) {
            set_game_dir(cli_game_dir);
            return;
        }

        // 2. Saved game_dir from config.json
        if (!saved_game_dir.empty()) {
            fs::path p = fs::u8path(saved_game_dir);
            if (gtmf::steam::is_valid_game_dir(p)) {
                set_game_dir(p);
                return;
            }
        }

        // 3. Auto-detect via Steam Registry / libraryfolders.vdf / exe_dir
        auto installs = gtmf::steam::detect_game_installs(exe_dir);
        if (!installs.empty()) {
            game_title = installs[0].title;
            steam_app_id = installs[0].steam_app_id;
            set_game_dir(installs[0].dir);
        }
    }

    fs::path default_store_dir() const {
        return app_data_dir / ("store_" + steam_app_id);
    }

    // Title bar and the colour shown before the page has painted
    void apply_window_theme() {
        if (!hwnd) return;
        BOOL dark = light_theme ? FALSE : TRUE;
        if (FAILED(DwmSetWindowAttribute(hwnd, 20, &dark, sizeof(dark)))) {
            DwmSetWindowAttribute(hwnd, 19, &dark, sizeof(dark));
        }
        ICoreWebView2Controller2* ctrl2 = nullptr;
        if (controller && SUCCEEDED(controller->QueryInterface(IID_PPV_ARGS(&ctrl2))) && ctrl2) {
            COREWEBVIEW2_COLOR bg = {255, 28, 29, 32};
            if (light_theme) bg = {255, 251, 251, 250};
            ctrl2->put_DefaultBackgroundColor(bg);
            ctrl2->Release();
        }
    }

    void save_config() {
        try {
            json sd = json::object();
            for (const auto& [k, v] : custom_store_dirs) sd[k] = v;
            json cfg = {
                {"game_dir", game_dir.u8string()},
                {"store_dirs", sd},
                {"crash_reporting_opt_in", crash_reporting_opt_in},
                {"crash_alerts_enabled", crash_alerts_enabled},
                {"language", language_pref},
                {"theme", light_theme ? "light" : "dark"},
            };
            if (!custom_crash_endpoint.empty()) {
                cfg["crash_report_endpoint"] = custom_crash_endpoint;
            }
            std::ofstream f(config_path, std::ios::trunc);
            f << cfg.dump(2);
        } catch (...) {}
    }

    void set_game_dir(const fs::path& dir) {
        game_dir = fs::weakly_canonical(dir);
        std::string name = game_dir.filename().u8string();
        if (name.find("Tunisia") != std::string::npos || name.find("tunisia") != std::string::npos) {
            game_title = "Tank Warfare: Tunisia 1943";
            steam_app_id = "549080";
        } else {
            game_title = "Graviteam Tactics: Mius-Front";
            steam_app_id = "312980";
        }

        fs::path store = default_store_dir();
        auto it = custom_store_dirs.find(steam_app_id);
        if (it != custom_store_dirs.end() && !it->second.empty()) {
            store = fs::u8path(it->second);
        }
        pending_imports.clear();
        snap = {};
        manager = std::make_unique<gtmf::ModManager>(game_dir, store, nullptr, load_embedded_plugin_loader);
        has_session_run = false;
        session_baseline = gtmf::crash::capture_session_baseline(game_dir);
        pending_incident = {};
        save_config();
    }

    json build_state_json() {
        gtmf::updater::ReleaseInfo uinfo;
        {
            std::lock_guard<std::mutex> lk(update_mtx);
            uinfo = update_info;
        }
        json catalog_arr = json::array();
        std::string installing_repo;
        {
            std::lock_guard<std::mutex> lk(catalog_mtx);
            installing_repo = catalog_installing_repo;
            for (const auto& c : catalog_entries) {
                // Match against currently tracked mods
                bool installed = false;
                bool update_avail = false;
                std::string installed_ver;
                if (manager) {
                    for (const auto& m : snap.mods) {
                        bool match =
                            (!m.source_repo.empty() && _stricmp(m.source_repo.c_str(), c.repo.c_str()) == 0) ||
                            (!c.id.empty() && _stricmp(m.id.c_str(), c.id.c_str()) == 0);
                        if (match) {
                            installed = true;
                            bool untracked = gtmf::updater::is_untracked_legacy_version(m.installed_tag, m.version, m.source_note);
                            installed_ver = !m.installed_tag.empty()
                                ? m.installed_tag
                                : (untracked ? "Local (untracked)" : m.version);
                            if (gtmf::updater::is_mod_update_available(m.installed_tag, m.version, m.source_note, c.latest_tag)) {
                                update_avail = true;
                            }
                            break;
                        }
                    }
                }
                catalog_arr.push_back({
                    {"id", c.id},
                    {"repo", c.repo},
                    {"name", c.name},
                    {"kind", c.kind},
                    {"author", c.author},
                    {"description", c.description},
                    {"latest_tag", c.latest_tag},
                    {"html_url", c.html_url.empty() ? ("https://github.com/" + c.repo) : c.html_url},
                    {"asset_size", c.asset_size},
                    {"has_asset", !c.asset_url.empty()},
                    {"error", c.error},
                    {"installed", installed},
                    {"installed_ver", installed_ver},
                    {"update_available", update_avail},
                });
            }
        }

        json data = {
            {"app_version", gtmf::kAppVersion},
            {"language", language_pref},
            {"theme", light_theme ? "light" : "dark"},
            {"detected_language", gtmf::lang_from_win32_langid(GetUserDefaultUILanguage())},
            {"game_title", game_title},
            {"game_dir", game_dir.u8string()},
            {"store_dir", snap.valid ? snap.store_dir.u8string() : default_store_dir().u8string()},
            {"default_store_dir", default_store_dir().u8string()},
            {"store_is_custom", custom_store_dirs.count(steam_app_id) > 0},
            {"store_size_bytes", snap.store_size},
            {"auto_merge_enabled", snap.auto_merge},
            {"merged_tables", snap.merged_tables},
            {"plugin_loader_active", snap.plugin_loader_active},
            {"enabled_plugin_count", snap.plugin_count},
            {"running_processes", gtmf::proc::get_running_game_processes()},
            {"loading", manager && !snap.valid},
            {"mods", json::array()},
            {"unmanaged", json::array()},
            {"presets", json::array()},
            {"catalog", {
                {"loading", catalog_loading.load()},
                {"installing", catalog_installing.load()},
                {"installing_repo", installing_repo},
                {"batch_updating", batch_updating},
                {"batch_current", batch_updating ? (batch_index + 1) : 0},
                {"batch_total", batch_updating ? batch_queue.size() : 0},
                {"entries", catalog_arr},
            }},
            {"update", {
                {"available", uinfo.update_available},
                {"tag_name", uinfo.tag_name},
                {"latest_version", uinfo.latest_version},
                {"html_url", uinfo.html_url},
                {"applying", update_applying.load()},
            }},
            {"crash_reporting", {
                {"opt_in", crash_reporting_opt_in},
                {"alerts_enabled", crash_alerts_enabled},
                {"endpoint_configured", !effective_crash_endpoint().empty()},
                {"uploading", crash_uploading.load()},
                {"last_report_id", last_report_id},
                {"incident", {
                    {"detected", pending_incident.detected},
                    {"kind", pending_incident.kind},
                    {"title", pending_incident.title},
                    {"headline", pending_incident.headline},
                    {"detected_coop_role", pending_incident.detected_coop_role},
                    {"has_minidump", pending_incident.has_minidump},
                    {"minidump_name", pending_incident.minidump_name},
                    {"minidump_size", pending_incident.minidump_size},
                }},
            }},
        };
        if (!snap.valid) return data;

        int rank = 0;
        for (const auto& m : snap.mods) {
            int my_rank = 0;
            if (m.enabled && (m.kind == "addon" || m.kind == "hybrid")) my_rank = ++rank;

            json c_arr = json::array();
            auto cit = snap.conflicts.find(m.id);
            if (cit != snap.conflicts.end()) {
                for (const auto& ci : cit->second) {
                    c_arr.push_back({
                        {"other_mod_id", ci.other_mod_id},
                        {"other_mod_name", ci.other_mod_name},
                        {"this_wins", ci.this_wins},
                        {"auto_merged", ci.auto_merged},
                        {"shared_entries", ci.shared_entries},
                    });
                }
            }

            // Check if a newer GitHub release is available for this tracked mod
            bool mod_update_avail = false;
            bool mod_untracked_ver = false;
            std::string mod_update_tag;
            std::string mod_update_repo = m.source_repo;
            {
                std::lock_guard<std::mutex> lk(catalog_mtx);
                if (const auto* c = gtmf::updater::find_catalog_entry_for_mod(catalog_entries, m.id, m.source_repo)) {
                    if (!c->latest_tag.empty() && !c->asset_url.empty()) {
                        mod_update_repo = c->repo;
                        mod_untracked_ver = gtmf::updater::is_untracked_legacy_version(m.installed_tag, m.version, m.source_note);
                        if (gtmf::updater::is_mod_update_available(m.installed_tag, m.version, m.source_note, c->latest_tag)) {
                            mod_update_avail = true;
                            mod_update_tag = c->latest_tag;
                        }
                    }
                }
            }

            std::string display_ver = !m.installed_tag.empty()
                ? m.installed_tag
                : (mod_untracked_ver ? "Local (untracked)" : m.version);

            data["mods"].push_back({
                {"id", m.id},
                {"name", m.name},
                {"kind", m.kind},
                {"enabled", m.enabled},
                {"addon_folder", m.addon_folder},
                {"authors", m.authors},
                {"version", display_ver},
                {"root_files", m.root_files},
                {"missing", snap.missing.count(m.id) ? snap.missing.at(m.id) : std::vector<std::string>{}},
                {"health", snap.health.count(m.id) ? snap.health.at(m.id) : std::string("ok")},
                {"load_rank", my_rank},
                {"in_catalog", gtmf::updater::is_catalog_mod(m.id, m.source_repo)},
                {"conflicts", c_arr},
                {"update_available", mod_update_avail},
                {"update_tag", mod_update_tag},
                {"update_repo", mod_update_repo},
            });
        }

        for (const auto& d : snap.unmanaged) {
            data["unmanaged"].push_back({
                {"suggested_id", d.suggested_id},
                {"name", d.name},
                {"kind", d.kind},
                {"detail", d.detail},
            });
        }

        for (const auto& p : snap.presets) {
            data["presets"].push_back({
                {"name", p.name},
                {"enabled_ids", p.enabled_ids},
            });
        }

        return data;
    }

    void push_state(const std::string& status = "", const std::string& kind = "info") {
        if (!webview) return;
        json payload = {
            {"type", "state"},
            {"data", build_state_json()},
        };
        if (!status.empty()) {
            payload["status"] = status;
            payload["status_kind"] = kind;
        }
        std::wstring wjson = utf8_to_wide(payload.dump());
        webview->PostWebMessageAsJson(wjson.c_str());
    }

    void push_state_i18n(
        const std::string& status_key,
        const json& params = json::object(),
        const std::string& fallback_en = "",
        const std::string& kind = "info"
    ) {
        if (!webview) return;
        json payload = {
            {"type", "state"},
            {"data", build_state_json()},
            {"status_key", status_key},
            {"status_params", params.is_object() ? params : json::object()},
            {"status_kind", kind},
        };
        if (!fallback_en.empty()) payload["status"] = fallback_en;
        std::wstring wjson = utf8_to_wide(payload.dump());
        webview->PostWebMessageAsJson(wjson.c_str());
    }

    // Packages waiting for the user's "replace or install separately" answer. Paths stay on the
    // host side; the page only ever sees an opaque token.
    std::map<uint64_t, std::pair<fs::path, std::string>> pending_imports; // file, mod inside it
    uint64_t next_import_token = 1;

    std::string catalog_name_for(const std::string& mod_id) {
        std::lock_guard<std::mutex> lk(catalog_mtx);
        const auto* c = gtmf::updater::find_catalog_entry_for_mod(catalog_entries, mod_id, "");
        return c && !c->name.empty() ? c->name : mod_id;
    }

    void import_paths(const std::vector<fs::path>& paths) {
        if (paths.empty()) return;
        Job job;
        job.key = "job_importing";
        job.work = [this, paths](gtmf::ModManager& m) -> JobDone {
            int imported = 0;
            std::string last_name;
            std::string errors;
            std::vector<std::pair<fs::path, gtmf::DuplicateModError>> dups;
            for (const auto& p : paths) {
                try {
                    auto res = m.import_package(p, gtmf::ImportMode::Ask);
                    for (const auto& rec : res.imported) {
                        last_name = rec.name;
                        ++imported;
                    }
                    for (const auto& dup : res.duplicates) dups.emplace_back(p, dup);
                    for (const auto& err : res.errors) {
                        errors += (errors.empty() ? "" : "\n") + p.filename().u8string() + ": " + err;
                    }
                } catch (const std::exception& ex) {
                    errors += (errors.empty() ? "" : "\n") + p.filename().u8string() + ": " + ex.what();
                }
            }
            return [=]() {
                if (imported == 1) {
                    push_state_i18n("status_imported_one", {{"name", last_name}}, "Imported '" + last_name + "' — switch it on to use it.", "ok");
                } else if (imported > 1) {
                    push_state_i18n("status_imported_many", {{"n", imported}}, "Imported " + std::to_string(imported) + " mods — switch it on to use it.", "ok");
                }
                if (!errors.empty()) push_state(errors, "error");
                if (dups.empty()) return;
                json duplicates = json::array();
                for (const auto& [path, dup] : dups) {
                    uint64_t token = next_import_token++;
                    pending_imports[token] = {path, dup.package_key};
                    duplicates.push_back({
                        {"token", token},
                        {"existing_name", dup.existing_name},
                        {"existing_version", dup.existing_version},
                        {"incoming_name", dup.incoming_name},
                        {"incoming_version", dup.incoming_version},
                        {"file", path.filename().u8string()},
                    });
                }
                post_json({{"type", "import_duplicates"}, {"data", duplicates}});
            };
        };
        enqueue_job(std::move(job));
    }

    void resolve_import(uint64_t token, const std::string& choice) {
        auto it = pending_imports.find(token);
        if (it == pending_imports.end()) return;
        const auto [src, key] = it->second;
        pending_imports.erase(it);
        if (choice != "replace" && choice != "separate") return;
        const bool replace = choice == "replace";
        Job job;
        job.key = "job_importing";
        job.work = [this, src = src, key = key, replace](gtmf::ModManager& m) -> JobDone {
            auto res = m.import_package(src, replace ? gtmf::ImportMode::Replace : gtmf::ImportMode::Separate, key);
            if (res.imported.empty()) throw gtmf::ModManagerError(res.errors.empty() ? "Import failed." : res.errors.front());
            std::string name = res.imported.front().name;
            return [this, name, replace]() {
                if (replace) {
                    push_state_i18n("status_mod_replaced", {{"name", name}}, "Replaced '" + name + "' (load order and settings kept).", "ok");
                } else {
                    push_state_i18n("status_imported_one", {{"name", name}}, "Imported '" + name + "' — switch it on to use it.", "ok");
                }
            };
        };
        enqueue_job(std::move(job));
    }

    void send_mod_details(const std::string& id) {
        Job job;
        job.refresh = false;
        job.work = [this, id](gtmf::ModManager& m) -> JobDone {
            const gtmf::ModRecord rec = m.get_mod(id);
            const auto files = m.list_mod_files(id);
            return [this, rec, files]() {
                json arr = json::array();
                uint64_t total = 0;
                for (const auto& f : files) {
                    total += f.size;
                    if (f.is_config || arr.size() < 400) arr.push_back({{"path", f.path}, {"size", f.size}, {"config", f.is_config}});
                }
                std::string description = rec.description, notes, tag;
                std::string url = rec.source_repo.empty() ? "" : "https://github.com/" + rec.source_repo;
                {
                    std::lock_guard<std::mutex> lk(catalog_mtx);
                    if (const auto* c = gtmf::updater::find_catalog_entry_for_mod(catalog_entries, rec.id, rec.source_repo)) {
                        if (description.empty()) description = c->description;
                        notes = c->release_notes;
                        tag = c->latest_tag;
                        if (url.empty()) url = "https://github.com/" + c->repo;
                    }
                }
                post_json({{"type", "mod_details"}, {"data", {
                    {"id", rec.id}, {"description", description}, {"added_at", rec.added_at},
                    {"files", arr}, {"file_count", files.size()}, {"total_size", total},
                    {"notes", notes}, {"notes_tag", tag}, {"url", url},
                }}});
            };
        };
        enqueue_job(std::move(job));
    }

    void handle_message(const std::string& msg_json, ICoreWebView2WebMessageReceivedEventArgs* args) {
        try {
            json req = json::parse(msg_json);
            std::string cmd = req.value("cmd", "");

            if (cmd == "init") {
                if (manager) {
                    enqueue_refresh([this]() {
                        push_state_i18n("status_ready_verified", {}, "Ready. Game installation verified.", "info");
                        if (!snap.mods.empty()) start_fetch_catalog(false);
                    });
                } else {
                    push_state_i18n("status_select_game_start", {}, "Select your Graviteam Tactics folder to get started.", "info");
                }
                start_update_check(false);
                return;
            }
            if (cmd == "set_language") {
                std::string lang = req.value("lang", "auto");
                if (gtmf::is_valid_language_pref(lang)) {
                    language_pref = lang;
                    save_config();
                    push_state_i18n("status_lang_updated", {}, "Language updated.", "ok");
                }
                return;
            }
            if (cmd == "set_theme") {
                light_theme = req.value("theme", "dark") == "light";
                save_config();
                apply_window_theme();
                push_state();
                return;
            }
            if (cmd == "check_update") {
                push_state_i18n("status_checking_app_update", {}, "Checking GitHub for updates...", "info");
                start_update_check(true);
                return;
            }
            if (cmd == "apply_update") {
                if (jobs_active()) {
                    push_state_i18n("status_wait_files", {}, "Wait for the current file changes to finish.", "warn");
                    return;
                }
                start_apply_update();
                return;
            }
            if (cmd == "open_release_notes") {
                std::string url;
                {
                    std::lock_guard<std::mutex> lk(update_mtx);
                    url = update_info.html_url;
                }
                if (url.empty()) url = std::string("https://github.com/") + gtmf::kGitHubRepo + "/releases";
                std::wstring wurl = utf8_to_wide(url);
                ShellExecuteW(hwnd, L"open", wurl.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                return;
            }
            if (cmd == "set_crash_opt_in") {
                crash_reporting_opt_in = req.value("enabled", false);
                save_config();
                if (crash_reporting_opt_in) {
                    push_state_i18n("status_crash_optin_on", {}, "Opt-in crash & Co-op reporting enabled.", "ok");
                } else {
                    push_state_i18n("status_crash_optin_off", {}, "Crash reporting set to ask before sending.", "ok");
                }
                return;
            }
            if (cmd == "set_crash_alerts") {
                crash_alerts_enabled = req.value("enabled", true);
                if (!crash_alerts_enabled) pending_incident = {};
                save_config();
                if (crash_alerts_enabled) {
                    push_state_i18n("status_crash_alerts_on", {}, "Post-session crash & Co-op desync alerts enabled.", "ok");
                } else {
                    push_state_i18n("status_crash_alerts_off", {}, "Post-session crash & desync alerts muted.", "ok");
                }
                return;
            }
            if (cmd == "dismiss_incident") {
                pending_incident = {};
                push_state();
                return;
            }
            if (cmd == "preview_crash_report") {
                if (game_dir.empty()) return;
                auto built = gtmf::crash::build_crash_report(game_dir, make_crash_request(req));
                json files_arr = json::array();
                for (const auto& f : built.files) {
                    files_arr.push_back({
                        {"archive_path", f.archive_path},
                        {"category", f.category},
                        {"description", f.description},
                        {"size_bytes", f.size_bytes},
                        {"is_binary_dump", f.is_binary_dump},
                        {"scrubbed", f.scrubbed},
                    });
                }
                json msg = {
                    {"type", "crash_preview"},
                    {"data", {
                        {"files", files_arr},
                        {"total_bytes", built.total_uncompressed_bytes},
                        {"zip_bytes_size", built.zip_bytes.size()},
                        {"minidump_available", built.minidump_available},
                        {"minidump_name", built.minidump_name},
                        {"minidump_size", built.minidump_size},
                        {"minidump_omitted_for_size", built.minidump_omitted_for_size},
                        {"headline", built.headline},
                    }},
                };
                if (webview) {
                    std::wstring wjson = utf8_to_wide(msg.dump());
                    webview->PostWebMessageAsJson(wjson.c_str());
                }
                return;
            }
            if (cmd == "save_crash_bundle") {
                if (game_dir.empty()) {
                    push_state_i18n("status_select_game_first", {}, "Select your game folder first.", "warn");
                    return;
                }
                auto built = gtmf::crash::build_crash_report(game_dir, make_crash_request(req));
                std::wstring def_name = utf8_to_wide("gtmf_report_" + built.report_id + ".zip");
                auto dst = save_zip_dialog(hwnd, def_name);
                if (!dst.empty()) {
                    std::ofstream out(dst, std::ios::binary | std::ios::trunc);
                    if (!out) {
                        push_state_i18n("status_crash_write_err", {}, "Could not write diagnostic .zip to selected path.", "error");
                        return;
                    }
                    out.write(reinterpret_cast<const char*>(built.zip_bytes.data()),
                              static_cast<std::streamsize>(built.zip_bytes.size()));
                    out.close();
                    pending_incident = {};
                    push_state_i18n("status_crash_saved", {{"id", built.report_id}}, "Saved privacy-scrubbed diagnostic bundle (" + built.report_id + ").", "ok");
                }
                return;
            }
            if (cmd == "send_crash_report") {
                bool consent = req.value("consent_given", false);
                if (!crash_reporting_opt_in && !consent) {
                    push_state_i18n("status_crash_need_consent", {}, "Please check the opt-in consent box before sending a report.", "warn");
                    return;
                }
                if (consent && !crash_reporting_opt_in) {
                    crash_reporting_opt_in = true;
                    save_config();
                }
                start_crash_upload(req);
                return;
            }
            if (cmd == "open_url") {
                std::string url = req.value("url", "");
                if (url.rfind("https://github.com/", 0) == 0) {
                    std::wstring wurl = utf8_to_wide(url);
                    ShellExecuteW(hwnd, L"open", wurl.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                }
                return;
            }
            if (cmd == "fetch_catalog") {
                bool force = req.value("force", false);
                if (force) {
                    if (catalog_installing.load() || batch_updating) {
                        push_state_i18n("status_wait_download", {}, "Wait for the current mod download/update to finish.", "warn");
                        return;
                    }
                    catalog_manual_refresh.store(true);
                    push_state_i18n("status_checking_releases", {}, "Checking GitHub releases...", "info");
                }
                start_fetch_catalog(force);
                return;
            }
            if (cmd == "install_github_mod") {
                start_github_install(req.at("repo").get<std::string>(), req.value("id", ""));
                return;
            }
            if (cmd == "cancel_download") {
                cancel_download();
                return;
            }
            if (cmd == "update_all_mods") {
                start_update_all();
                return;
            }
            if (cmd == "refresh") {
                if (catalog_installing.load() || batch_updating) {
                    push_state_i18n("status_wait_download", {}, "Wait for the current mod download/update to finish.", "warn");
                    return;
                }
                catalog_manual_refresh.store(true);
                push_state_i18n("status_checking_mod_updates", {}, "Checking for mod updates...", "info");
                if (manager) enqueue_refresh([this]() { push_state(); });
                start_fetch_catalog(true);
                return;
            }
            if (catalog_installing.load() || batch_updating || update_applying.load()) {
                if (cmd == "toggle" || cmd == "repair" || cmd == "move_before" || cmd == "remove" ||
                    cmd == "adopt_all" || cmd == "add_archive" || cmd == "add_folder" ||
                    cmd == "drop" || cmd == "resolve_import" || cmd == "restore_vanilla" || cmd == "apply_preset" ||
                    cmd == "pick_store_dir" || cmd == "reset_store_dir" || cmd == "set_auto_merge" ||
                    cmd == "launch_game" || cmd == "pick_game_dir") {
                    push_state_i18n("status_wait_download", {}, "Wait for the current mod download/update to finish.", "warn");
                    return;
                }
            }
            // These replace or start something that must not overlap with file changes
            if (jobs_active() && (cmd == "pick_game_dir" || cmd == "launch_game")) {
                push_state_i18n("status_wait_files", {}, "Wait for the current file changes to finish.", "warn");
                return;
            }
            if (cmd == "pick_game_dir") {
                auto picked = pick_folder_dialog(hwnd, L"Select Graviteam Tactics Game Folder (containing starter_x64.exe)");
                if (!picked.empty()) {
                    if (jobs_active()) { // started while the dialog was open
                        push_state_i18n("status_wait_files", {}, "Wait for the current file changes to finish.", "warn");
                        return;
                    }
                    set_game_dir(picked);
                    enqueue_refresh([this]() {
                        push_state_i18n("status_switched_game", {{"dir", game_dir.u8string()}}, "Switched game folder: " + game_dir.u8string(), "ok");
                    });
                }
                return;
            }
            if (!manager) {
                push_state_i18n("status_select_game_first", {}, "Please select your game folder first.", "warn");
                return;
            }

            // Runs `work` on the worker thread with the given progress label
            auto run = [this](const char* key, json params, std::function<JobDone(gtmf::ModManager&)> work) {
                Job job;
                job.key = key;
                job.params = std::move(params);
                job.work = std::move(work);
                enqueue_job(std::move(job));
            };

            if (cmd == "export_loadout") {
                std::string label = req.value("label", "");
                Job job;
                job.refresh = false;
                job.work = [this, label](gtmf::ModManager& m) -> JobDone {
                    std::string code = m.export_loadout_code(label);
                    size_t n = 0;
                    for (const auto& mod : m.mods()) if (mod.enabled) ++n;
                    return [this, code, n]() {
                        copy_utf8_to_clipboard(hwnd, code);
                        json msg = {{"type", "loadout_exported"}, {"data", {{"code", code}, {"count", n}}}};
                        if (webview) webview->PostWebMessageAsJson(utf8_to_wide(msg.dump()).c_str());
                        push_state_i18n("status_loadout_copied", {{"n", n}},
                            "Copied Co-op loadout code (" + std::to_string(n) + " enabled mod(s)) to clipboard.", "ok");
                    };
                };
                enqueue_job(std::move(job));
                return;
            }
            if (cmd == "preview_loadout") {
                std::string raw = req.value("code", "");
                Job job;
                job.refresh = false;
                job.work = [this, raw](gtmf::ModManager& m) -> JobDone {
                    json data;
                    try {
                        auto spec = gtmf::ModManager::parse_loadout_code(raw);
                        auto diff = m.analyze_loadout(spec);
                        json j_matched = json::array();
                        for (const auto& id : diff.matched_ids) {
                            j_matched.push_back({{"id", id}, {"name", m.get_mod(id).name}});
                        }
                        json j_inst = json::array();
                        for (const auto& e : diff.missing_installable) {
                            j_inst.push_back({{"id", e.id}, {"name", e.name}, {"repo", e.source_repo}, {"ver", e.version}});
                        }
                        json j_man = json::array();
                        for (const auto& e : diff.missing_manual) {
                            j_man.push_back({{"id", e.id}, {"name", e.name}, {"ver", e.version}});
                        }
                        data = {
                            {"ok", true},
                            {"name", spec.name},
                            {"total", spec.mods.size()},
                            {"matched", std::move(j_matched)},
                            {"missing_installable", std::move(j_inst)},
                            {"missing_manual", std::move(j_man)},
                        };
                    } catch (const std::exception& ex) {
                        data = {{"ok", false}, {"error", ex.what()}};
                    }
                    return [this, data = std::move(data)]() {
                        json msg = {{"type", "loadout_preview"}, {"data", data}};
                        if (webview) webview->PostWebMessageAsJson(utf8_to_wide(msg.dump()).c_str());
                    };
                };
                enqueue_job(std::move(job));
                return;
            }
            if (cmd == "apply_loadout") {
                std::string raw = req.value("code", "");
                bool install_missing = req.value("install_missing", false);
                std::string preset_name = req.value("preset_name", "");
                if (jobs_active() || catalog_installing.load() || batch_updating) {
                    push_state_i18n("status_wait_download", {}, "Wait for the current mod download/update to finish.", "warn");
                    return;
                }
                gtmf::LoadoutSpec spec;
                try {
                    spec = gtmf::ModManager::parse_loadout_code(raw);
                } catch (const std::exception& ex) {
                    push_state(ex.what(), "error");
                    return;
                }
                run("job_applying_loadout", {}, [this, spec = std::move(spec), install_missing, preset_name](gtmf::ModManager& m) mutable -> JobDone {
                    auto diff = m.analyze_loadout(spec);
                    if (install_missing && !diff.missing_installable.empty()) {
                        std::vector<gtmf::updater::CatalogModEntry> catalog_snap;
                        {
                            std::lock_guard<std::mutex> lk(catalog_mtx);
                            catalog_snap = catalog_entries;
                        }
                        std::vector<gtmf::updater::PendingModUpdate> q;
                        for (const auto& e : diff.missing_installable) {
                            gtmf::updater::CatalogModEntry cat;
                            cat.id = e.id;
                            cat.name = e.name;
                            cat.repo = e.source_repo;
                            cat.kind = e.kind;
                            for (const auto& ce : catalog_snap) {
                                if (_stricmp(ce.repo.c_str(), e.source_repo.c_str()) == 0) {
                                    cat = ce;
                                    break;
                                }
                            }
                            q.push_back({e.id, e.name, std::move(cat)});
                        }
                        return [this, q = std::move(q), spec = std::move(spec), preset_name]() mutable {
                            pending_loadout.active = true;
                            pending_loadout.spec = std::move(spec);
                            pending_loadout.preset_name = std::move(preset_name);
                            batch_queue = std::move(q);
                            batch_updating = true;
                            batch_index = 0;
                            batch_succeeded = 0;
                            batch_failed_names.clear();
                            batch_last_error.clear();
                            start_next_batch_update();
                        };
                    }
                    m.apply_loadout_order(diff.matched_ids, preset_name);
                    size_t applied_n = diff.matched_ids.size();
                    size_t manual_n = diff.missing_manual.size() + diff.missing_installable.size();
                    return [this, applied_n, manual_n]() {
                        if (manual_n == 0) {
                            push_state_i18n("status_loadout_applied", {{"n", applied_n}},
                                "Applied Co-op loadout (" + std::to_string(applied_n) + " mod(s) enabled in exact order).", "ok");
                        } else {
                            push_state_i18n("status_loadout_partial", {{"n", applied_n}, {"missing", manual_n}},
                                "Applied " + std::to_string(applied_n) + " mod(s); " + std::to_string(manual_n) + " mod(s) still missing.", "warn");
                        }
                    };
                });
                return;
            }
            if (cmd == "toggle") {
                std::string id = req.at("id").get<std::string>();
                bool on = false;
                for (const auto& m : snap.mods) on = on || (m.id == id && m.enabled);
                run(on ? "job_disabling" : "job_enabling", {{"name", mod_name(id)}}, [this, id](gtmf::ModManager& m) -> JobDone {
                    auto rec = m.toggle_mod(id);
                    return [this, rec]() {
                        if (rec.enabled) {
                            push_state_i18n("status_mod_enabled", {{"name", rec.name}}, "Enabled '" + rec.name + "'.", "ok");
                        } else {
                            push_state_i18n("status_mod_disabled", {{"name", rec.name}}, "Disabled '" + rec.name + "' (cleanly removed from game folder).", "ok");
                        }
                    };
                });
            } else if (cmd == "repair") {
                std::string id = req.at("id").get<std::string>();
                run("job_repairing", {{"name", mod_name(id)}}, [this, id](gtmf::ModManager& m) -> JobDone {
                    std::string name = m.repair_mod(id).name;
                    return [this, name]() { push_state_i18n("status_mod_repaired", {{"name", name}}, "Repaired & synced '" + name + "'.", "ok"); };
                });
            } else if (cmd == "move_before") {
                std::string id = req.at("id").get<std::string>();
                std::string before = req.value("before", "");
                run("job_working", {}, [this, id, before](gtmf::ModManager& m) -> JobDone {
                    bool moved = m.move_mod_before(id, before);
                    std::string name = m.get_mod(id).name;
                    return [this, moved, name]() {
                        if (moved) push_state_i18n("status_mod_moved", {{"name", name}}, "Updated load order for '" + name + "'.", "ok");
                        else push_state();
                    };
                });
            } else if (cmd == "remove") {
                std::string id = req.at("id").get<std::string>();
                run("job_removing", {{"name", mod_name(id)}}, [this, id](gtmf::ModManager& m) -> JobDone {
                    std::string name = m.get_mod(id).name;
                    m.remove_mod(id);
                    return [this, name]() { push_state_i18n("status_mod_removed", {{"name", name}}, "Removed '" + name + "'.", "ok"); };
                });
            } else if (cmd == "mod_details") {
                send_mod_details(req.at("id").get<std::string>());
            } else if (cmd == "open_mod_dir" || cmd == "edit_config") {
                std::string id = req.at("id").get<std::string>();
                std::string file = req.value("file", "");
                bool edit = cmd == "edit_config";
                Job job;
                job.refresh = false;
                job.work = [this, id, file, edit](gtmf::ModManager& m) -> JobDone {
                    fs::path p = edit ? m.config_file_path(id, file) : m.mod_browse_dir(id);
                    return [this, p, edit]() {
                        if (edit) {
                            std::wstring arg = L"\"" + p.wstring() + L"\"";
                            ShellExecuteW(hwnd, L"open", L"notepad.exe", arg.c_str(), nullptr, SW_SHOWNORMAL);
                        } else {
                            ShellExecuteW(hwnd, L"open", p.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                        }
                    };
                };
                enqueue_job(std::move(job));
            } else if (cmd == "read_ini_config") {
                std::string id = req.at("id").get<std::string>();
                std::string file = req.at("file").get<std::string>();
                Job job;
                job.refresh = false;
                job.work = [this, id, file](gtmf::ModManager& m) -> JobDone {
                    std::string mod_name = m.get_mod(id).name;
                    fs::path p = m.config_file_path(id, file);
                    std::ifstream f(p, std::ios::binary);
                    if (!f) throw gtmf::ModManagerError("Could not read settings file: " + file);
                    std::string content((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
                    gtmf::ini::IniDocument doc = gtmf::ini::parse_ini(content);
                    json sections = json::array();
                    for (const auto& sec : doc.sections) {
                        json fields = json::array();
                        for (const auto& fld : sec.fields) {
                            fields.push_back({
                                {"section", fld.section},
                                {"key", fld.key},
                                {"value", fld.value},
                                {"comment", fld.comment},
                                {"control_type", fld.control_type}
                            });
                        }
                        sections.push_back({
                            {"name", sec.name},
                            {"fields", std::move(fields)}
                        });
                    }
                    json payload = {
                        {"id", id},
                        {"mod_name", mod_name},
                        {"file", file},
                        {"sections", std::move(sections)}
                    };
                    return [this, payload = std::move(payload)]() {
                        post_json({{"type", "ini_config"}, {"data", payload}});
                    };
                };
                enqueue_job(std::move(job));
            } else if (cmd == "save_ini_config") {
                std::string id = req.at("id").get<std::string>();
                std::string file = req.at("file").get<std::string>();
                std::vector<gtmf::ini::IniUpdate> updates;
                if (req.contains("updates") && req["updates"].is_array()) {
                    for (const auto& u : req["updates"]) {
                        updates.push_back({
                            u.value("section", ""),
                            u.at("key").get<std::string>(),
                            u.value("value", "")
                        });
                    }
                }
                run("job_saving", {{"name", file}}, [this, id, file, updates = std::move(updates)](gtmf::ModManager& m) -> JobDone {
                    m.save_config_file_updates(id, file, updates);
                    return [this, id, file]() {
                        post_json({{"type", "ini_saved"}, {"data", {{"id", id}, {"file", file}}}});
                        push_state_i18n("status_ini_saved", {{"file", file}}, "Saved settings to '" + file + "'.", "ok");
                    };
                });
            } else if (cmd == "adopt_all") {
                run("job_importing", {}, [this](gtmf::ModManager& m) -> JobDone {
                    size_t n = m.adopt_all_detected().size();
                    return [this, n]() { push_state_i18n("status_adopted", {{"n", n}}, "Now tracking " + std::to_string(n) + " installed mod(s).", "ok"); };
                });
            } else if (cmd == "add_archive") {
                auto files = pick_archives_dialog(hwnd);
                import_paths(std::vector<fs::path>(files.begin(), files.end()));
            } else if (cmd == "add_folder") {
                auto folder = pick_folder_dialog(hwnd, L"Select Mod Folder");
                if (!folder.empty()) import_paths({folder});
            } else if (cmd == "drop") {
                ICoreWebView2WebMessageReceivedEventArgs2* args2 = nullptr;
                if (SUCCEEDED(args->QueryInterface(IID_PPV_ARGS(&args2))) && args2) {
                    ICoreWebView2ObjectCollectionView* objs = nullptr;
                    if (SUCCEEDED(args2->get_AdditionalObjects(&objs)) && objs) {
                        UINT count = 0;
                        objs->get_Count(&count);
                        std::vector<fs::path> dropped;
                        for (UINT i = 0; i < count; ++i) {
                            IUnknown* unk = nullptr;
                            if (SUCCEEDED(objs->GetValueAtIndex(i, &unk)) && unk) {
                                ICoreWebView2File* wvfile = nullptr;
                                if (SUCCEEDED(unk->QueryInterface(IID_PPV_ARGS(&wvfile))) && wvfile) {
                                    LPWSTR path_ptr = nullptr;
                                    if (SUCCEEDED(wvfile->get_Path(&path_ptr)) && path_ptr) {
                                        dropped.emplace_back(path_ptr);
                                        CoTaskMemFree(path_ptr);
                                    }
                                    wvfile->Release();
                                }
                                unk->Release();
                            }
                        }
                        objs->Release();
                        import_paths(dropped);
                    }
                    args2->Release();
                }
            } else if (cmd == "resolve_import") {
                resolve_import(req.at("token").get<uint64_t>(), req.value("choice", "skip"));
            } else if (cmd == "restore_vanilla") {
                run("job_vanilla", {}, [this](gtmf::ModManager& m) -> JobDone {
                    int n = m.disable_all_mods();
                    return [this, n]() {
                        push_state_i18n("status_vanilla_restored", {{"n", n}}, "Restored clean vanilla (" + std::to_string(n) + " mod(s) disabled, paths.cfgpack reset).", "ok");
                    };
                });
            } else if (cmd == "save_preset") {
                std::string name = req.at("name").get<std::string>();
                run("", {}, [this, name](gtmf::ModManager& m) -> JobDone {
                    m.save_preset(name);
                    return [this, name]() { push_state_i18n("status_preset_saved", {{"name", name}}, "Saved preset '" + name + "'.", "ok"); };
                });
            } else if (cmd == "apply_preset") {
                std::string name = req.at("name").get<std::string>();
                run("job_preset", {{"name", name}}, [this, name](gtmf::ModManager& m) -> JobDone {
                    auto missing = m.apply_preset(name);
                    return [this, name, missing]() {
                        if (missing.empty()) {
                            push_state_i18n("status_preset_applied", {{"name", name}}, "Applied preset '" + name + "'.", "ok");
                            return;
                        }
                        std::string names;
                        for (const auto& id : missing) names += (names.empty() ? "" : ", ") + catalog_name_for(id);
                        push_state_i18n(
                            "status_preset_applied_missing", {{"name", name}, {"missing", names}},
                            "Applied preset '" + name + "', but these mods are no longer installed: " + names + ".", "warn"
                        );
                    };
                });
            } else if (cmd == "delete_preset") {
                std::string name = req.at("name").get<std::string>();
                run("", {}, [this, name](gtmf::ModManager& m) -> JobDone {
                    m.delete_preset(name);
                    return [this, name]() { push_state_i18n("status_preset_deleted", {{"name", name}}, "Deleted preset '" + name + "'.", "ok"); };
                });
            } else if (cmd == "open_game_dir") {
                ShellExecuteW(hwnd, L"open", game_dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            } else if (cmd == "open_store_dir") {
                fs::path sd = snap.valid ? snap.store_dir : default_store_dir();
                fs::create_directories(sd);
                ShellExecuteW(hwnd, L"open", sd.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            } else if (cmd == "pick_store_dir") {
                auto picked = pick_folder_dialog(hwnd, L"Select Mod Storage / Staging Folder (outside game folder)");
                if (!picked.empty()) {
                    run("job_moving_store", {}, [this, picked](gtmf::ModManager& m) -> JobDone {
                        auto res = m.migrate_store(picked);
                        return [this, res]() {
                            std::string dir = res.new_store_dir.u8string();
                            custom_store_dirs[steam_app_id] = dir;
                            save_config();
                            if (res.connected_existing) {
                                push_state_i18n("status_store_connected", {{"dir", dir}}, "Connected to existing mod library at " + dir, "ok");
                            } else {
                                push_state_i18n("status_store_moved", {{"dir", dir}}, "Moved mod storage & backups to " + dir, "ok");
                            }
                        };
                    });
                }
            } else if (cmd == "reset_store_dir") {
                fs::path def = default_store_dir();
                run("job_moving_store", {}, [this, def](gtmf::ModManager& m) -> JobDone {
                    auto res = m.migrate_store(def);
                    return [this, res]() {
                        custom_store_dirs.erase(steam_app_id);
                        save_config();
                        push_state_i18n("status_store_reset", {{"dir", res.new_store_dir.u8string()}}, "Reset mod storage to default: " + res.new_store_dir.u8string(), "ok");
                    };
                });
            } else if (cmd == "set_auto_merge") {
                bool on = req.at("enabled").get<bool>();
                run("job_working", {}, [this, on](gtmf::ModManager& m) -> JobDone {
                    m.set_auto_merge_enabled(on);
                    size_t n = m.merged_tables().size();
                    return [this, on, n]() {
                        if (on) {
                            push_state_i18n("status_automerge_on", {{"n", n}}, "Auto-Merge enabled (" + std::to_string(n) + " shared table(s) merged).", "ok");
                        } else {
                            push_state_i18n("status_automerge_off", {}, "Auto-Merge disabled (standard top-priority override active).", "ok");
                        }
                    };
                });
            } else if (cmd == "force_stop_game") {
                int killed = gtmf::proc::terminate_game_processes();
                last_running = gtmf::proc::get_running_game_processes();
                if (killed > 0) {
                    push_state_i18n("status_force_stopped", {{"n", killed}}, "Force-stopped " + std::to_string(killed) + " game process(es). Ready to manage mods.", "ok");
                } else {
                    push_state_i18n("status_no_running_procs", {}, "No running game processes found.", "info");
                }
            } else if (cmd == "launch_game") {
                // Prefer Steam URI so Steam Overlay & Cloud Saves work; fallback to starter_x64.exe
                std::wstring uri = L"steam://rungameid/" + utf8_to_wide(steam_app_id);
                HINSTANCE h = ShellExecuteW(hwnd, L"open", uri.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                if (reinterpret_cast<INT_PTR>(h) <= 32) {
                    fs::path exe = game_dir / L"starter_x64.exe";
                    ShellExecuteW(hwnd, L"open", exe.c_str(), nullptr, game_dir.c_str(), SW_SHOWNORMAL);
                }
                push_state_i18n("status_launching", {{"title", game_title}}, "Launching " + game_title + "...", "ok");
            }
        } catch (const gtmf::GameRunningError& ex) {
            push_state(ex.what(), "error");
        } catch (const gtmf::FileCollisionError& ex) {
            push_state(ex.what(), "error");
        } catch (const std::exception& ex) {
            push_state(ex.what(), "error");
        }
    }

    void resize_webview() {
        if (!controller || !hwnd) return;
        RECT rc = {};
        GetClientRect(hwnd, &rc);
        controller->put_Bounds(rc);
    }

    void poll_game_state() {
        auto running = gtmf::proc::get_running_game_processes();
        bool is_running = !running.empty();
        bool changed = (running != last_running);

        if (!game_was_running && is_running && !game_dir.empty()) {
            has_session_run = true;
            session_baseline = gtmf::crash::capture_session_baseline(game_dir);
            pending_incident = {};
            changed = true;
        } else if (game_was_running && !is_running && !game_dir.empty() && crash_alerts_enabled) {
            auto inc = gtmf::crash::detect_session_incident(game_dir, session_baseline);
            if (inc.detected) {
                pending_incident = std::move(inc);
                changed = true;
            }
        }
        const bool game_closed = game_was_running && !is_running;
        game_was_running = is_running;

        if (changed) {
            last_running = running;
            push_state();
            if (game_closed && manager) enqueue_refresh([this]() { push_state(); }); // files may have changed
        }
    }
};

AppHost* g_host = nullptr;

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    switch (msg) {
        case WM_SIZE:
            if (g_host) g_host->resize_webview();
            return 0;
        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lparam);
            mmi->ptMinTrackSize.x = 800;
            mmi->ptMinTrackSize.y = 500;
            return 0;
        }
        case WM_TIMER:
            if (wparam == kTimerPollGame && g_host) g_host->poll_game_state();
            return 0;
        case kMsgUpdateChecked:
            if (g_host) {
                gtmf::updater::ReleaseInfo snap;
                {
                    std::lock_guard<std::mutex> lk(g_host->update_mtx);
                    snap = g_host->update_info;
                }
                if (snap.update_available) {
                    g_host->push_state_i18n("status_app_update_avail", {{"tag", snap.tag_name}}, "Update " + snap.tag_name + " is available!", "ok");
                } else if (g_host->update_manual_check) {
                    if (!snap.error.empty()) {
                        g_host->push_state_i18n("status_app_update_failed", {{"err", snap.error}}, "Update check failed: " + snap.error, "warn");
                    } else {
                        g_host->push_state_i18n("status_app_latest", {{"ver", gtmf::kAppVersion}}, std::string("You are on the latest version (v") + gtmf::kAppVersion + ").", "ok");
                    }
                }
            }
            return 0;
        case kMsgUpdateStatus:
            if (g_host) {
                std::string msg;
                {
                    std::lock_guard<std::mutex> lk(g_host->update_mtx);
                    msg = g_host->pending_update_status;
                }
                g_host->push_state(msg, "info");
            }
            return 0;
        case kMsgUpdateDone:
            if (g_host) {
                gtmf::updater::ApplyResult res;
                std::string url;
                {
                    std::lock_guard<std::mutex> lk(g_host->update_mtx);
                    res = g_host->update_apply_res;
                    url = g_host->update_info.html_url;
                }
                if (res.ok) {
                    PostMessageW(hwnd, WM_CLOSE, 0, 0);
                } else {
                    if (res.open_in_browser && !url.empty()) {
                        std::wstring wurl = utf8_to_wide(url);
                        ShellExecuteW(hwnd, L"open", wurl.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                    }
                    g_host->push_state(res.error.empty() ? "Update failed." : res.error, "error");
                }
            }
            return 0;
        case kMsgCatalogLoaded:
            if (g_host) {
                if (g_host->catalog_manual_refresh.exchange(false)) {
                    int updates = 0;
                    int errors = 0;
                    {
                        std::lock_guard<std::mutex> lk(g_host->catalog_mtx);
                        for (const auto& c : g_host->catalog_entries) {
                            if (!c.error.empty()) ++errors;
                        }
                        {
                            for (const auto& m : g_host->snap.mods) {
                                if (const auto* c = gtmf::updater::find_catalog_entry_for_mod(g_host->catalog_entries, m.id, m.source_repo)) {
                                    if (!c->latest_tag.empty() && !c->asset_url.empty() &&
                                        gtmf::updater::is_mod_update_available(m.installed_tag, m.version, m.source_note, c->latest_tag)) {
                                        ++updates;
                                    }
                                }
                            }
                        }
                    }
                    if (updates > 0) {
                        g_host->push_state_i18n(
                            "status_catalog_updates",
                            {{"n", updates}},
                            "Checked GitHub — " + std::to_string(updates) + (updates == 1 ? " mod update available." : " mod updates available."),
                            "ok"
                        );
                    } else if (errors > 0) {
                        g_host->push_state_i18n("status_catalog_partial_err", {}, "Mod list refreshed (some GitHub update checks failed).", "warn");
                    } else {
                        g_host->push_state_i18n("status_catalog_all_current", {}, "Mod list refreshed — all tracked mods are up to date.", "ok");
                    }
                } else {
                    g_host->push_state();
                }
            }
            return 0;
        case kMsgDownloadProgress:
            if (g_host && static_cast<uint64_t>(wparam) == g_host->download_seq.load()) g_host->push_download_progress();
            return 0;
        case kMsgCatalogInstallDone:
            if (g_host) {
                AppHost::PendingGitHubInstall res;
                {
                    std::lock_guard<std::mutex> lk(g_host->catalog_mtx);
                    res = std::move(g_host->pending_gh_install);
                    g_host->pending_gh_install = {};
                    if (res.seq != g_host->download_seq.load()) { // cancelled after the download finished
                        std::error_code rm_ec;
                        if (!res.temp_zip.empty()) fs::remove(res.temp_zip, rm_ec);
                        return 0;
                    }
                }
                g_host->install_download(res);
            }
            return 0;
        case kMsgCrashUploadDone:
            if (g_host) {
                gtmf::crash::UploadResult res;
                {
                    std::lock_guard<std::mutex> lk(g_host->crash_mtx);
                    res = std::move(g_host->pending_upload_result);
                }
                g_host->crash_uploading.store(false);
                if (res.ok) {
                    g_host->pending_incident = {};
                    g_host->last_report_id = res.report_id;
                }
                if (g_host->webview) {
                    json msg = {
                        {"type", "crash_upload_result"},
                        {"data", {
                            {"ok", res.ok},
                            {"report_id", res.report_id},
                            {"error", res.error},
                        }},
                    };
                    std::wstring wjson = utf8_to_wide(msg.dump());
                    g_host->webview->PostWebMessageAsJson(wjson.c_str());
                }
                if (res.ok) {
                    g_host->push_state_i18n("status_crash_sent", {{"id", res.report_id}}, "Report sent (" + res.report_id + "). Thank you!", "ok");
                } else {
                    g_host->push_state(res.error.empty() ? "Crash report upload failed." : res.error, "error");
                }
            }
            return 0;
        case kMsgJobDone:
            if (g_host) g_host->finish_job();
            return 0;
        case WM_CLOSE:
            if (g_host && !g_host->request_close()) return 0;
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            KillTimer(hwnd, kTimerPollGame);
            PostQuitMessage(0);
            return 0;
        default:
            return DefWindowProcW(hwnd, msg, wparam, lparam);
    }
}

} // namespace

int WINAPI wWinMain(HINSTANCE hinst, HINSTANCE, LPWSTR cmdline, int show) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    SetCurrentProcessExplicitAppUserModelID(L"PropstDesign.GTMFModManager");
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    gtmf::updater::cleanup_old_binary(get_exe_path());

    // Optional CLI argument: custom game directory path
    std::wstring cli_arg;
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv && argc >= 2) {
        cli_arg = argv[1];
    }
    if (argv) LocalFree(argv);

    AppHost host;
    g_host = &host;
    host.init_paths(cli_arg);

    HICON hIconBig = static_cast<HICON>(LoadImageW(hinst, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
        GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR));
    HICON hIconSmall = static_cast<HICON>(LoadImageW(hinst, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hinst;
    wc.hIcon = hIconBig;
    wc.hIconSm = hIconSmall;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = CreateSolidBrush(host.light_theme ? RGB(251, 251, 250) : RGB(28, 29, 32));
    wc.lpszClassName = L"GTMFModManagerWnd";
    RegisterClassExW(&wc);

    // Compute DPI-scaled centered initial window size (940x640 logical px)
    UINT dpi = GetDpiForSystem();
    int w = MulDiv(940, dpi, 96);
    int h = MulDiv(640, dpi, 96);
    int sw = GetSystemMetrics(SM_CXSCREEN);
    int sh = GetSystemMetrics(SM_CYSCREEN);
    int x = (sw - w) / 2;
    int y = (sh - h) / 2;

    host.hwnd = CreateWindowExW(
        0, wc.lpszClassName, L"GTMF Mod Manager",
        WS_OVERLAPPEDWINDOW, x, y, w, h, nullptr, nullptr, hinst, nullptr
    );
    host.apply_window_theme();

    ShowWindow(host.hwnd, show);
    UpdateWindow(host.hwnd);
    SetTimer(host.hwnd, kTimerPollGame, 2000, nullptr);

    // Initialize WebView2 with userDataFolder in %LOCALAPPDATA%\GTMF-Mod-Manager\webview2_cache
    fs::path wv_cache = host.app_data_dir / L"webview2_cache";
    fs::create_directories(wv_cache);

    auto env_handler = new EnvCompletedHandler([&host](HRESULT res, ICoreWebView2Environment* env) -> HRESULT {
        if (FAILED(res) || !env) {
            MessageBoxW(
                host.hwnd,
                L"Microsoft Edge WebView2 Runtime is required.\nDownload from https://developer.microsoft.com/en-us/microsoft-edge/webview2/",
                L"GTMF Mod Manager",
                MB_OK | MB_ICONERROR
            );
            PostQuitMessage(1);
            return res;
        }
        auto ctrl_handler = new CtrlCompletedHandler([&host](HRESULT cres, ICoreWebView2Controller* ctrl) -> HRESULT {
            if (FAILED(cres) || !ctrl) return cres;
            host.controller = ctrl;
            host.controller->AddRef();
            host.controller->get_CoreWebView2(&host.webview);

            host.apply_window_theme(); // so there is no flash before the first paint

            // Lock down browser chrome (no context menu / status bar / zoom quirks)
            ICoreWebView2Settings* settings = nullptr;
            if (SUCCEEDED(host.webview->get_Settings(&settings)) && settings) {
                settings->put_AreDefaultContextMenusEnabled(FALSE);
                settings->put_IsStatusBarEnabled(FALSE);
                settings->put_IsZoomControlEnabled(FALSE);
                settings->put_AreDevToolsEnabled(FALSE);
                settings->Release();
            }

            EventRegistrationToken tok = {};
            auto msg_handler = new WebMsgHandler([&host](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
                LPWSTR raw = nullptr;
                if (SUCCEEDED(args->get_WebMessageAsJson(&raw)) && raw) {
                    std::string utf8 = wide_to_utf8(raw);
                    CoTaskMemFree(raw);
                    host.handle_message(utf8, args);
                }
                return S_OK;
            });
            host.webview->add_WebMessageReceived(msg_handler, &tok);
            msg_handler->Release();

            host.resize_webview();
            std::wstring html = utf8_to_wide(load_embedded_html(host.light_theme));
            host.webview->NavigateToString(html.c_str());
            return S_OK;
        });
        env->CreateCoreWebView2Controller(host.hwnd, ctrl_handler);
        ctrl_handler->Release();
        return S_OK;
    });

    HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(nullptr, wv_cache.c_str(), nullptr, env_handler);
    env_handler->Release();
    if (FAILED(hr)) {
        MessageBoxW(host.hwnd, L"Failed to initialize WebView2.", L"GTMF Mod Manager", MB_OK | MB_ICONERROR);
        return 1;
    }

    MSG msg = {};
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (host.job_thread.joinable()) host.job_thread.join(); // never exit halfway through a file change
    if (host.webview) host.webview->Release();
    if (host.controller) host.controller->Release();
    CoUninitialize();
    return static_cast<int>(msg.wParam);
}
