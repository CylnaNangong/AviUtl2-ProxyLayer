//==============================================================================
//  ProxyLayer.aux2 - AviUtl2 (ExEdit2) preview proxy media object
//
//  Built entirely on the OFFICIAL sdk-2.1.16 API. No host hooking, no inline
//  patching, no changes to aviutl2.exe or to any project file.
//
//  The object is a FLAG_INPUT media object: it replaces the object's image
//  input with a 1/div downscaled proxy texture, then scales param->sx/sy back
//  up so geometry, camera and the whole downstream effect chain are unchanged.
//  Export/save state forces L0 (the original full-resolution image).
//
//  Internal item keys are Japanese (the host default language). Display packs
//  under Language/ translate labels and provide [Tips.ProxyLayer] tooltips.
//  Menus / the settings window use CONFIG_HANDLE::get_language_text() so they
//  follow the host language too (Japanese fallback when no pack is installed).
//==============================================================================

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "filter2.h"
#include "cache2.h"
#include "logger2.h"
#include "config2.h"
#include "plugin2.h"
#include "png_writer.h"

//------------------------------------------------------------------------------
// Globals supplied by the host
//------------------------------------------------------------------------------
static LOG_HANDLE*       g_logger = nullptr;
static CACHE_HANDLE*     g_cache  = nullptr;
static HOST_APP_TABLE*   g_host   = nullptr;
static EDIT_HANDLE*      g_edit   = nullptr;
static DWORD             g_host_version = 0;
static CONFIG_HANDLE*    g_config = nullptr;   // InitializeConfig(), before InitializePlugin()
static std::atomic<int>  g_event_state{ -1 };
static std::mutex        g_mu;
// P3-2 stage 1: tick of the last OnProjectLoad (set in OnProjectLoad below).
// The headless marker worker polls THIS ATOMIC - never a host API - because
// the host parses the command line and loads the project ~10 s AFTER the
// message pump already runs; a dispatch based on time alone races the load.
static std::atomic<DWORD> g_vpg_project_load_tick{ 0 };

// A' video-proxy export gate (P2). Declared here because OnStateChanged()
// and RunPeriodicPass() are defined before the implementation block below.
static std::atomic<bool>  g_vp_armed{ false };
static std::atomic<bool>  g_vp_saving{ false };
static std::atomic<bool>  g_vp_restore_pending{ false };
static std::atomic<DWORD> g_vp_f9_tick{ 0 };
static void VideoProxyOnState(int state);
static void VideoProxyExportTick();
static void VideoProxyInstallHooks();
static void VideoProxyRemoveHooks();

// P3-2 stage 1: in-plugin video proxy GENERATION (transcode only, no project
// modification). RunVideoProxyGenerate() is dispatched through the timer
// window, so TimerWndProc (defined later) needs the prototype.
// P3-2 stage 2: in-place project edit (ファイル -> proxy, 拡大率 x ratio).
static int RunVideoProxyGenerate();
static int RunVideoProxyApply();

// Menus and the self-drawn settings window are runtime C++ strings, so .aul2
// display packs cannot reach them. The official CONFIG_HANDLE solves this:
// get_language_text() looks up [Panel] in the current language file.
// Keys are short ASCII identifiers (a wording tweak never breaks a pack);
// the fallback is Japanese, i.e. the host default language.
//
// v0.3.6: config2.h:36 states that when a key is UNDEFINED the host returns
// "the pointer to the argument text" - i.e. it hands back our key string, NOT
// nullptr. The old `if (t && *t) return t;` therefore displayed the literal
// ASCII keys ("title", "switch", "ok" ...) under Default (= Japanese), which
// has no [Panel] section, and the Japanese fallback was unreachable. Detect
// that case by both pointer identity and content, then fall back to Japanese.
static std::wstring T(LPCWSTR key, LPCWSTR ja) {
    if (g_config && g_config->get_language_text) {
        LPCWSTR t = g_config->get_language_text(g_config, L"Panel", key);
        if (t && *t && t != key && std::wcscmp(t, key) != 0) return t;
    }
    return ja;
}
// .aul2 values may contain "\n" escapes; the host may or may not expand them.
// Normalise both literal escapes and real newlines to CRLF for the STATIC control.
static std::wstring NormNL(const std::wstring& in) {
    std::wstring out;
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == L'\\' && i + 1 < in.size() && in[i + 1] == L'n') {
            out += L"\r\n"; ++i;
        } else if (in[i] == L'\r') {
            continue;
        } else if (in[i] == L'\n') {
            out += L"\r\n";
        } else {
            out += in[i];
        }
    }
    return out;
}
extern "C" __declspec(dllexport) void InitializeConfig(CONFIG_HANDLE* config) {
    g_config = config;
}

// ---- Optional LuaJIT proxy support (experimental, NOT in shipping package) --
// ProxyLuaJIT.dll wraps lua_setfield(). Whenever the host writes obj.w/obj.h
// into the Lua table it asks us whether that dimension belongs to a downscaled
// proxy texture; if so we return the ORIGINAL source dimension instead.
// Entries expire after 5 s so switching projects cannot leak stale mappings.
struct SizeMapEntry {
    double proxyW, proxyH, srcW, srcH;
    ULONGLONG tick;
    bool allowW, allowH;   // reserved (legacy single-dimension veto); unused in v0.3.5+
};
// Full-resolution (L0 / div=1) objects. luaJIT.dll's hook sees ONLY one
// dimension at a time, so a proxy dimension that happens to equal an unrelated
// object's native dimension must never be rewritten.
// Real case (PV工程.aup2): 5140x1712 @ div=2 -> proxyH 856, while 南宫颜后发
// is a native 628x856 layer. MapSize(856,"h") used to return 1712 and the
// SoftAnchorBone mesh (y0 = -h/2 ...) moved the hair UP. It happened only in
// the master composite, because the 5140x1712 asset lives in a 2048x1080
// scene and its map is registered only when that scene renders.
struct NativeSizeEntry { double w, h; ULONGLONG tick; };
static std::mutex                g_sizemu;
static std::vector<SizeMapEntry> g_sizemap;
static std::vector<NativeSizeEntry> g_nativesizes;
static std::atomic<int>          g_size_veto{ 0 };  // legacy single-dim vetoes
static std::atomic<int>          g_size_pair{ 0 };  // successful (w,h) pair mappings

static void LogF(const wchar_t* fmt, ...);   // (also declared in Logging section)

// g_sizemu MUST be held.
static bool NativeDimActiveLocked(double d, bool isW) {
    const ULONGLONG now = GetTickCount64();
    for (const auto& n : g_nativesizes) {
        if (now - n.tick > 30000) continue;              // project-switch safety
        if ((isW ? n.w : n.h) == d) return true;
    }
    return false;
}

static void RegisterSizeMap(int pw, int ph, int sw, int sh) {
    const ULONGLONG now = GetTickCount64();
    std::lock_guard<std::mutex> lk(g_sizemu);
    for (auto& e : g_sizemap) {
        if (e.proxyW == pw && e.proxyH == ph &&
            e.srcW == sw && e.srcH == sh) { e.tick = now; return; }
    }
    if (g_sizemap.size() >= 64) g_sizemap.erase(g_sizemap.begin());
    g_sizemap.push_back({ (double)pw, (double)ph, (double)sw, (double)sh,
                          now, true, true });
}

static void RegisterNativeSize(int w, int h) {
    if (w <= 0 || h <= 0) return;
    const ULONGLONG now = GetTickCount64();
    std::lock_guard<std::mutex> lk(g_sizemu);
    for (auto& n : g_nativesizes) {
        if (n.w == w && n.h == h) { n.tick = now; return; }
    }
    if (g_nativesizes.size() >= 256) g_nativesizes.erase(g_nativesizes.begin());
    g_nativesizes.push_back({ (double)w, (double)h, now });
}

// LEGACY hook (luaJIT.dll older than v0.3.5). It sees only ONE dimension, so
// reject any value known to be a full-resolution native dimension. Deliberately
// conservative: no compensation is better than a wrong one that displaces a
// mesh. New DLLs call ProxyLayer_MapSizePair() below instead.
extern "C" __declspec(dllexport) int __cdecl
ProxyLayer_MapSize(double cur, int isW, double* out) {
    if (!out || cur <= 0.0) return 0;
    const ULONGLONG now = GetTickCount64();
    std::lock_guard<std::mutex> lk(g_sizemu);
    if (NativeDimActiveLocked(cur, isW != 0)) {
        g_size_veto.fetch_add(1);
        return 0;
    }
    for (auto it = g_sizemap.rbegin(); it != g_sizemap.rend(); ++it) {
        if (now - it->tick > 5000) continue;
        const double p = isW ? it->proxyW : it->proxyH;
        if (p == cur) { *out = isW ? it->srcW : it->srcH; return 1; }
    }
    return 0;
}

// v0.3.5: luaJIT.dll's hook cannot see an object id, but it CAN see the whole
// (w,h) pair. Matching on a single dimension was fundamentally ambiguous:
// proxyH 856 from a 5140x1712 layer collided with the native 628x856 hair layer.
// Pair matching makes that collision impossible (both w AND h must match), and
// the native-size veto stays as a second line of defence for older DLLs.
extern "C" __declspec(dllexport) int __cdecl
ProxyLayer_MapSizePair(double w, double h, double* outW, double* outH) {
    if (!outW || !outH || w <= 0.0 || h <= 0.0) return 0;
    const ULONGLONG now = GetTickCount64();
    std::lock_guard<std::mutex> lk(g_sizemu);
    // A registered full-resolution pair must NEVER be rewritten at all.
    for (const auto& n : g_nativesizes) {
        if (now - n.tick <= 30000 && n.w == w && n.h == h) return 0;
    }
    // NOTE: allowW/allowH are vetoes for the LEGACY single-dimension hook.
    // They must NOT be applied here: a native layer can legitimately share ONE
    // proxy dimension (628x856 vs proxy 2570x856). Pair matching already
    // disambiguates, and applying the veto would wrongly disable compensation
    // for the real proxy layer (OpenGlow / 光束_H must keep working).
    for (auto it = g_sizemap.rbegin(); it != g_sizemap.rend(); ++it) {
        if (now - it->tick > 5000) continue;
        if (it->proxyW == w && it->proxyH == h) {
            *outW = it->srcW; *outH = it->srcH;
            g_size_pair.fetch_add(1);
            return 1;
        }
    }
    return 0;
}


// "HitFilm-like" one-switch state: ON is remembered across host restarts and
// across every project opened afterwards. A background watcher picks up any
// image object added later, so the user never has to touch a layer again.
static std::atomic<bool> g_auto_proxy{ false };
static std::atomic<bool> g_watch_stop{ false };
static std::atomic<bool> g_watch_dirty{ true };
static std::atomic<bool> g_in_all_scenes{ false };  // suppress watcher while switching scenes
static void PerfFlush(const char* tag);      // defined in the telemetry section
static void LogF(const wchar_t* fmt, ...);   // defined in the Logging section

// ---------------------------------------------------------------------------
// EDIT_SECTION APIs are MAIN-THREAD ONLY.
// plugin2.h:731 says the callback is invoked from the main thread, and four
// WER minidumps (14.11.2026 03:50-04:00) proved that calling
// EDIT_HANDLE::call_edit_section_param() from a std::thread crashes the host
// at aviutl2.exe+0x215c50 with a null dereference (read [rcx+0x888]):
//   std::thread::_Invoke -> WatchWorker+0x6f -> aviutl2.exe+0x215c50
// Periodic passes now run on a WM_TIMER owned by a hidden window created on
// the host UI thread, and every edit-section entry point below is guarded.
// ---------------------------------------------------------------------------
static DWORD g_ui_thread = 0;
static HWND  g_timer_hwnd = nullptr;
static const wchar_t* kTimerClass = L"ProxyLayerTimerWnd";
static const UINT kMsgEditJob      = WM_APP + 1;
static const UINT kMsgAutoProxyAll = WM_APP + 2;   // whole-PROJECT toggle
static const UINT kMsgVPGAll       = WM_APP + 3;   // P3-2 stage 1: generate video proxies
static const UINT kMsgVPApply      = WM_APP + 4;   // P3-2 stage 2: apply proxies to the project
static inline bool OnHostUiThread() {
    return g_ui_thread == 0 || GetCurrentThreadId() == g_ui_thread;
}
struct EditJob {
    void*  param;
    void (*thunk)(void*, EDIT_SECTION*);
    HANDLE done;
    bool   ok;
};

// The plugin DLL already lives in the host's WRITABLE data folder in both
// layouts, so use ITS directory for private state:
//   isolated runtime : <hostroot>\data\Plugin\ProxyLayer.aux2
//   real installation: %ProgramData%\aviutl2\Plugin\ProxyLayer.aux2
// The old version used GetModuleFileNameW(nullptr,...) (the EXE), which on a
// real install resolves to E:\Program Files\AviUtl2\data\Plugin\ -- a missing,
// read-only directory. CreateFileW then failed silently and the global switch
// was never persisted.
static std::wstring PluginDataFile(const wchar_t* name) {
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&g_auto_proxy), &self))
        return L"";
    wchar_t mod[MAX_PATH] = {};
    if (!GetModuleFileNameW(self, mod, MAX_PATH)) return L"";
    const std::wstring m(mod);
    const size_t s = m.find_last_of(L"\\/");
    if (s == std::wstring::npos) return L"";
    const std::wstring dir = m.substr(0, s);
    // Do NOT CreateDirectoryW here: the DLL folder always exists, and creating
    // anything near the EXE could make the host switch to a portable data root.
    return dir + L"\\" + name;
}
static bool PrefSwitchExists() {
    const std::wstring p = PluginDataFile(L"proxy-autoproxy.on");
    return !p.empty() && GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES;
}
static void WritePrefSwitch(bool on) {
    const std::wstring p = PluginDataFile(L"proxy-autoproxy.on");
    if (p.empty()) return;
    if (on) {
        HANDLE h = CreateFileW(p.c_str(), GENERIC_WRITE, 0, nullptr,
                               CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            const char* s = "ProxyLayer auto-proxy = ON\r\n";
            DWORD written = 0;
            WriteFile(h, s, (DWORD)std::strlen(s), &written, nullptr);
            CloseHandle(h);
            LogF(L"AutoProxy: global preference saved to %s", p.c_str());
        } else {
            LogF(L"AutoProxy: FAILED to save global preference (%u)",
                 GetLastError());
        }
    } else {
        DeleteFileW(p.c_str());
    }
}

//------------------------------------------------------------------------------
// Logging
//------------------------------------------------------------------------------
static void Log(const std::wstring& s) {
    if (g_logger && g_logger->info) g_logger->info(g_logger, s.c_str());
    else OutputDebugStringW((L"[ProxyLayer] " + s + L"\n").c_str());
}
static void LogF(const wchar_t* fmt, ...) {
    wchar_t buf[1024];
    va_list ap; va_start(ap, fmt);
    _vsnwprintf_s(buf, _countof(buf), _TRUNCATE, fmt, ap);
    va_end(ap);
    Log(buf);
}

// Small, bounded, rate-limited performance log next to the DLL. The host's
// in-app log panel is not persisted, so without this we cannot quantify where
// playback time goes on a real project. Never creates a directory.
static void PerfLogLine(const char* line) {
    static std::mutex mu;
    std::lock_guard<std::mutex> lk(mu);
    const std::wstring p = PluginDataFile(L"ProxyLayer-perf.log");
    if (p.empty()) return;
    HANDLE h = CreateFileW(p.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD hi = 0;
    const DWORD lo = GetFileSize(h, &hi);
    if (hi == 0 && lo < 1024u * 1024u) {
        DWORD written = 0;
        WriteFile(h, line, (DWORD)std::strlen(line), &written, nullptr);
    }
    CloseHandle(h);
}

//------------------------------------------------------------------------------
// Effect settings
//------------------------------------------------------------------------------
static auto item_file = FILTER_ITEM_FILE(
    L"画像ファイル", L"",
    L"Image (*.png;*.jpg;*.jpeg;*.bmp;*.tif;*.tiff)\0"
    L"*.png;*.jpg;*.jpeg;*.bmp;*.tif;*.tiff\0");

// The production render path is FIXED since v0.3. Early builds exposed an
// experimental 「モード」 track (L0 / draw_image / draw_poly / uncompensated
// control) purely for A/B measurements; only set_image_data() + relative scale
// survived (docs/TECHNICAL.md section 8). Shipping dead variants only confused
// users, so the item was removed and mode is now a compile-time constant.
//   0 = AUTO by source/scene pixel ratio, 1 = 1/2, 2 = 1/4, 3 = 1/8,
//   4 = 1/16, 5 = 1/32 (preview-only; export gate always restores L0).
// AUTO caps at 1/8, which already yields a proxy SMALLER than the screen for
// 40 MPx sources. Levels 4/5 are manual escape hatches for users who want to
// trade even more preview sharpness for throughput.
// zero_display is an official SDK field: value 0 shows "AUTO" on the slider.
static auto item_level = FILTER_ITEM_TRACK(L"プロキシ倍率",  0, 0, 5, 1.0, L"AUTO");

static auto item_force_l0 = FILTER_ITEM_CHECK(L"出力時は元画像を強制", true);
static auto item_probe    = FILTER_ITEM_CHECK(L"プローブログを出力", true);
// Visible proof that the proxy is really being used: paints a thin magenta bar
// along the top edge of the proxy texture. OFF by default (never pollutes a
// real render); turn it on once to confirm the plugin is live.
static auto item_mark     = FILTER_ITEM_CHECK(L"プロキシマーカーを表示", false);
// SELF-TEST ONLY: lets the harness exercise the SAVE branch without a real
// encoder. Default off; never enable in a shipping build / user project.
static auto item_sim_save = FILTER_ITEM_CHECK(L"出力状態をシミュレート", false);
// Per-layer escape hatch: keep the ORIGINAL image for this one object. Useful
// when a manually-added ProxyLayer sits in front of a size-dependent script.
// FallbackL0 calls set_image_data(..., W, H), so obj.w/obj.h stay untouched.
static auto item_keep_original = FILTER_ITEM_CHECK(L"このレイヤーは元画像を維持", false);
// NOTE: the experimental 「补偿 obj.w/h」 item was REMOVED. Writing back
// OBJECT_INFO::width/height was DISPROVED by a real Lua probe: the host feeds
// Lua from the current texture size, not from OBJECT_INFO (2048 -> 1024).
// Size compensation now lives in the OPTIONAL same-name luaJIT.dll proxy
// (ProxyLayer_MapSize + a lua_setfield wrapper), and scripts can always read
// 「元の幅」/「元の高さ」 via obj.getvalue().

// Compensation data for DOWNSTREAM filters/scripts.
// set_image_data() shrinks the object image, so obj.w/obj.h become 1/div of
// the source and are ReadOnly from Lua. Two supported ways out:
//   - scripts read 「元の幅」/「元の高さ」 via obj.getvalue() and scale themselves;
//   - the OPTIONAL same-name luaJIT.dll proxy maps obj.w/h back transparently
//     (ProxyLayer_MapSize + a lua_setfield wrapper, see src/ProxyLuaJIT.cpp).
// Writing OBJECT_INFO::width/height does NOT work (disproved); that path was
// removed. Both values are written once, at conversion time, from the host's
// own image cache.
static auto item_src_w = FILTER_ITEM_TRACK(L"元の幅", 0, 0, 65536, 1.0, L"未設定");
static auto item_src_h = FILTER_ITEM_TRACK(L"元の高さ", 0, 0, 65536, 1.0, L"未設定");
// Remembers what was replaced so the OFF switch restores the EXACT original
// effect (audio / 3D model / video objects must never become 画像ファイル).
static auto item_origin_effect = FILTER_ITEM_STRING(L"元のエフェクト名", L"");
static auto item_origin_item   = FILTER_ITEM_STRING(L"元のファイル項目名", L"");

static void* items[] = {
    &item_file, &item_level,
    &item_force_l0, &item_probe, &item_mark, &item_sim_save,
    &item_keep_original,
    &item_src_w, &item_src_h, &item_origin_effect, &item_origin_item, nullptr
};

bool func_proc_video(FILTER_PROC_VIDEO* v);

static FILTER_PLUGIN_TABLE filter_plugin_table = {
    FILTER_PLUGIN_TABLE::FLAG_VIDEO | FILTER_PLUGIN_TABLE::FLAG_INPUT,
    L"ProxyLayer",
    L"ProxyLayer",
    L"ProxyLayer v0.3 - whole-project preview proxy / full-resolution export",
    items,
    func_proc_video,
    nullptr
};

//------------------------------------------------------------------------------
// Host callbacks
//------------------------------------------------------------------------------
static void OnClearCache(EDIT_SECTION*) {
    std::lock_guard<std::mutex> lk(g_mu);
    Log(L"OnClearCache: invalidating proxy set");
    // Proxy files are content-addressed (path+mtime+size+div), so stale files
    // can never be hit again. We leave them on disk for the OS temp cleaner.
}
static void OnStateChanged(void*) {
    // Event callbacks only set a flag. Never call call_edit_section() here:
    // plugin2.h:1201 forbids it from an event callback.
    const int st = (g_edit && g_edit->get_edit_state)
        ? g_edit->get_edit_state() : -1;
    g_event_state.store(st);
    VideoProxyOnState(st);
}
static void OnObjectsUpdated(void*) {
    // Event callbacks must NOT touch EDIT_SECTION. Just wake the watcher.
    g_watch_dirty.store(true);
}
static void OnProjectLoad(PROJECT_FILE*) {
    // The switch is GLOBAL by design: one click covers every project, present
    // and future. Older builds wrote a per-project "autoproxy" key on every
    // save, which then OVERRODE the global value and made users re-enable the
    // switch for each project. We deliberately ignore that legacy key now.
    const bool on = PrefSwitchExists();
    g_auto_proxy.store(on);
    g_watch_dirty.store(true);
    g_vpg_project_load_tick.store(GetTickCount());
    LogF(L"OnProjectLoad: auto-proxy=%s (global preference)",
         on ? L"ON" : L"OFF");
}
static void OnProjectSave(PROJECT_FILE*) {
    // Intentionally empty. Writing the switch into the project would defeat
    // the global preference ("不用每个工程开一次").
}

//------------------------------------------------------------------------------
// "One switch, whole scene" auto-proxy mode.
//
// ProxyLayer is a FLAG_INPUT media object, so normally every large layer has
// to be replaced by hand. Enabling this mode walks the ENTIRE current scene
// and converts every 画像ファイル effect into ProxyLayer in place, keeping the
// original file path and the effect order (so 標準描画 and later effects keep
// working). Disabling it converts them back. No per-layer parameter tuning:
// AUTO proxy scale and the export gate are already the defaults, and the export gate restores
// full resolution automatically.
//------------------------------------------------------------------------------
// (g_auto_proxy is declared with the other globals above.)

// ---- Safety filter: STRICT WHITELIST --------------------------------------
// v0.2 converted ANY effect that happened to expose a "ファイル" item. That
// included 音声ファイル (.wav), 動画ファイル and 3D model/OBJ inputs - they
// were replaced by an image filter and silently stopped working.
//
// A blacklist would never keep up with future object types (VRM bridges, new
// 3D model bridges, ...). So we use a STRICT PREFIX WHITELIST instead: only
// known static-image input effects are ever proxied; EVERYTHING ELSE is left
// untouched by default. Two independent gates:
//   (1) effect name starts with a known image-input name
//   (2) the file extension is a raster image we can actually decode
static std::wstring Utf8ToWide(const char* s) {
    if (!s || !*s) return L"";
    const int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    std::wstring r(n > 1 ? n - 1 : 0, L'\0');
    if (n > 1) MultiByteToWideChar(CP_UTF8, 0, s, -1, &r[0], n);
    return r;
}
static std::string WideToUtf8(const wchar_t* s) {
    if (!s || !*s) return "";
    const int n = WideCharToMultiByte(CP_UTF8, 0, s, -1, nullptr, 0, nullptr, nullptr);
    std::string r(n > 1 ? n - 1 : 0, '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, s, -1, &r[0], n, nullptr, nullptr);
    return r;
}
static bool ContainsFold(const std::wstring& hay, const wchar_t* needle) {
    std::wstring h = hay, k = needle;
    for (auto& c : h) if (c >= L'A' && c <= L'Z') c += 32;
    for (auto& c : k) if (c >= L'A' && c <= L'Z') c += 32;
    return h.find(k) != std::wstring::npos;
}
static bool IsImageEffect(LPCWSTR nm) {
    if (!nm || !*nm) return false;
    // Prefix match covers language-pack variants such as
    // 「画像ファイル (アルファ付き)」 without ever admitting an unrelated
    // media type. Add a prefix here when a new STATIC IMAGE input appears.
    static const wchar_t* kAllow[] = {
        L"画像ファイル", L"画像文件", L"图像文件", L"画像入力",
        L"ImageFile", L"Image File"
    };
    for (const wchar_t* a : kAllow)
        if (std::wcsncmp(nm, a, std::wcslen(a)) == 0) return true;
    return false;
}
// Report each skipped effect name once, so adding a new whitelist entry is
// trivially driven by the real host log instead of guesswork.
static void LogSkipOnce(LPCWSTR nm, const char* why) {
    static std::unordered_set<std::wstring> seen;
    static std::mutex skipMu;
    const std::wstring name = nm ? nm : L"(unknown)";
    const std::wstring key = name + L"|" + Utf8ToWide(why);
    {
        std::lock_guard<std::mutex> lk(skipMu);
        if (!seen.insert(key).second) return;
    }
    LogF(L"AutoProxy: skipped '%s' (%hs) - whitelist excluded",
         name.c_str(), why);
}
static bool IsImagePath(const std::string& p) {
    const size_t dot = p.find_last_of('.');
    if (dot == std::string::npos) return false;
    std::string e = p.substr(dot + 1);
    for (auto& c : e) if (c >= 'A' && c <= 'Z') c += 32;
    static const char* kExt[] = { "png", "jpg", "jpeg", "bmp", "tif", "tiff", "webp", "gif" };
    for (const char* k : kExt) if (e == k) return true;
    return false;
}
static bool QueryImageSize(const std::string& pathUtf8, int* w, int* h) {
    if (!g_cache || !g_cache->get_image_file_cache) return false;
    const std::wstring p = Utf8ToWide(pathUtf8.c_str());
    if (p.empty()) return false;
    CACHE_FILE_IMAGE img = g_cache->get_image_file_cache(p.c_str());
    if (!img || img.width <= 0 || img.height <= 0) return false;
    *w = img.width; *h = img.height;
    return true;
}
// SDK contract (plugin2.h:542, 207): pointers returned by
// get_effect_item_value() / get_object_alias() are valid ONLY until the next
// call on the same thread that returns a string, or until the edit callback
// ends. get_effect_name()/get_object_name() have similarly short lifetimes.
// ALWAYS copy into an owning std::string/std::wstring before touching any
// other SDK function.
//
// v0.3.6: the OFF restore used to hold a raw LPCSTR from 画像ファイル across
// two metadata reads + create_effect(), then wrote the freed buffer into
// ファイル= - the saved project ended up with heap garbage like "\x08bip\x7f"
// and every image link was broken. These helpers make that class of bug
// impossible by construction.
static std::string CopyItem(EDIT_SECTION* e, EFFECT_HANDLE eff, LPCWSTR item) {
    if (!e || !e->get_effect_item_value) return std::string();
    LPCSTR v = e->get_effect_item_value(eff, item);
    return (v && *v) ? std::string(v) : std::string();
}
static std::wstring CopyEffectName(EDIT_SECTION* e, EFFECT_HANDLE eff) {
    if (!e || !e->get_effect_name) return std::wstring();
    LPCWSTR v = e->get_effect_name(eff);
    return v ? std::wstring(v) : std::wstring();
}
static std::wstring CopyObjectName(EDIT_SECTION* e, OBJECT_HANDLE o) {
    if (!e || !e->get_object_name) return std::wstring();
    LPCWSTR v = e->get_object_name(o);
    return v ? std::wstring(v) : std::wstring();
}

static bool ReadSourcePath(EDIT_SECTION* e, EFFECT_HANDLE eff,
                           std::string* out, LPCWSTR* itemUsed = nullptr) {
    static const wchar_t* kItems[] = { L"ファイル", L"文件", L"画像ファイル", L"画像文件" };
    for (const wchar_t* name : kItems) {
        const std::string v = CopyItem(e, eff, name);
        if (!v.empty()) { *out = v; if (itemUsed) *itemUsed = name; return true; }
    }
    return false;
}

// v0.3.5: register a REAL source dimension for every image object we see while
// holding the EDIT_SECTION lock. Objects deliberately left unconverted (absolute
// anchor protection, whitelist exclusions, manual opt-outs) never reach the
// render path, so RegisterNativeSize() there can never see them - and the
// luaJIT proxy hook is GLOBAL, so an unregistered native dimension could be
// rewritten by an unrelated layer's proxy dimension. Path -> size is cached,
// but RegisterNativeSize() is called on every scan to refresh the 30 s TTL.
static std::unordered_map<std::string, std::pair<int, int>> g_native_size_cache;
static std::mutex g_native_cache_mu;
static void RegisterNativeImageSize(EDIT_SECTION* e, EFFECT_HANDLE eff) {
    if (!e || !eff || !e->get_effect_item_value) return;
    // Only UNCONVERTED objects matter here: converted ones are covered by the
    // render-path RegisterNativeSize() call, and their item is named 画像ファイル.
    const std::wstring en = CopyEffectName(e, eff);
    if (!en.empty() && std::wcscmp(en.c_str(), L"ProxyLayer") == 0) return;
    std::string path;
    static const wchar_t* kNativeItems[] = { L"ファイル", L"文件" };
    for (LPCWSTR it : kNativeItems) {
        const std::string v = CopyItem(e, eff, it);
        if (!v.empty()) { path = v; break; }
    }
    if (path.empty() || !IsImagePath(path)) return;  // never decode audio/OBJ/video
    int w = 0, h = 0;
    {
        std::lock_guard<std::mutex> lk(g_native_cache_mu);
        auto it = g_native_size_cache.find(path);
        if (it != g_native_size_cache.end()) { w = it->second.first; h = it->second.second; }
    }
    if (w <= 0 || h <= 0) {
        if (!QueryImageSize(path, &w, &h)) return;
        std::lock_guard<std::mutex> lk(g_native_cache_mu);
        g_native_size_cache[path] = { w, h };
    }
    RegisterNativeSize(w, h);
}

// ---------------------------------------------------------------------------
// Timeline object name.
// 画像ファイル shows the FILE NAME as its "standard" object name; our
// FLAG_INPUT effect's standard name is simply "ProxyLayer". SDK:
//   get_object_name() -> nullptr means "standard name"
//   set_object_name(o, nullptr) restores the standard name
// So on conversion we set the object name back to the source file name, and
// on restore we clear it. A user-authored custom name is never overwritten.
// Idempotent: safe to run on every watcher pass and on already-converted
// projects created by older builds.
// ---------------------------------------------------------------------------
static std::wstring FileBaseNameWide(const std::string& p) {
    const size_t s = p.find_last_of("\\/");
    const std::string f = (s == std::string::npos) ? p : p.substr(s + 1);
    return f.empty() ? std::wstring() : Utf8ToWide(f.c_str());
}
static bool EnsureDisplayName(EDIT_SECTION* e, OBJECT_HANDLE o) {
    if (!e || !e->get_object_name || !e->set_object_name ||
        !e->get_effect_list || !e->get_effect_item_value) return false;
    const std::wstring cur = CopyObjectName(e, o);
    const bool standard = (cur.empty() || cur == L"ProxyLayer");
    if (!standard) return false;            // custom name -> leave it alone
    EFFECT_HANDLE list[64] = {};
    const int n = e->get_effect_list(o, list, 64);
    for (int i = 0; i < n; ++i) {
        const std::wstring nm = CopyEffectName(e, list[i]);
        if (nm != L"ProxyLayer") continue;
        const std::string v = CopyItem(e, list[i], L"画像ファイル");
        if (v.empty()) return false;
        const std::wstring base = FileBaseNameWide(v);
        if (base.empty()) return false;
        e->set_object_name(o, base.c_str());
        return true;
    }
    return false;
}

static int ConvertObject(EDIT_SECTION* e, OBJECT_HANDLE o, bool enable) {
    EFFECT_HANDLE list[64] = {};
    const int n = e->get_effect_list ? e->get_effect_list(o, list, 64) : 0;
    if (n <= 0) return 0;
    for (int i = 0; i < n; ++i) {
        const std::wstring nm = CopyEffectName(e, list[i]);
        const bool isProxy = (nm == L"ProxyLayer");
        if (enable) {
            if (isProxy) continue;                       // already converted
            std::string path;
            LPCWSTR usedItem = L"ファイル";
            const bool hasPath = ReadSourcePath(e, list[i], &path, &usedItem);
            if (!IsImageEffect(nm.empty() ? nullptr : nm.c_str())) {
                if (hasPath) LogSkipOnce(nm.empty() ? nullptr : nm.c_str(),
                                         "effect name not whitelisted");
                continue;                                // audio / video / OBJ / VRM / 3D
            }
            if (!hasPath) continue;
            if (!IsImagePath(path)) {
                LogSkipOnce(nm.empty() ? nullptr : nm.c_str(),
                            "file extension not an image");
                continue;                                // .wav / .obj / .mp4 ...
            }
            // Downstream effects are NOT screened out: colour grading, keying
            // and similar 2D filters are extremely common and must still get
            // the speed-up. Size-reading scripts are covered by the optional
            // luaJIT.dll proxy (obj.w/h) and by cross-layer sampling
            // protection (getpixeldata() buffers); see docs/TECHNICAL.md.
            EFFECT_HANDLE ne = e->create_effect(o, L"ProxyLayer");
            if (!ne) continue;
            e->set_effect_item_value(ne, L"画像ファイル", path.c_str());
            // Remember EXACTLY what was replaced, so OFF restores the original
            // effect instead of blindly turning audio/3D into 画像ファイル.
            e->set_effect_item_value(ne, L"元のエフェクト名",
                                     WideToUtf8(nm.c_str()).c_str());
            e->set_effect_item_value(ne, L"元のファイル項目名", WideToUtf8(usedItem).c_str());
            // Expose the ORIGINAL image size to downstream filters/scripts.
            int iw = 0, ih = 0;
            if (QueryImageSize(path, &iw, &ih)) {
                char b[32];
                _snprintf_s(b, _countof(b), _TRUNCATE, "%d", iw);
                e->set_effect_item_value(ne, L"元の幅", b);
                _snprintf_s(b, _countof(b), _TRUNCATE, "%d", ih);
                e->set_effect_item_value(ne, L"元の高さ", b);
            } else {
                Log(L"AutoProxy: size query failed; downstream compensation unavailable");
            }
            e->move_effect(o, ne, i);                    // keep original order
            e->delete_effect(o, list[i]);
            return 1;
        } else {
            if (!isProxy) continue;
            // v0.3.6: EVERY string is copied immediately. The old code kept a
            // raw LPCSTR `v` alive across two more get_effect_item_value()
            // calls and create_effect(); by the time it was passed to
            // set_effect_item_value() the SDK scratch buffer had been reused,
            // so the saved project got heap garbage instead of the image path.
            const std::string path = CopyItem(e, list[i], L"画像ファイル");
            if (path.empty()) continue;
            const std::wstring base = FileBaseNameWide(path);
            const std::string oe = CopyItem(e, list[i], L"元のエフェクト名");
            const std::string oi = CopyItem(e, list[i], L"元のファイル項目名");
            // Legacy objects converted before this metadata existed fall back
            // to 画像ファイル; a warning makes that visible in the log.
            if (oe.empty()) Log(L"AutoProxy: legacy proxy without 元のエフェクト名, restoring 画像ファイル");
            const std::wstring effect = oe.empty() ? L"画像ファイル" : Utf8ToWide(oe.c_str());
            const std::wstring item   = oi.empty() ? L"ファイル"   : Utf8ToWide(oi.c_str());
            EFFECT_HANDLE ne = e->create_effect(o, effect.c_str());
            if (!ne) { LogF(L"AutoProxy: restore failed for effect %s", effect.c_str()); continue; }
            if (!e->set_effect_item_value(ne, item.c_str(), path.c_str()))
                e->set_effect_item_value(ne, L"ファイル", path.c_str());  // lang-pack fallback
            e->move_effect(o, ne, i);
            e->delete_effect(o, list[i]);
            // If the timeline still shows the file name WE wrote, restore the
            // standard name so 画像ファイル again shows its file name.
            if (e->get_object_name && e->set_object_name && !base.empty()) {
                const std::wstring cur = CopyObjectName(e, o);
                if (cur == base) e->set_object_name(o, nullptr);
            }
            return 1;
        }
    }
    return 0;
}

// ---- Cross-layer sampling protection --------------------------------------
// Some scripts (volumetric light, fog, 3D bridges) read ANOTHER layer's pixel
// buffer via obj.load("layer", ...) / obj.getpixeldata(). Their beam extent is
// derived from the buffer's REAL pw/ph, not from obj.w/obj.h -- so neither the
// OBJECT_INFO write-back nor the luaJIT.dll proxy can help: the texture really
// is 1/div. The only correct fix is to leave the sampled layer at full size.
//
// Detection is by PARAMETER SEMANTICS (layer-reference item names), NOT by a
// script-name blacklist, so new third-party scripts are covered automatically.
// Both 1-based UI layer numbers and 0-based SDK numbers are accepted.
// ---- Same-object absolute-pixel anchor protection --------------------------
// Deformation scripts (SoftAnchorBone etc.) store 3 anchor points as ABSOLUTE
// PIXEL COORDINATES in one 6-number item, e.g.
//   bone=372.00,-992.00,0.00,-100.00,-356.00,858.00
// They build obj.drawpoly() meshes from BOTH obj.w/obj.h and those constants.
// On a 1/div texture the constants no longer match the buffer, and neither
// obj.w/h compensation nor the luaJIT proxy can repair them. Full resolution
// is the only correct answer. Detect by VALUE SHAPE, never by script name.
static const wchar_t* kAnchorItems[] = {
    L"bone", L"anchors", L"anchor", L"points", L"point", L"vertex", L"vertices",
    L"control_points", L"ctrl_points", L"アンカー", L"座標", L"頂点", L"基準点",
    L"制御点", L"基准点", L"锚点", L"锚点坐标"
};
// Any even-length tuple of absolute PIXEL coordinates (2, 3 or 4 anchor
// points) with mixed signs and a large magnitude. Script-name agnostic: a new
// third-party deformation script is covered automatically.
// Deliberately strict enough to reject track values (all >= 0), colour tuples,
// camera state (all <= 0) and frame-marker lists.
static bool IsAbsoluteAnchorTuple(const char* v) {
    if (!v || !*v) return false;
    int n = 0;
    bool negative = false, positive = false, large = false;
    const char* q = v;
    while (*q) {
        char* end = nullptr;
        const double d = std::strtod(q, &end);
        if (end == q) return false;
        if (++n > 8) return false;
        if (d <= -64.0)  negative = true;
        if (d >=  64.0)  positive = true;
        if (std::fabs(d) >= 128.0) large = true;
        q = end;
        while (*q == ' ' || *q == '\t') ++q;
        if (*q == ',') { ++q; while (*q == ' ' || *q == '\t') ++q; continue; }
        if (*q == '\r' || *q == '\0') break;
        return false;
    }
    return (n == 4 || n == 6 || n == 8) && negative && positive && large;
}
// Host-side bookkeeping keys that can look like coordinate tuples but are not
// script anchor parameters. Everything else is inspected by VALUE SHAPE.
static const char* kNonAnchorKeys[] = { "display.", "frame", "undo", "view" };
static bool IsNonAnchorKey(const std::string& key) {
    for (const char* p : kNonAnchorKeys) {
        const size_t n = std::strlen(p);
        if (key.compare(0, n, p) == 0) return true;
    }
    return false;
}
static bool AliasHasAnchor(const char* alias, std::string* evidence) {
    if (!alias || !*alias) return false;
    const char* p = alias;
    while (*p) {
        const char* e = std::strchr(p, '\n');
        const std::string line(p, e ? e - p : std::strlen(p));
        p = e ? e + 1 : p + std::strlen(p);
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        if (IsNonAnchorKey(line.substr(0, eq))) continue;
        if (IsAbsoluteAnchorTuple(line.c_str() + eq + 1)) {
            if (evidence) *evidence = line.substr(0, eq);
            return true;
        }
    }
    return false;
}
// Returns true when this OBJECT (not just its layer) must stay full-res.
// `evidence` receives the effect/item name that triggered it, so the log shows
// exactly which script was caught - proof this is not a name blacklist.
static bool ObjectHasAbsoluteAnchor(EDIT_SECTION* e, OBJECT_HANDLE o,
                                    const EFFECT_HANDLE* list, int n,
                                    std::string* evidence) {
    for (int i = 0; i < n; ++i) {
        const std::wstring en = CopyEffectName(e, list[i]);
        for (LPCWSTR item : kAnchorItems) {
            const std::string v = CopyItem(e, list[i], item);
            if (IsAbsoluteAnchorTuple(v.c_str())) {
                if (evidence) *evidence =
                    (en.empty() ? std::string("?") : WideToUtf8(en.c_str()))
                    + "/" + WideToUtf8(item);
                return true;
            }
        }
    }
    // Fallback for third-party scripts that used a different item name:
    // the object alias is INI-like text containing every item value.
    std::string key;
    if (e->get_object_alias) {
        LPCSTR a = e->get_object_alias(o);
        const std::string alias = (a && *a) ? std::string(a) : std::string();
        if (AliasHasAnchor(alias.c_str(), &key)) {
            if (evidence) *evidence = "alias:" + key;
            return true;
        }
    }
    return false;
}
struct ProtectedLayers {
    std::unordered_set<int> layers;
    std::unordered_set<OBJECT_HANDLE> objects;   // per-object anchor protection
};
static const wchar_t* kLayerRefItems[] = {
    L"光源レイヤー", L"光源图层", L"LightLayer", L"light_layer",
    L"対象レイヤー指定", L"指定レイヤー", L"参照レイヤー", L"対象レイヤー",
    L"目标图层", L"指定图层", L"参照图层", L"ソースレイヤー",
    L"背景レイヤー", L"前景レイヤー", L"target_layer", L"source_layer"
};
// Walk one layer by OBJECT SPANS instead of every single frame. Objects on
// the same layer never overlap, so after find_object() succeeds we can jump
// straight to that object's end frame. Previously this was a layer x frame
// scan (up to 200 x 20000 host calls), which is far too expensive now that
// the pass runs on the UI thread.
template <class Fn>
static void ForEachObjectOnLayer(EDIT_SECTION* e, int layer, int maxFrame, Fn fn) {
    if (!e || !e->find_object) return;
    std::unordered_set<OBJECT_HANDLE> seen;
    for (int frame = 0; frame <= maxFrame;) {
        OBJECT_HANDLE o = e->find_object(layer, frame);
        int next = frame + 1;
        if (o) {
            if (e->get_object_layer_frame) {
                const OBJECT_LAYER_FRAME lf = e->get_object_layer_frame(o);
                // find_object() returns the first object AT OR AFTER `frame`,
                // so jumping to its end+1 enumerates the whole layer without
                // touching every single frame.
                if (lf.end >= frame)
                    next = lf.end >= maxFrame ? maxFrame + 1 : lf.end + 1;
            }
            if (seen.insert(o).second) fn(o);
        }
        frame = next > frame ? next : frame + 1;
    }
}
static ProtectedLayers CollectProtectedLayers(EDIT_SECTION* e,
                                               int maxLayer, int maxFrame) {
    ProtectedLayers out;
    if (!e || !e->find_object || !e->get_effect_list) return out;
    static std::unordered_set<std::wstring> logged;
    static std::mutex logMu;
    for (int layer = 0; layer <= maxLayer; ++layer) {
      ForEachObjectOnLayer(e, layer, maxFrame, [&](OBJECT_HANDLE o) {
            EFFECT_HANDLE list[64] = {};
            const int n = e->get_effect_list(o, list, 64);
            // The luaJIT hook is GLOBAL: it rewrites obj.w/obj.h for EVERY object,
            // including ones we deliberately leave unconverted. Register their
            // real dimensions here so no proxy dimension can ever be mistaken
            // for a native one (v0.3.5 fix).
            for (int i = 0; i < n; ++i)
                RegisterNativeImageSize(e, list[i]);
            bool isImageObject = false, hasCustomEffect = false;
            for (int i = 0; i < n; ++i) {
                const std::wstring cn = CopyEffectName(e, list[i]);
                if (cn.empty()) continue;
                if (cn == L"画像ファイル" || cn == L"ProxyLayer") {
                    isImageObject = true; continue;
                }
                if (cn != L"標準描画") hasCustomEffect = true;
            }
            // Alias serialisation is relatively expensive (this pass runs on
            // the UI thread), so only inspect objects with a real script.
            std::string evidence;
            if (isImageObject && hasCustomEffect &&
                ObjectHasAbsoluteAnchor(e, o, list, n, &evidence)) {
                out.objects.insert(o);
                static std::unordered_set<std::string> announced;
                static std::mutex annMu;
                bool first = false;
                { std::lock_guard<std::mutex> lk(annMu);
                  first = announced.insert(evidence).second; }
                if (first)
                    LogF(L"AutoProxy: absolute-pixel anchor detected in [%hs] "
                         L"-> keeping full resolution (script-agnostic)",
                         evidence.c_str());
            }
            for (int i = 0; i < n; ++i) {
                const std::wstring nm = CopyEffectName(e, list[i]);
                if (nm == L"ProxyLayer") continue;
                for (LPCWSTR item : kLayerRefItems) {
                    const std::string val = CopyItem(e, list[i], item);
                    if (val.empty()) continue;
                    // Parse "2", "4 5", "4-5", "4,5" etc. Non-numeric values
                    // such as "前方の全レイヤー自動検出" are ignored here.
                    const char* q = val.c_str();
                    int found = 0;
                    while (*q) {
                        if (*q >= '0' && *q <= '9') {
                            int num = 0;
                            while (*q >= '0' && *q <= '9') {
                                if (num < 1000) num = num * 10 + (*q - '0');
                                ++q;
                            }
                            if (num >= 0 && num <= 199) {
                                out.layers.insert(num);       // 1-based UI
                                if (num > 0) out.layers.insert(num - 1); // 0-based SDK
                                ++found;
                            }
                        } else {
                            ++q;
                        }
                    }
                    if (!found) continue;
                    const std::wstring nmShow = nm.empty() ? std::wstring(L"?") : nm;
                    const std::wstring key = nmShow + L"|" + item + L"|" + Utf8ToWide(val.c_str());
                    bool first = false;
                    { std::lock_guard<std::mutex> lk(logMu); first = logged.insert(key).second; }
                    if (first)
                        LogF(L"AutoProxy: cross-layer reference %s/%s=%hs -> protecting layer(s)",
                             nmShow.c_str(), item, val.c_str());
                }
            }
      });
    }
    return out;
}

// A protected layer may ALREADY carry a ProxyLayer effect (converted before
// protection existed, or added by hand). Skipping the conversion is not enough
// then -- flip its per-layer opt-out so the render path uses full resolution.
static int SetKeepOriginal(EDIT_SECTION* e, OBJECT_HANDLE o, bool keep) {
    if (!e || !e->get_effect_list) return 0;
    EFFECT_HANDLE list[64] = {};
    const int n = e->get_effect_list(o, list, 64);
    for (int i = 0; i < n; ++i) {
        const std::wstring nm = CopyEffectName(e, list[i]);
        if (nm != L"ProxyLayer") continue;
        const std::string cur = CopyItem(e, list[i], L"このレイヤーは元画像を維持");
        const bool on = (!cur.empty() &&
                         (std::strcmp(cur.c_str(), "1") == 0 ||
                          std::strcmp(cur.c_str(), "on") == 0));
        if (on == keep) return 0;
        if (!e->set_effect_item_value(list[i], L"このレイヤーは元画像を維持",
                                      keep ? "1" : "0")) return 0;
        LogF(L"AutoProxy: layer-protect このレイヤーは元画像を維持=%s", keep ? L"1" : L"0");
        return 1;
    }
    return 0;
}

static int ConvertScene(EDIT_SECTION* e, bool enable) {
    if (!e || !e->find_object) return 0;
    EDIT_INFO info{};
    if (g_edit && g_edit->get_edit_info) g_edit->get_edit_info(&info, sizeof(info));
    const int maxLayer = std::min(std::max(info.layer_max, 0), 199);
    const int maxFrame = std::min(std::max(info.frame_max, 0), 19999);
    // Only relevant when ENABLING. Restoring (OFF) must still reach every
    // ProxyLayer object, including ones on protected layers.
    const ProtectedLayers prot = enable
        ? CollectProtectedLayers(e, maxLayer, maxFrame) : ProtectedLayers{};
    static std::unordered_set<int> announced;   // key = scene_id * 1000 + layer
    int changed = 0;
    for (int layer = 0; layer <= maxLayer; ++layer) {
        if (enable && prot.layers.count(layer)) {
            ForEachObjectOnLayer(e, layer, maxFrame, [&](OBJECT_HANDLE o) {
                changed += SetKeepOriginal(e, o, true);
                if (EnsureDisplayName(e, o)) ++changed;  // protected layers too
            });
            if (announced.insert(info.scene_id * 1000 + layer).second)
                LogF(L"AutoProxy: layer %d left at full resolution "
                     L"(sampled by a cross-layer script)", layer);
            continue;
        }
        ForEachObjectOnLayer(e, layer, maxFrame, [&](OBJECT_HANDLE o) {
            if (enable && prot.objects.count(o)) {
                // A downstream script uses absolute-pixel anchors. CONVERT the
                // object (so it enters our render path and registers its real
                // size), then force L0 so the texture stays full resolution.
                // v0.3.4 wrongly skipped the conversion entirely, which left
                // these objects invisible to RegisterNativeSize() - the
                // luaJIT hook is global and could then rewrite their obj.w/h.
                changed += ConvertObject(e, o, true);
                changed += SetKeepOriginal(e, o, true);
                if (EnsureDisplayName(e, o)) ++changed;
                return;
            }
            changed += ConvertObject(e, o, enable);
            if (enable && EnsureDisplayName(e, o)) ++changed;
        });
    }
    if (changed && e->set_edited_state) e->set_edited_state();
    return changed;
}

// Reliable escape hatch: the SDK cannot keep obj.w/obj.h unchanged while the
// proxy texture is 1/div (proven by the Lua probe). These two menus let the
// user flip EVERY proxied layer back to full resolution in one click - all
// downstream scripts work again - and restore the speed-up just as easily.
// No script-type enumeration, no blacklist, no per-layer clicking.
static int SetKeepAll(EDIT_SECTION* e, bool on) {
    if (!e || !e->find_object) return 0;
    EDIT_INFO info{};
    if (g_edit && g_edit->get_edit_info) g_edit->get_edit_info(&info, sizeof(info));
    const int maxLayer = std::min(std::max(info.layer_max, 0), 199);
    const int maxFrame = std::min(std::max(info.frame_max, 0), 19999);
    int changed = 0;
    for (int layer = 0; layer <= maxLayer; ++layer) {
        ForEachObjectOnLayer(e, layer, maxFrame, [&](OBJECT_HANDLE o) {
            EFFECT_HANDLE list[64] = {};
            const int n = e->get_effect_list ? e->get_effect_list(o, list, 64) : 0;
            for (int i = 0; i < n; ++i) {
                const std::wstring nm = CopyEffectName(e, list[i]);
                if (nm != L"ProxyLayer") continue;
                e->set_effect_item_value(list[i], L"このレイヤーは元画像を維持", on ? "1" : "0");
                ++changed;
            }
      });
    }
    if (changed && e->set_edited_state) e->set_edited_state();
    return changed;
}
static void OnMenuKeepAll(EDIT_SECTION* e) {
    LogF(L"AutoProxy[menu]: keep original on %d layer(s)", SetKeepAll(e, true));
}
static void OnMenuRestoreAll(EDIT_SECTION* e) {
    LogF(L"AutoProxy[menu]: resume proxy on %d layer(s)", SetKeepAll(e, false));
}
static void OnMenuAutoProxy(EDIT_SECTION* e) {
    const bool next = !g_auto_proxy.load();
    g_auto_proxy.store(next);
    WritePrefSwitch(next);              // survives restart; new projects inherit it
    g_watch_dirty.store(true);
    // A menu callback runs INSIDE an edit lock, and select_scene() is
    // explicitly forbidden while locked. Defer the whole-project pass to the
    // UI-thread timer window so it starts after this callback returns.
    if (g_timer_hwnd && IsWindow(g_timer_hwnd)) {
        PostMessageW(g_timer_hwnd, kMsgAutoProxyAll, next ? 1 : 0, 0);
        LogF(L"AutoProxy[menu]: queued whole-project pass, mode=%s",
             next ? L"ON" : L"OFF");
    } else {
        const int n = ConvertScene(e, next);   // fallback: current scene only
        LogF(L"AutoProxy[menu]: converted %d object(s) in current scene, mode=%s",
             n, next ? L"ON" : L"OFF");
    }
}

// Single gateway to EDIT_HANDLE::call_edit_section_param(). Off-thread calls
// (test harness workers, future code) are marshalled to the UI thread through
// the timer window instead of touching the host directly. This is the fix for
// the deterministic 0xc0000005 startup crash on a real installation.
static bool CallEditSection(void* param,
                            void (*thunk)(void*, EDIT_SECTION*)) {
    if (!g_edit || !g_edit->call_edit_section_param || !thunk) return false;
    if (OnHostUiThread())
        return g_edit->call_edit_section_param(param, thunk);
    if (!g_timer_hwnd || !IsWindow(g_timer_hwnd)) return false;
    EditJob* job = new (std::nothrow) EditJob{
        param, thunk, CreateEventW(nullptr, TRUE, FALSE, nullptr), false };
    if (!job || !job->done) { delete job; return false; }
    if (!PostMessageW(g_timer_hwnd, kMsgEditJob, 0,
                      reinterpret_cast<LPARAM>(job))) {
        CloseHandle(job->done); delete job; return false;
    }
    // The UI thread pumps WM_TIMER / our job message. Never wait forever:
    // during shutdown or a modal loop the message may never arrive.
    if (WaitForSingleObject(job->done, 5000) != WAIT_OBJECT_0) {
        // Deliberately leak the small job: the UI thread may still signal it.
        Log(L"AutoProxy: edit-job marshal timed out (host busy)");
        return false;
    }
    const bool ok = job->ok;
    CloseHandle(job->done);
    delete job;
    return ok;
}

// Drive the same conversion from OUTSIDE a menu click. Conversion is
// idempotent: an object already using ProxyLayer is skipped, so a "no new
// objects" pass is cheap and never marks the project dirty.
struct AutoReq { int enable; int result; const wchar_t* reason; };
static void AutoProxyThunk(void* p, EDIT_SECTION* e) {
    AutoReq* r = static_cast<AutoReq*>(p);
    r->result = ConvertScene(e, r->enable != 0);
}
static int RunAutoProxy(int enable, const wchar_t* reason) {
    if (!g_edit || !g_edit->call_edit_section_param) return -2;
    AutoReq req{ enable, -1, reason };
    if (!CallEditSection(&req, &AutoProxyThunk)) return -1;
    if (std::wcscmp(reason, L"watch") != 0 || req.result > 0)
        LogF(L"AutoProxy[%s]: converted %d object(s), mode=%s",
             reason, req.result, enable ? L"ON" : L"OFF");
    return req.result;
}

// ---------------------------------------------------------------------------
// WHOLE-PROJECT toggle.
// EDIT_SECTION only ever addresses the CURRENT scene. PV.aup2 has 21 scenes
// and 114 画像ファイル objects, but scene 0 (主合成) contains ZERO of them -
// it is all シーン / テキスト / 音声ファイル. A single-scene pass therefore
// reported "converted 0 object(s)" even though the plugin was working.
// enum_scene_name() + select_scene() let us visit every scene; select_scene()
// is forbidden inside a read/edit lock, so this MUST run on the UI thread and
// OUTSIDE any call_edit_section_param() callback. The original scene is
// restored at the end so the user never loses their place.
// ---------------------------------------------------------------------------
struct SceneIdList { std::vector<int> ids; };
static void EnumSceneCb(void* p, LPCWSTR /*name*/, int scene_id) {
    static_cast<SceneIdList*>(p)->ids.push_back(scene_id);
}
struct AllScenesGuard {
    AllScenesGuard() { g_in_all_scenes.store(true); }
    ~AllScenesGuard() { g_in_all_scenes.store(false); }
};
static int ConvertAllScenes(bool enable) {
    if (!OnHostUiThread()) return -3;
    if (g_in_all_scenes.load()) return -5;
    if (!g_edit || !g_edit->call_edit_section_param) return -2;
    if (g_edit->get_edit_state &&
        g_edit->get_edit_state() != EDIT_HANDLE::EDIT_STATE_EDIT) return -4;
    AllScenesGuard guard;

    EDIT_INFO info{};
    if (g_edit->get_edit_info) g_edit->get_edit_info(&info, sizeof(info));
    const int original = info.scene_id;
    SceneIdList list;
    if (g_edit->enum_scene_name) g_edit->enum_scene_name(&list, &EnumSceneCb);
    const bool canSwitch = (g_edit->select_scene != nullptr);

    int total = 0, touched = 0, failed = 0;
    // Known-good path FIRST: always handle the scene the user is looking at.
    // This is also the fallback if scene enumeration/switching is unavailable,
    // so the new code can never be worse than the old single-scene behaviour.
    AutoReq cur{ enable ? 1 : 0, -1, L"all-scenes-current" };
    if (CallEditSection(&cur, &AutoProxyThunk) && cur.result > 0) {
        total += cur.result; ++touched;
    }
    // Then visit every OTHER scene and restore the original at the end.
    if (canSwitch) {
        for (int id : list.ids) {
            if (id == original) continue;
            if (!g_edit->select_scene(id)) { ++failed; continue; }
            AutoReq req{ enable ? 1 : 0, -1, L"all-scenes" };
            if (!CallEditSection(&req, &AutoProxyThunk)) { ++failed; continue; }
            if (req.result > 0) { total += req.result; ++touched; }
        }
        if (original >= 0 && !list.ids.empty()) g_edit->select_scene(original);
    }
    g_watch_dirty.store(true);
    LogF(L"AutoProxy[all-scenes]: %u scene(s) listed, %d object(s) changed "
         L"in %d scene(s), %d select failed, switching=%s, mode=%s",
         (unsigned)list.ids.size(), total, touched, failed,
         canSwitch ? L"ON" : L"OFF (fallback)", enable ? L"ON" : L"OFF");
    return total;
}

// Cross-layer protection must also work when the global auto-proxy switch is
// OFF (users may add ProxyLayer by hand, or the preference may have failed to
// save). This pass ONLY flips the opt-out on already-proxied sampled layers;
// it never converts or restores anything.
static int ProtectScene(EDIT_SECTION* e) {
    if (!e || !e->find_object) return 0;
    EDIT_INFO info{};
    if (g_edit && g_edit->get_edit_info) g_edit->get_edit_info(&info, sizeof(info));
    const int maxLayer = std::min(std::max(info.layer_max, 0), 199);
    const int maxFrame = std::min(std::max(info.frame_max, 0), 19999);
    const ProtectedLayers prot = CollectProtectedLayers(e, maxLayer, maxFrame);
    if (prot.layers.empty() && prot.objects.empty()) return 0;
    int changed = 0;
    for (int layer = 0; layer <= maxLayer; ++layer) {
        const bool wholeLayer = prot.layers.count(layer) != 0;
        ForEachObjectOnLayer(e, layer, maxFrame, [&](OBJECT_HANDLE o) {
            if (wholeLayer || prot.objects.count(o))
                changed += SetKeepOriginal(e, o, true);
        });
    }
    if (changed && e->set_edited_state) e->set_edited_state();
    return changed;
}
struct ProtectReq { int result; };
static void ProtectThunk(void* p, EDIT_SECTION* e) {
    static_cast<ProtectReq*>(p)->result = ProtectScene(e);
}
static int RunProtectOnly() {
    if (!g_edit || !g_edit->call_edit_section_param) return -2;
    ProtectReq req{ -1 };
    if (!CallEditSection(&req, &ProtectThunk)) return -1;
    if (req.result > 0)
        LogF(L"AutoProxy[protect]: %d sampled layer(s) kept at full resolution",
             req.result);
    return req.result;
}

//------------------------------------------------------------------------------
// A' video-proxy export gate (P2, 2026-11-20)
//
// Picture proxies live entirely inside the filter: the project file is never
// modified, so the export gate is a per-frame read of get_edit_state() that
// falls back to L0. Video proxies are different: P1 rewrites ファイル and
// 拡大率 in the project, so an export MUST put those values back, while
// call_edit_section() fails once output is running (plugin2.h:734).
//
// Real-host probe (host-test/p2-probe/P2_PROBE_REPORT.md) proved that when
// WM_KEYDOWN VK_F9 reaches the UI thread the host is still EDIT_STATE_EDIT and
// call_edit_section() succeeds. We hook exactly that moment, restore the
// original media + original scale for every 動画ファイル object carrying P1
// metadata, then re-apply the proxy after output ends.
//
// Objects WITHOUT the metadata are untouched, so F9 stays a complete no-op on
// ordinary image projects. Scene switching follows ConvertAllScenes(): UI
// thread, outside any edit callback.
//------------------------------------------------------------------------------
struct VideoProxyRec {
    std::string origFile, origScale, proxyFile, proxyScale;
    int scene = 0, layer = 0, frame = 0;
};
static std::mutex g_vp_mu;
static std::unordered_map<int, std::vector<VideoProxyRec>> g_vp_by_scene;
static HHOOK g_vp_getmsg_hook = nullptr;

struct VPSceneReq {
    std::vector<VideoProxyRec> recs;
    int found = 0;
    int changed = 0;
    bool restore = true;
};

// Runs inside call_edit_section_param(): collect the objects P1 converted.
// P1 writes 元の動画ファイル / ProxyLayer動画プロキシ into the 動画ファイル
// effect block and 元の拡大率 into the 標準描画 block. If the host drops
// unknown items this scan simply finds nothing - logged explicitly, never
// guessed.
// v2 (2026-11-20): the real host DROPS unknown .aup2 items on load. The
// diagnostic run proved it: objects=1 video=1 file=1 scale=1 but
// metaFile=0 metaScale=0, i.e. 元の動画ファイル / 元の拡大率 never reach
// get_effect_item_value(). So read them straight from the project file text
// instead. PROJECT_FILE::get_project_file_path() (plugin2.h:1001) gives us the
// path inside the edit callback; the strings are UTF-8, exactly what
// set_object_item_value() expects. Standard items (ファイル / 拡大率) are
// still available through the SDK if needed, but the text is authoritative.
struct VPProjectMeta {
    int scene = 0, objId = -1, layer = -1, frame = 0;
    std::string curFile, origFile, curScale, origScale;
};

static LPCWSTR __declspec(noinline) VPGetProjectPathRaw(EDIT_SECTION* e) {
    __try {
        if (!e || !e->get_project_file || !g_edit) return nullptr;
        PROJECT_FILE* pf = e->get_project_file(g_edit);
        if (!pf || !pf->get_project_file_path) return nullptr;
        return pf->get_project_file_path();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

// P3-2 stage 3: defined in the VPG block below. The plugin-maintained map
// file is the PRIMARY metadata source for online-converted projects: the host
// drops unknown .aup2 items, so 元の動画ファイル lines written in-process can
// never be read back, and the disk text does not change until a manual save.
static bool VPGReadMapFile(const std::wstring& project,
                           std::vector<VideoProxyRec>* out);
static bool VPGParseScale(const std::string& s, double* out);

static bool VPReadProjectMeta(const std::wstring& path,
                              std::vector<VideoProxyRec>* out) {
    if (path.empty() || !out) return false;
    // Stage 3: plugin map file FIRST. Empty/missing map falls back to the
    // disk project text (P1 offline-converted projects keep working).
    if (VPGReadMapFile(path, out) && !out->empty()) {
        LogF(L"VideoProxy[scan]: meta=mapfile recs=%u", (unsigned)out->size());
        return true;
    }
    out->clear();
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    const DWORD size = GetFileSize(h, nullptr);
    std::string text;
    if (size > 0 && size < 64u * 1024u * 1024u) {
        text.resize(size);
        DWORD got = 0;
        ReadFile(h, &text[0], size, &got, nullptr);
        text.resize(got);
    }
    CloseHandle(h);
    if (text.size() >= 3 && (unsigned char)text[0] == 0xEF &&
        (unsigned char)text[1] == 0xBB && (unsigned char)text[2] == 0xBF)
        text.erase(0, 3);
    auto ToInt = [](const std::string& s) {
        int v = 0;
        for (char c : s) {
            if (c < '0' || c > '9') break;
            v = v * 10 + (c - '0');
        }
        return v;
    };
    std::unordered_map<int, VPProjectMeta> objs;
    int scene = 0, objId = -1;
    bool inEffect = false;
    size_t pos = 0;
    while (pos < text.size()) {
        const size_t end = text.find('\n', pos);
        std::string line = (end == std::string::npos)
            ? text.substr(pos) : text.substr(pos, end - pos);
        pos = (end == std::string::npos) ? text.size() : end + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        if (line[0] == '[') {
            const size_t close = line.find(']');
            if (close == std::string::npos) continue;
            const std::string head = line.substr(1, close - 1);
            if (head.rfind("scene.", 0) == 0) {
                scene = ToInt(head.substr(6));
                objId = -1; inEffect = false;
            } else {
                const int n = ToInt(head);
                if (head.find('.') == std::string::npos) {
                    objId = n; inEffect = false;
                    VPProjectMeta& m = objs[scene * 100000 + n];
                    m.scene = scene; m.objId = n;
                } else {
                    inEffect = true;
                }
            }
            continue;
        }
        if (objId < 0) continue;
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string k = line.substr(0, eq);
        const std::string v = line.substr(eq + 1);
        VPProjectMeta& m = objs[scene * 100000 + objId];
        if (!inEffect) {
            if (k == "layer") m.layer = ToInt(v);
            else if (k == "frame") {
                const size_t comma = v.find(',');
                m.frame = ToInt(comma == std::string::npos ? v : v.substr(0, comma));
            }
        } else {
            if (k == "ファイル") m.curFile = v;
            else if (k == "元の動画ファイル") m.origFile = v;
            else if (k == "拡大率") m.curScale = v;
            else if (k == "元の拡大率") m.origScale = v;
        }
    }
    for (const auto& kv : objs) {
        const VPProjectMeta& m = kv.second;
        if (m.layer < 0 || m.origFile.empty() || m.curFile.empty()) continue;
        VideoProxyRec rec;
        rec.scene      = m.scene;
        rec.layer      = m.layer;
        rec.frame      = m.frame;
        rec.origFile   = m.origFile;
        rec.proxyFile  = m.curFile;
        rec.origScale  = m.origScale;
        rec.proxyScale = m.curScale;
        out->push_back(rec);
    }
    LogF(L"VideoProxy[scan]: meta=projecttext recs=%u", (unsigned)out->size());
    return true;
}

static void VPScanThunk(void* p, EDIT_SECTION* e) {
    VPSceneReq* r = static_cast<VPSceneReq*>(p);
    if (!e || !r) return;
    EDIT_INFO info{};
    if (g_edit && g_edit->get_edit_info) g_edit->get_edit_info(&info, sizeof(info));
    LPCWSTR raw = VPGetProjectPathRaw(e);
    const std::wstring path = raw ? std::wstring(raw) : std::wstring();
    LogF(L"VideoProxy[scan]: scene=%d project=%s",
         info.scene_id, path.empty() ? L"(unset)" : path.c_str());
    std::vector<VideoProxyRec> all;
    const bool ok = VPReadProjectMeta(path, &all);
    LogF(L"VideoProxy[scan]: projectMeta ok=%d total=%u",
         (int)ok, (unsigned)all.size());
    for (const VideoProxyRec& rec : all)
        if (rec.scene == info.scene_id) r->recs.push_back(rec);
    r->found = (int)r->recs.size();
    LogF(L"VideoProxy[scan]: done scene=%d found=%d", info.scene_id, r->found);
}

static void VPApplyThunk(void* p, EDIT_SECTION* e) {
    VPSceneReq* r = static_cast<VPSceneReq*>(p);
    if (!e || !e->set_object_item_value || !e->find_object) return;
    int verified = 0, mismatch = 0;
    for (const VideoProxyRec& rec : r->recs) {
        OBJECT_HANDLE o = e->find_object(rec.layer, rec.frame);
        if (!o) continue;
        const std::string& file  = r->restore ? rec.origFile  : rec.proxyFile;
        const std::string& scale = r->restore ? rec.origScale : rec.proxyScale;
        if (file.empty()) continue;
        bool ok = e->set_object_item_value(
            o, L"動画ファイル", L"ファイル", file.c_str());
        if (!scale.empty())
            ok = e->set_object_item_value(
                o, L"標準描画", L"拡大率", scale.c_str()) && ok;
        // set_object_item_value() returning true is not proof. Read the two
        // standard items back through the SDK and compare. (The host may
        // normalise path separators, so also log both lengths.)
        if (ok && e->get_effect_list && e->get_effect_item_value) {
            EFFECT_HANDLE list[64] = {};
            const int n = e->get_effect_list(o, list, 64);
            std::string readFile, readScale;
            for (int i = 0; i < n; ++i) {
                const std::wstring name = CopyEffectName(e, list[i]);
                if (name == L"動画ファイル")
                    readFile = CopyItem(e, list[i], L"ファイル");
                else if (name == L"標準描画")
                    readScale = CopyItem(e, list[i], L"拡大率");
            }
            const bool fileOk = (readFile == file);
            const bool scaleOk = scale.empty() || (readScale == scale);
            if (verified + mismatch < 2)
                LogF(L"VideoProxy[apply]: readback file=%d scale=%d "
                     L"wroteLen=%u readLen=%u scaleWroteLen=%u scaleReadLen=%u",
                     (int)fileOk, (int)scaleOk,
                     (unsigned)file.size(), (unsigned)readFile.size(),
                     (unsigned)scale.size(), (unsigned)readScale.size());
            if (fileOk && scaleOk) ++verified; else ++mismatch;
        }
        if (ok) ++r->changed;
    }
    LogF(L"VideoProxy[apply]: %s verified=%d mismatch=%d changed=%d",
         r->restore ? L"restore" : L"re-apply",
         verified, mismatch, r->changed);
    if (r->changed && e->set_edited_state) e->set_edited_state();
}

// Scene switching must happen on the UI thread and OUTSIDE any edit callback
// (plugin2.h:905); mirrors the proven ConvertAllScenes() pattern.
static int VPForAllScenes(bool restore) {
    if (!OnHostUiThread()) return -3;
    if (g_in_all_scenes.load()) return -5;
    if (!g_edit || !g_edit->call_edit_section_param) return -2;
    if (g_edit->get_edit_state &&
        g_edit->get_edit_state() != EDIT_HANDLE::EDIT_STATE_EDIT) return -4;
    AllScenesGuard guard;
    EDIT_INFO info{};
    if (g_edit->get_edit_info) g_edit->get_edit_info(&info, sizeof(info));
    const int original = info.scene_id;
    SceneIdList scenes;
    if (g_edit->enum_scene_name) g_edit->enum_scene_name(&scenes, &EnumSceneCb);
    std::vector<int> ids;
    ids.push_back(original);
    if (g_edit->select_scene)
        for (int id : scenes.ids) if (id != original) ids.push_back(id);

    int total = 0, found = 0, failed = 0;
    for (int id : ids) {
        if (id != original && g_edit->select_scene && !g_edit->select_scene(id)) {
            ++failed; continue;
        }
        VPSceneReq req;
        req.restore = restore;
        if (restore) {
            if (!CallEditSection(&req, &VPScanThunk)) { ++failed; continue; }
            found += req.found;
            if (req.found == 0) continue;
            std::lock_guard<std::mutex> lk(g_vp_mu);
            g_vp_by_scene[id] = req.recs;
        } else {
            {
                std::lock_guard<std::mutex> lk(g_vp_mu);
                auto it = g_vp_by_scene.find(id);
                if (it != g_vp_by_scene.end()) req.recs = it->second;
            }
            if (req.recs.empty()) continue;
        }
        if (!CallEditSection(&req, &VPApplyThunk)) { ++failed; continue; }
        total += req.changed;
    }
    if (g_edit->select_scene && original >= 0 && ids.size() > 1)
        g_edit->select_scene(original);
    if (!restore) {
        std::lock_guard<std::mutex> lk(g_vp_mu);
        g_vp_by_scene.clear();
    }
    LogF(L"VideoProxy[export]: %s -> found=%d changed=%d sceneFail=%d sceneCount=%u",
         restore ? L"restore" : L"re-apply", found, total, failed,
         (unsigned)ids.size());
    return total;
}

static void VideoProxyOnF9() {
    if (!OnHostUiThread()) return;
    if (g_edit && g_edit->get_edit_state &&
        g_edit->get_edit_state() != EDIT_HANDLE::EDIT_STATE_EDIT) return;
    if (g_vp_armed.load()) return;
    const DWORD t0 = GetTickCount();
    const int n = VPForAllScenes(true);
    LogF(L"VideoProxy[export]: F9 gate restored %d object(s) in %u ms",
         n, (unsigned)(GetTickCount() - t0));
    if (n > 0) {
        g_vp_saving.store(false);
        g_vp_restore_pending.store(false);
        g_vp_f9_tick.store(GetTickCount());
        g_vp_armed.store(true);
    }
}

static LRESULT CALLBACK VPGetMsgHook(int code, WPARAM wp, LPARAM lp) {
    if (code >= 0 && lp) {
        const MSG* m = reinterpret_cast<const MSG*>(lp);
        if (m->message == WM_KEYDOWN && m->wParam == VK_F9) {
            Log(L"VideoProxy[export]: F9 intercepted");
            VideoProxyOnF9();
        }
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

static void VideoProxyInstallHooks() {
    if (g_vp_getmsg_hook) return;
    g_vp_getmsg_hook = SetWindowsHookExW(WH_GETMESSAGE, &VPGetMsgHook,
                                         nullptr, GetCurrentThreadId());
    LogF(L"VideoProxy[export]: F9 hook=%p tid=%lu",
         (void*)g_vp_getmsg_hook, (unsigned long)GetCurrentThreadId());
}
static void VideoProxyRemoveHooks() {
    if (g_vp_getmsg_hook) {
        UnhookWindowsHookEx(g_vp_getmsg_hook);
        g_vp_getmsg_hook = nullptr;
    }
}
static void VideoProxyOnState(int state) {
    if (state == EDIT_HANDLE::EDIT_STATE_SAVE) {
        g_vp_saving.store(true);
        Log(L"VideoProxy[export]: EDIT_STATE_SAVE observed");
    } else if (state == EDIT_HANDLE::EDIT_STATE_EDIT &&
               g_vp_saving.exchange(false)) {
        g_vp_restore_pending.store(true);
        Log(L"VideoProxy[export]: output ended -> proxy re-apply queued");
    }
}
static void VideoProxyExportTick() {
    const bool edit = (!g_edit || !g_edit->get_edit_state ||
                       g_edit->get_edit_state() == EDIT_HANDLE::EDIT_STATE_EDIT);
    if (g_vp_restore_pending.load() && g_vp_armed.load()) {
        if (!edit) return;                      // keep the pending flag
        g_vp_restore_pending.store(false);
        const int n = VPForAllScenes(false);
        LogF(L"VideoProxy[export]: re-applied proxy on %d object(s)", n);
        g_vp_armed.store(false);
        return;
    }
    // F9 pressed but the user cancelled the dialog: no SAVE ever started.
    // Roll back after 2 minutes so preview speed is not left degraded.
    if (g_vp_armed.load() && !g_vp_saving.load() && edit) {
        const DWORD t = g_vp_f9_tick.load();
        if (t && (GetTickCount() - t) > 120000) {
            Log(L"VideoProxy[export]: no output within 120s -> rolling back");
            const int n = VPForAllScenes(false);
            LogF(L"VideoProxy[export]: rolled back %d object(s)", n);
            g_vp_armed.store(false);
        }
    }
}

// --- Test-only headless short export (marker gated) ---------------------------
// Driver presses F9 (A' restore) then creates proxy-vpgo.on. This worker then
// starts a real file output through EDIT_HANDLE::output_file(), which must be
// called from a delayed worker outside any edit/reference lock
// (ExportProbe.cpp:7-10). No save dialog => fully controlled output path, and
// the 3-frame project keeps the uncompressed AVI around tens of MB.
static std::thread g_vp_export_thread;
static std::atomic<bool> g_vp_export_stop{ false };

static bool __declspec(noinline) VPCallOutput(EDIT_HANDLE* e, LPCWSTR path) {
    __try {
        return e->output_file(path, L"AVIファイル出力", nullptr, nullptr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
static std::wstring VPReadExportMarker() {
    const std::wstring mp = PluginDataFile(L"proxy-vpexport.on");
    if (mp.empty()) return L"";
    HANDLE h = CreateFileW(mp.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return L"";
    char buf[1024] = {};
    DWORD got = 0;
    ReadFile(h, buf, sizeof(buf) - 1, &got, nullptr);
    CloseHandle(h);
    std::string line;
    for (DWORD i = 0; i < got; ++i) {
        if (buf[i] == '\r' || buf[i] == '\n') break;
        line.push_back(buf[i]);
    }
    return line.empty() ? std::wstring() : Utf8ToWide(line.c_str());
}
static void VPExportWorker() {
    bool go = false;
    for (int i = 0; i < 1800 && !g_vp_export_stop.load(); ++i) {
        const std::wstring gp = PluginDataFile(L"proxy-vpgo.on");
        if (!gp.empty() &&
            GetFileAttributesW(gp.c_str()) != INVALID_FILE_ATTRIBUTES) {
            go = true; break;
        }
        Sleep(100);
    }
    if (!go || g_vp_export_stop.load()) {
        Log(L"VideoProxy[test]: go marker not seen, no output");
        return;
    }
    for (int i = 0; i < 20 && !g_vp_export_stop.load(); ++i) Sleep(100);
    if (g_vp_export_stop.load() || !g_edit || !g_edit->output_file) return;
    const std::wstring path = VPReadExportMarker();
    if (path.empty()) {
        Log(L"VideoProxy[test]: marker has no output path");
        return;
    }
    LogF(L"VideoProxy[test]: output_file(%s) starting", path.c_str());
    const bool ok = VPCallOutput(g_edit, path.c_str());
    LogF(L"VideoProxy[test]: output_file -> %d", (int)ok);
}

// Periodic passes run on the HOST UI THREAD via a hidden message-only window.
// A std::thread used to do this and crashed aviutl2.exe deterministically
// (see the EDIT_SECTION note near the globals). The window is created in
// RegisterPlugin(), which the host calls on its UI thread.
static DWORD s_lastScan = 0, s_lastProtect = 0;
static bool  s_inPeriodicPass = false;
static void RunPeriodicPass() {
    if (s_inPeriodicPass) return;                 // never re-enter
    if (g_in_all_scenes.load()) return;           // never fight a scene switch
    if (!g_edit || !g_edit->get_edit_state) return;
    if (g_edit->get_edit_state() != EDIT_HANDLE::EDIT_STATE_EDIT) return;
    s_inPeriodicPass = true;
    VideoProxyExportTick();
    const DWORD now = GetTickCount();
    if (g_auto_proxy.load()) {
        if (g_watch_dirty.load() || (now - s_lastScan) >= 5000) {
            g_watch_dirty.store(false);
            s_lastScan = now;
            RunAutoProxy(1, L"watch");
        }
    } else if (g_watch_dirty.load() && (now - s_lastProtect) >= 5000) {
        // Cross-layer protection is independent of the switch, but scanning
        // the whole timeline on every idle tick would freeze the UI. Only a
        // real object/scene change wakes this pass.
        g_watch_dirty.store(false);
        s_lastProtect = now;
        RunProtectOnly();
    }
    s_inPeriodicPass = false;
}
static LRESULT CALLBACK TimerWndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_TIMER && w == 1) {
        RunPeriodicPass();
        return 0;
    }
    if (m == WM_TIMER && w == 2) {
        // P3-2 stage 1: delayed retry when the host was not in EDIT state yet.
        KillTimer(h, 2);
        RunVideoProxyGenerate();
        return 0;
    }
    if (m == WM_TIMER && w == 3) {
        // P3-2 stage 2: same retry pattern for the apply pass.
        KillTimer(h, 3);
        RunVideoProxyApply();
        return 0;
    }
    if (m == kMsgEditJob) {
        EditJob* job = reinterpret_cast<EditJob*>(l);
        if (job) {
            job->ok = (g_edit && g_edit->call_edit_section_param)
                ? g_edit->call_edit_section_param(job->param, job->thunk)
                : false;
            SetEvent(job->done);
        }
        return 0;
    }
    if (m == kMsgAutoProxyAll) {
        // Deferred from the menu callback (which owns an edit lock). By the
        // time this message is dispatched the lock is released.
        ConvertAllScenes(w != 0);
        return 0;
    }
    if (m == kMsgVPGAll) {
        // P3-2 stage 1: same deferral pattern - the menu callback owns an
        // edit lock, so the scene walk must start after it returns.
        RunVideoProxyGenerate();
        return 0;
    }
    if (m == kMsgVPApply) {
        // P3-2 stage 2: posted by the transcode worker AFTER it finished, so
        // this runs on the UI thread with the worker already gone.
        RunVideoProxyApply();
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}
static void CreateTimerWindow() {
    if (g_timer_hwnd) return;
    WNDCLASSEXW wc = {};
    wc.cbSize        = sizeof(wc);
    wc.lpfnWndProc   = &TimerWndProc;
    wc.hInstance     = GetModuleHandleW(nullptr);
    wc.lpszClassName = kTimerClass;
    if (!RegisterClassExW(&wc)) {
        LogF(L"Timer: RegisterClassExW failed (%u)", GetLastError());
        return;
    }
    g_timer_hwnd = CreateWindowExW(0, kTimerClass, L"ProxyLayer timer", 0,
        0, 0, 0, 0, HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!g_timer_hwnd) {
        Log(L"Timer: CreateWindowExW failed (periodic passes disabled)");
        return;
    }
    SetTimer(g_timer_hwnd, 1, 2000, nullptr);
    LogF(L"Timer: UI-thread 2s periodic pass installed (uiThread=%u)",
         g_ui_thread);
}

// TEST ONLY: if a marker file is deployed, exercise the complete one-switch
// lifecycle unattended. Production packages never contain that marker.
static std::thread       g_autotest_thread;
static std::atomic<bool> g_autotest_stop{ false };
static bool AutoTestMarkerExists() {
    const std::wstring p = PluginDataFile(L"proxy-autotest.on");
    return !p.empty() && GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES;
}

// Simulates the user dropping a NEW big image onto an empty layer AFTER the
// switch was already on. The watcher must pick it up with no interaction.
static void AddImageThunk(void*, EDIT_SECTION* e) {
    std::string path;
    for (int layer = 0; layer <= 12 && path.empty(); ++layer) {
        OBJECT_HANDLE x = e->find_object ? e->find_object(layer, 0) : nullptr;
        if (!x) continue;
        EFFECT_HANDLE list[16] = {};
        const int n = e->get_effect_list ? e->get_effect_list(x, list, 16) : 0;
        for (int i = 0; i < n; ++i)
            if (ReadSourcePath(e, list[i], &path)) break;
    }
    if (path.empty() || !e->create_object) {
        Log(L"AutoProxy[test]: cannot add object (no source path or API)");
        return;
    }
    OBJECT_HANDLE o = e->create_object(L"画像ファイル", 8, 0, 30);
    if (!o) { Log(L"AutoProxy[test]: create_object failed"); return; }
    const bool ok = e->set_object_item_value
        ? e->set_object_item_value(o, L"画像ファイル", L"ファイル", path.c_str())
        : false;
    if (e->set_edited_state) e->set_edited_state();
    LogF(L"AutoProxy[test]: added 1 new image object (path set=%d)", (int)ok);
}
static void AutoTestWorker() {
    for (int i = 0; i < 120 && !g_autotest_stop.load(); ++i) Sleep(100);
    if (g_autotest_stop.load()) return;
    Log(L"AutoProxy[test]: marker found - flipping the switch ON (persistent)");
    WritePrefSwitch(true);
    g_auto_proxy.store(true);
    RunAutoProxy(1, L"test");

    for (int i = 0; i < 30 && !g_autotest_stop.load(); ++i) Sleep(100);
    if (g_autotest_stop.load()) return;
    if (g_edit && g_edit->call_edit_section_param) {
        int dummy = 0;
        CallEditSection(&dummy, &AddImageThunk);
    }
    g_watch_dirty.store(true);

    for (int i = 0; i < 60 && !g_autotest_stop.load(); ++i) Sleep(100);
    if (g_autotest_stop.load()) return;
    Log(L"AutoProxy[test]: flipping the switch OFF - restoring original inputs");
    WritePrefSwitch(false);
    const int n = RunAutoProxy(0, L"test");
    g_auto_proxy.store(false);
    LogF(L"AutoProxy[test]: restore converted %d object(s), mode=OFF", n);
}

//------------------------------------------------------------------------------
// Settings window.
//
// v0.2 first used register_window_client() (SDK WindowClient.cpp sample).
// That is WRONG for a settings dialog: the host converts the HWND into a
// borderless WS_CHILD, so there is no caption, no system menu, no X, and
// WM_CLOSE is never delivered -> once shown it can never be closed. The host
// also shrinks the client area, which clipped and overlapped our static text.
//
// Follow oov/aviutl2_gcmzdrops2 (src/c/config_dialog.rc + config_dialog.c):
// a real settings dialog is WS_POPUPWINDOW | WS_CAPTION, owned by the host
// HWND, with an explicit way out (IDOK/IDCANCEL -> EndDialog, caption X).
// Our switch applies immediately, so instead of OK/Cancel we use an owned
// popup with WM_CLOSE -> SW_HIDE (keeps the HWND so the menu can reopen it),
// an explicit 关闭 button, and a TOGGLING menu item.
//------------------------------------------------------------------------------
// --- P3: encoder backend preference --------------------------------------
// The transcode tool chain (tools/make_video_proxy.py, shipped in the release
// zips) is no longer tied to QSVEncC. The panel lets the user pick a backend,
// persist it globally, and test whether that encoder exists on this machine.
static const char*    kEncoderChoicesA[] = {
    "auto", "qsvencc", "nvenc", "ffmpeg", "custom"
};
static const wchar_t* kEncoderChoicesW[] = {
    L"auto", L"QSVEncC", L"NVEncC", L"ffmpeg", L"custom"
};
static const int kEncoderCount = 5;

static std::string ReadEncoderPref() {
    const std::wstring p = PluginDataFile(L"proxy-encoder.txt");
    if (p.empty()) return "auto";
    HANDLE h = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return "auto";
    char buf[256] = {};
    DWORD got = 0;
    ReadFile(h, buf, sizeof(buf) - 1, &got, nullptr);
    CloseHandle(h);
    std::string line;
    for (DWORD i = 0; i < got; ++i) {
        if (buf[i] == '\r' || buf[i] == '\n') break;
        line.push_back(buf[i]);
    }
    for (int i = 0; i < kEncoderCount; ++i)
        if (line == kEncoderChoicesA[i]) return line;
    return "auto";
}

static void WriteEncoderPref(const std::string& value) {
    const std::wstring p = PluginDataFile(L"proxy-encoder.txt");
    if (p.empty()) return;
    HANDLE h = CreateFileW(p.c_str(), GENERIC_WRITE, 0, nullptr,
                            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    WriteFile(h, value.c_str(), (DWORD)value.size(), &written, nullptr);
    CloseHandle(h);
    LogF(L"Panel: encoder preference saved = %hs", value.c_str());
}

struct EncoderSpec {
    const wchar_t* env;
    const wchar_t* exe;
    const wchar_t* knownPath;
};
static const EncoderSpec kEncoderSpecs[] = {
    { L"PROXYLAYER_QSVENCC", L"QSVEncC64.exe",
      L"C:\\ProgramData\\aviutl2\\Plugin\\exe_files\\QSVEncC\\x64\\QSVEncC64.exe" },
    { L"PROXYLAYER_NVENCC", L"NVEncC64.exe",
      L"C:\\ProgramData\\aviutl2\\Plugin\\exe_files\\NVEncC\\x64\\NVEncC64.exe" },
    { L"PROXYLAYER_FFMPEG", L"ffmpeg.exe", nullptr },
};
static const char* kEncoderAutoOrder[] = { "qsvencc", "nvenc", "ffmpeg" };

static bool FindEncoderExe(const std::string& backend, std::wstring* out) {
    if (backend == "custom") {
        wchar_t buf[1024] = {};
        if (GetEnvironmentVariableW(L"PROXYLAYER_ENCODER_EXE", buf, 1024) &&
            buf[0] && GetFileAttributesW(buf) != INVALID_FILE_ATTRIBUTES) {
            *out = buf;
            return true;
        }
        return false;
    }
    if (backend == "auto") {
        for (const char* name : kEncoderAutoOrder)
            if (FindEncoderExe(name, out)) return true;
        return false;
    }
    int idx = -1;
    if (backend == "qsvencc") idx = 0;
    else if (backend == "nvenc") idx = 1;
    else if (backend == "ffmpeg") idx = 2;
    if (idx < 0) return false;
    const EncoderSpec& s = kEncoderSpecs[idx];
    wchar_t buf[1024] = {};
    if (GetEnvironmentVariableW(s.env, buf, 1024) && buf[0] &&
        GetFileAttributesW(buf) != INVALID_FILE_ATTRIBUTES) {
        *out = buf;
        return true;
    }
    wchar_t found[MAX_PATH] = {};
    if (SearchPathW(nullptr, s.exe, nullptr, MAX_PATH, found, nullptr)) {
        *out = found;
        return true;
    }
    if (s.knownPath &&
        GetFileAttributesW(s.knownPath) != INVALID_FILE_ATTRIBUTES) {
        *out = s.knownPath;
        return true;
    }
    return false;
}

// Runs the selected encoder with --version and reports availability. This is
// only a probe: no transcode, no project change, no output file.
static std::wstring TestEncoderBackend(const std::string& backend) {
    std::wstring exe;
    if (!FindEncoderExe(backend, &exe)) {
        return T(L"encoder_missing", L"見つかりません / not found") +
               std::wstring(L"  (set PROXYLAYER_* or install the encoder)");
    }
    std::wstring cmd = L"\"" + exe + L"\" --version";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE,
                             CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    if (!ok) {
        return T(L"encoder_missing", L"起動できません / cannot launch") +
               std::wstring(L": ") + exe;
    }
    WaitForSingleObject(pi.hProcess, 5000);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    wchar_t tail[64];
    _snwprintf_s(tail, _countof(tail), _TRUNCATE, L"  (exit %u)", (unsigned)code);
    return T(L"encoder_ok", L"利用可能 / available") +
           std::wstring(L": ") + exe + tail;
}

//------------------------------------------------------------------------------
// P3-2 stage 1 (2026-11-27): in-plugin video proxy GENERATION.
//
// Menu command 「動画プロキシを生成（この工程）」: walks the whole project,
// collects every 動画ファイル object's source, transcodes each unique source
// on a background thread (CreateProcess only - no SDK calls off the UI
// thread, see the EDIT_SECTION crash note near the globals), and writes:
//   - <source dir>/<stem>.proxy.mp4     P1-compatible proxy name
//   - <source dir>/<stem>.plv.json      P1-compatible sidecar (same fields)
//   - proxy-vpmap-<hash>.txt            plugin-private per-object map (stage 3
//                                       will feed it to VPReadProjectMeta)
// The PROJECT IS NOT MODIFIED in stage 1 - that is stage 2, and it must be
// designed and verified separately (edit lock + metadata persistence).
//
// Deviations from the P1 tool (documented, deliberate):
//   - sources at/below the proxy resolution are SKIPPED (P1 assumed 4K input);
//   - target dims preserve aspect (16:9 4K sources produce the byte-identical
//     1920x1080 command P1 validated);
//   - the `custom` backend is rejected with a log line (the plugin has no
//     template UI yet - use the Tools script for that);
//   - per-object hardlink fanout is deferred to stage 2, when the project
//     rewrite knows which objects share which source.
//------------------------------------------------------------------------------
static bool TryMakeWritableDir(const std::wstring& d, DWORD* err);  // defined below (cache section)

static bool VPGIsVideoPath(const std::string& p) {
    const size_t d = p.find_last_of('.');
    if (d == std::string::npos) return false;
    const char* ext = p.c_str() + d + 1;
    static const char* kExt[] = { "mov", "mp4", "mkv", "avi", "webm", "m4v" };
    for (const char* e : kExt) if (_stricmp(ext, e) == 0) return true;
    return false;
}
static std::wstring VPGDirName(const std::wstring& p) {
    const size_t s = p.find_last_of(L"\\/");
    return (s == std::wstring::npos) ? std::wstring() : p.substr(0, s);
}
static std::wstring VPGStemName(const std::wstring& p) {
    const size_t s = p.find_last_of(L"\\/");
    std::wstring f = (s == std::wstring::npos) ? p : p.substr(s + 1);
    const size_t d = f.find_last_of(L'.');
    if (d != std::wstring::npos && d > 0) f = f.substr(0, d);
    return f;
}
static std::wstring VPGResolveSourceWide(const std::string& raw,
                                         const std::wstring& project) {
    std::wstring w = Utf8ToWide(raw.c_str());
    if (w.empty()) return w;
    const bool absolute = (w.size() >= 2 && (w[1] == L':' || (w[0] == L'\\' && w[1] == L'\\')));
    if (!absolute) {
        // P1 only ever wrote absolute paths; be tolerant of project-relative.
        const size_t s = project.find_last_of(L"\\/");
        if (s == std::wstring::npos || project.size() <= 2) return L"";
        w = project.substr(0, s + 1) + w;
    }
    wchar_t full[1024] = {};
    if (!GetFullPathNameW(w.c_str(), 1024, full, nullptr)) return L"";
    return full;
}
static bool VPGFileExists(const std::wstring& p) {
    return !p.empty() && GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES;
}

// --- SHA-256 (FIPS 180-4), only for the P1-compatible source fingerprint ----
struct Sha256 {
    uint32_t st[8] = { 0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                       0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u };
    uint64_t len = 0;
    uint8_t  buf[64];
    size_t   fill = 0;
    static uint32_t rotr(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
    void block(const uint8_t* p) {
        static const uint32_t K[64] = {
            0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
            0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
            0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
            0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
            0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
            0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
            0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
            0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
            0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
            0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
            0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
            0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
            0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
            0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
            0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
            0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u };
        uint32_t w[64];
        for (int i = 0; i < 16; ++i)
            w[i] = ((uint32_t)p[i * 4] << 24) | ((uint32_t)p[i * 4 + 1] << 16) |
                   ((uint32_t)p[i * 4 + 2] << 8) | (uint32_t)p[i * 4 + 3];
        for (int i = 16; i < 64; ++i) {
            const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = st[0], b = st[1], c = st[2], d = st[3];
        uint32_t e = st[4], f = st[5], g = st[6], hh = st[7];
        for (int i = 0; i < 64; ++i) {
            const uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            const uint32_t ch = (e & f) ^ (~e & g);
            const uint32_t t1 = hh + S1 + ch + K[i] + w[i];
            const uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            const uint32_t mj = (a & b) ^ (a & c) ^ (b & c);
            const uint32_t t2 = S0 + mj;
            hh = g; g = f; f = e; e = d + t1;
            d = c; c = b; b = a; a = t1 + t2;
        }
        st[0] += a; st[1] += b; st[2] += c; st[3] += d;
        st[4] += e; st[5] += f; st[6] += g; st[7] += hh;
    }
    void update(const void* data, size_t n) {
        const uint8_t* p = (const uint8_t*)data;
        len += n;
        while (n) {
            const size_t take = (64 - fill < n) ? (64 - fill) : n;
            std::memcpy(buf + fill, p, take);
            fill += take; p += take; n -= take;
            if (fill == 64) { block(buf); fill = 0; }
        }
    }
    void finish(uint8_t out[32]) {
        const uint64_t bits = len * 8;
        const uint8_t one = 0x80, zero = 0;
        update(&one, 1);
        while (fill != 56) update(&zero, 1);
        uint8_t l[8];
        for (int i = 0; i < 8; ++i) l[i] = (uint8_t)(bits >> (56 - i * 8));
        update(l, 8);
        for (int i = 0; i < 8; ++i) {
            out[i * 4]     = (uint8_t)(st[i] >> 24);
            out[i * 4 + 1] = (uint8_t)(st[i] >> 16);
            out[i * 4 + 2] = (uint8_t)(st[i] >> 8);
            out[i * 4 + 3] = (uint8_t)(st[i]);
        }
    }
};
// P1 fingerprint(): sha256(abspath_utf8 + decimal size + decimal int(mtime) +
// first 1 MiB)[:24 hex]. The PATH IS PART OF THE HASH (P2_SIDECAR_CONTRACT.md
// section 5) - never compare against a different path's fingerprint.
static std::string VPGFingerprint24(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) return "";
    const unsigned long long size =
        ((unsigned long long)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
    const long long ft =
        ((long long)fad.ftLastWriteTime.dwHighDateTime << 32) |
        fad.ftLastWriteTime.dwLowDateTime;
    const long long mt = ft / 10000000LL - 11644473600LL;   // unix seconds
    Sha256 h;
    const std::string abs = WideToUtf8(path.c_str());
    h.update(abs.data(), abs.size());
    const std::string s1 = std::to_string(size);
    h.update(s1.data(), s1.size());
    const std::string s2 = std::to_string(mt);
    h.update(s2.data(), s2.size());
    HANDLE fh = CreateFileW(path.c_str(), GENERIC_READ,
                            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (fh == INVALID_HANDLE_VALUE) return "";
    // 1 MiB on the HEAP: this runs on the VPG worker std::thread whose default
    // stack reserve is 1 MiB - a stack buffer here would overflow silently.
    std::vector<uint8_t> head(1u << 20);
    DWORD got = 0;
    ReadFile(fh, head.data(), (DWORD)head.size(), &got, nullptr);
    CloseHandle(fh);
    h.update(head.data(), (size_t)got);
    uint8_t dg[32];
    h.finish(dg);
    static const char* hex = "0123456789abcdef";
    std::string out;
    for (int i = 0; i < 12; ++i) {
        out += hex[dg[i] >> 4];
        out += hex[dg[i] & 15];
    }
    return out;
}

// --- P1 mp4_size() port: first visual sample entry inside stsd --------------
static bool VPGMp4ProbeSize(const std::wstring& path, int* w, int* h) {
    HANDLE fh = CreateFileW(path.c_str(), GENERIC_READ,
                            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (fh == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(fh, &sz) || sz.QuadPart < 32) { CloseHandle(fh); return false; }
    const long long HEAD = 8LL << 20;
    std::vector<uint8_t> headv, tailv;
    uint8_t* bufs[2] = { nullptr, nullptr };
    size_t lens[2] = { 0, 0 };
    const size_t hn = (size_t)((sz.QuadPart < HEAD) ? sz.QuadPart : HEAD);
    headv.resize(hn);
    DWORD got = 0;
    ReadFile(fh, headv.data(), (DWORD)hn, &got, nullptr);
    lens[0] = got; bufs[0] = headv.data();
    if (sz.QuadPart > HEAD) {
        LARGE_INTEGER pos; pos.QuadPart = sz.QuadPart - HEAD;
        if (SetFilePointerEx(fh, pos, nullptr, FILE_BEGIN)) {
            tailv.resize((size_t)HEAD);
            DWORD got2 = 0;
            ReadFile(fh, tailv.data(), (DWORD)HEAD, &got2, nullptr);
            lens[1] = got2; bufs[1] = tailv.data();
        }
    }
    CloseHandle(fh);
    for (int b = 0; b < 2; ++b) {
        if (!bufs[b]) continue;
        const uint8_t* d = bufs[b];
        const size_t n = lens[b];
        size_t first = (size_t)-1;
        size_t last = (size_t)-1;
        for (size_t i = 0; i + 4 <= n; ++i) {
            if (d[i] == 's' && d[i + 1] == 't' && d[i + 2] == 's' && d[i + 3] == 'd') {
                if (first == (size_t)-1) first = i;
                last = i;
            }
        }
        size_t hits[2] = { first, last };
        for (size_t hi = 0; hi < 2; ++hi) {
            const size_t s = hits[hi];
            if (s == (size_t)-1) continue;
            const size_t base = s + 4;
            static const char* kTags[] = { "avc1", "hev1", "hvc1", "av01", "mp4v" };
            for (const char* tag : kTags) {
                size_t i = (size_t)-1;
                const size_t lim = (base + 4096 < n) ? (base + 4096) : n;
                for (size_t k = base; k + 4 <= lim; ++k) {
                    if (d[k] == tag[0] && d[k + 1] == tag[1] &&
                        d[k + 2] == tag[2] && d[k + 3] == tag[3]) { i = k; break; }
                }
                if (i == (size_t)-1 || i + 32 > n) continue;
                const int tw = (d[i + 28] << 8) | d[i + 29];
                const int th = (d[i + 30] << 8) | d[i + 31];
                if (16 <= tw && tw <= 16384 && 16 <= th && th <= 16384) {
                    *w = tw; *h = th;
                    return true;
                }
            }
        }
    }
    return false;
}

// --- stage 1 data model ------------------------------------------------------
struct VPGObjectRec {
    int scene = 0, layer = 0, frame = 0;
    std::string file;      // 動画ファイル ファイル value (UTF-8, as in project)
    std::string scale;     // 標準描画 拡大率 value (UTF-8, may be empty)
    std::string proxyFile; // per-object proxy path (hardlink fanout; P1 measured
                           // ~30% preview slowdown when many objects share one
                           // proxy file - the host serializes its per-file decoder)
    int srcIdx = -1;
};
enum { VPG_PENDING = 0, VPG_OK = 1, VPG_REUSE = 2, VPG_SKIP = 3, VPG_FAIL = 4 };
struct VPGSourceRec {
    std::string path;          // raw project form
    std::wstring resolved;     // absolute wide
    std::wstring proxy, sidecar;
    int ow = 0, oh = 0, pw = 0, ph = 0;
    double ratio = 0.0;
    std::string backend, encoderArgs, fingerprint, err;
    int status = VPG_PENDING;
    unsigned long long bytes = 0;
    DWORD durMs = 0;
};
static std::mutex                g_vpg_mu;
static std::atomic<bool>         g_vpg_running{ false };
static std::atomic<bool>         g_vpg_stop{ false };
static std::atomic<int>          g_vpg_retries{ 0 };
static std::atomic<bool>         g_vpg_apply_pending{ false };
static std::atomic<int>          g_vpg_apply_retries{ 0 };
static std::vector<VPGObjectRec> g_vpg_objects;
static std::vector<VPGSourceRec> g_vpg_results;   // stage 2: apply data source
static std::vector<std::string>  g_vpg_sources;
static std::wstring              g_vpg_project;
static std::thread               g_vpg_thread;
static std::thread               g_vpg_test_thread;
static void VPGWorker();                        // defined below
static void VPGWriteMapFile(const std::wstring& project,
                            const std::vector<VPGObjectRec>& objs,
                            const std::vector<VPGSourceRec>& results);

static unsigned long long VPGPathHash(const std::wstring& w) {
    unsigned long long hv = 1469598103934665603ull;
    for (wchar_t c : w) {
        const wchar_t lc = (wchar_t)towlower(c);
        hv ^= (unsigned long long)(lc & 0xFF); hv *= 1099511628211ull;
        hv ^= (unsigned long long)((lc >> 8) & 0xFF); hv *= 1099511628211ull;
    }
    return hv;
}
static std::wstring VPGMapFileFor(const std::wstring& project) {
    wchar_t buf[80];
    _snwprintf_s(buf, _countof(buf), _TRUNCATE, L"proxy-vpmap-%016llX.txt",
                 VPGPathHash(project));
    return PluginDataFile(buf);
}
static bool VPGWriteFileUtf8(const std::wstring& path, const std::string& data) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    WriteFile(h, data.data(), (DWORD)data.size(), &written, nullptr);
    CloseHandle(h);
    return written == data.size();
}
static std::string VPGJsonEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    char b[8];
    for (unsigned char c : s) {
        switch (c) {
        case '\\': out += "\\\\"; break;
        case '"':  out += "\\\""; break;
        case '\b': out += "\\b";  break;
        case '\f': out += "\\f";  break;
        case '\n': out += "\\n";  break;
        case '\r': out += "\\r";  break;
        case '\t': out += "\\t";  break;
        default:
            if (c < 0x20) { _snprintf_s(b, _countof(b), _TRUNCATE, "\\u%04x", c); out += b; }
            else out += (char)c;
        }
    }
    return out;
}
static bool VPGDirWritable(const std::wstring& dir) {
    if (dir.empty()) return false;
    const std::wstring probe = dir + L"\\.pl_wtest";
    HANDLE h = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_HIDDEN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    CloseHandle(h);
    DeleteFileW(probe.c_str());
    return true;
}
// Aspect-preserving, even-rounded target dims (cap 1920x1080). A 3840x2160
// source yields exactly 1920x1080 - the P1-validated command.
static void VPGTargetDims(int w, int h, int* tw, int* th) {
    const int kW = 1920, kH = 1080;
    double s = 1.0;
    if (w > kW) s = (double)kW / (double)w;
    if (h > kH) s = (s < (double)kH / (double)h) ? s : (double)kH / (double)h;
    int a = (int)std::floor((double)w * s + 0.5);
    int b = (int)std::floor((double)h * s + 0.5);
    a &= ~1; b &= ~1;
    if (a < 16) a = 16;
    if (b < 16) b = 16;
    *tw = a; *th = b;
}
static std::wstring VPGQuote(const std::wstring& p) {
    return L"\"" + p + L"\"";
}
static std::wstring VPGBuildCommand(const std::wstring& exe,
                                    const std::string& backend,
                                    const std::wstring& src,
                                    const std::wstring& out,
                                    int tw, int th,
                                    std::wstring* argsOut) {
    std::wstring args;
    if (backend == "ffmpeg") {
        wchar_t vf[64];
        _snwprintf_s(vf, _countof(vf), _TRUNCATE, L"scale=%d:%d", tw, th);
        args = L"-y -i " + VPGQuote(src) + L" -vf " + VPGQuote(vf) +
               L" -c:v libx264 -preset veryfast -crf 23 -g 60 -vsync 0 -c:a copy " +
               VPGQuote(out);
    } else {
        // qsvencc / nvenc: byte-for-byte the P1 validated argv (order included).
        wchar_t res[32];
        _snwprintf_s(res, _countof(res), _TRUNCATE, L"%dx%d", tw, th);
        args = L"--avhw -i " + VPGQuote(src) + L" -o " + VPGQuote(out) +
               L" -c h264 --gop-len 60 --cqp 32 --output-res " + res +
               L" --audio-copy";
    }
    if (argsOut) *argsOut = args;
    return VPGQuote(exe) + L" " + args;
}
// Stop-aware process runner. The encoder child is killed when the host is
// shutting down so UninitializePlugin's join cannot stall for minutes.
static DWORD VPGRunProcess(const std::wstring& cmd, DWORD timeoutMs, bool* stopped) {
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::wstring c = cmd;
    if (!CreateProcessW(nullptr, c.data(), nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
        return 0xFFFFFFFFu;
    DWORD exit = 0xFFFFFFFFu;
    DWORD waited = 0;
    for (;;) {
        const DWORD w = WaitForSingleObject(pi.hProcess, 500);
        if (w == WAIT_OBJECT_0) {
            GetExitCodeProcess(pi.hProcess, &exit);
            break;
        }
        if (g_vpg_stop.load()) {
            TerminateProcess(pi.hProcess, (UINT)-1);
            WaitForSingleObject(pi.hProcess, 5000);
            GetExitCodeProcess(pi.hProcess, &exit);
            if (stopped) *stopped = true;
            break;
        }
        waited += 500;
        if (timeoutMs && waited >= timeoutMs) {
            TerminateProcess(pi.hProcess, (UINT)-1);
            WaitForSingleObject(pi.hProcess, 5000);
            GetExitCodeProcess(pi.hProcess, &exit);
            break;
        }
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return exit;
}

// Runs inside call_edit_section_param(): one scene. Collects every
// 動画ファイル object (file path + 標準描画 拡大率) - handles are NOT cached,
// stage 2 will re-find by (layer, start frame) like VPApplyThunk does.
struct VPGScanReq {
    std::vector<VPGObjectRec> recs;
    int found = 0;
};
static void VPGScanThunk(void* p, EDIT_SECTION* e) {
    VPGScanReq* r = static_cast<VPGScanReq*>(p);
    if (!e || !r || !e->find_object) return;
    EDIT_INFO info{};
    if (g_edit && g_edit->get_edit_info) g_edit->get_edit_info(&info, sizeof(info));
    if (g_vpg_project.empty()) {
        LPCWSTR raw = VPGetProjectPathRaw(e);
        std::lock_guard<std::mutex> lk(g_vpg_mu);
        if (g_vpg_project.empty() && raw) g_vpg_project = raw;
    }
    const int maxLayer = std::min(std::max(info.layer_max, 0), 199);
    const int maxFrame = std::min(std::max(info.frame_max, 0), 19999);
    for (int layer = 0; layer <= maxLayer; ++layer) {
        ForEachObjectOnLayer(e, layer, maxFrame, [&](OBJECT_HANDLE o) {
            EFFECT_HANDLE list[64] = {};
            const int n = e->get_effect_list ? e->get_effect_list(o, list, 64) : 0;
            std::string file, scale;
            for (int i = 0; i < n; ++i) {
                const std::wstring nm = CopyEffectName(e, list[i]);
                if (nm == L"動画ファイル") {
                    if (file.empty()) file = CopyItem(e, list[i], L"ファイル");
                } else if (nm == L"標準描画") {
                    if (scale.empty()) scale = CopyItem(e, list[i], L"拡大率");
                }
            }
            if (file.empty() || !VPGIsVideoPath(file)) return;
            int start = 0;
            if (e->get_object_layer_frame) {
                const OBJECT_LAYER_FRAME lf = e->get_object_layer_frame(o);
                start = lf.start;
            }
            VPGObjectRec rec;
            rec.scene = info.scene_id;
            rec.layer = layer;
            rec.frame = start;
            rec.file = file;
            rec.scale = scale;
            r->recs.push_back(rec);
        });
    }
    r->found = (int)r->recs.size();
    LogF(L"VPG[scan]: scene=%d found=%d", info.scene_id, r->found);
}

// Shared tail of both scan paths: dedupe sources (case-insensitive on the
// resolved absolute path) and spawn the worker.
static int VPGFinishScanAndStartWorker(const ULONGLONG t0) {
    {
        std::lock_guard<std::mutex> lk(g_vpg_mu);
        std::unordered_map<std::wstring, int> idx;
        for (auto& rec : g_vpg_objects) {
            const std::wstring w = VPGResolveSourceWide(rec.file, g_vpg_project);
            if (w.empty()) continue;               // unresolvable: stage 1 skips
            std::wstring key = w;
            for (wchar_t& c : key) c = (wchar_t)towlower(c);
            auto it = idx.find(key);
            if (it == idx.end()) {
                idx[key] = (int)g_vpg_sources.size();
                g_vpg_sources.push_back(rec.file);
            }
            rec.srcIdx = idx[key];
        }
    }
    const size_t unique = [&]() {
        std::lock_guard<std::mutex> lk(g_vpg_mu);
        return g_vpg_sources.size();
    }();
    LogF(L"VPG[scan]: done objects=%u uniqueSources=%u project=%s dur=%ums",
         (unsigned)g_vpg_objects.size(), (unsigned)unique,
         g_vpg_project.empty() ? L"(unsaved)" : g_vpg_project.c_str(),
         (unsigned)(GetTickCount64() - t0));
    if (g_vpg_sources.empty()) {
        g_vpg_running.store(false);
        Log(L"VPG: no video sources found, nothing to do");
        return 0;
    }
    g_vpg_stop.store(false);
    if (g_vpg_thread.joinable()) g_vpg_thread.join();
    g_vpg_thread = std::thread(&VPGWorker);
    return (int)unique;
}

// Whole-project entry (UI thread, outside any edit callback). Scene walk
// mirrors VPForAllScenes()/ConvertAllScenes().
static int RunVideoProxyGenerate() {
    if (!OnHostUiThread()) return -3;
    if (g_vpg_apply_pending.load()) {
        Log(L"VPG: apply pass pending, generate request ignored");
        return -7;
    }
    bool expected = false;
    if (!g_vpg_running.compare_exchange_strong(expected, true)) {
        Log(L"VPG: already running, request ignored");
        return -6;
    }
    if (!g_edit || !g_edit->call_edit_section_param) { g_vpg_running.store(false); return -2; }
    if (g_edit->get_edit_state &&
        g_edit->get_edit_state() != EDIT_HANDLE::EDIT_STATE_EDIT) {
        // The host may still be LOADING the project when a headless marker
        // run dispatches this. Retry from the UI-thread timer (1 s cadence,
        // max 30) instead of touching host state off the UI thread.
        g_vpg_running.store(false);
        if (g_vpg_retries < 30 && g_timer_hwnd && IsWindow(g_timer_hwnd)) {
            ++g_vpg_retries;
            LogF(L"VPG: host not in edit state (state=%d), retry %d/30 in 1s",
                 g_edit->get_edit_state(), g_vpg_retries.load());
            SetTimer(g_timer_hwnd, 2, 1000, nullptr);
        } else {
            Log(L"VPG: host not in edit state, generate skipped (retries exhausted)");
        }
        return -4;
    }
    g_vpg_retries.store(0);
    if (g_in_all_scenes.load()) { g_vpg_running.store(false); return -5; }
    const ULONGLONG t0 = GetTickCount64();
    {
        std::lock_guard<std::mutex> lk(g_vpg_mu);
        g_vpg_objects.clear();
        g_vpg_sources.clear();
        g_vpg_project.clear();
    }
    AllScenesGuard guard;
    EDIT_INFO info{};
    if (g_edit->get_edit_info) g_edit->get_edit_info(&info, sizeof(info));
    const int original = info.scene_id;
    SceneIdList scenes;
    if (g_edit->enum_scene_name) g_edit->enum_scene_name(&scenes, &EnumSceneCb);
    std::vector<int> ids;
    ids.push_back(original);
    if (g_edit->select_scene)
        for (int id : scenes.ids) if (id != original) ids.push_back(id);
    int total = 0, failed = 0;
    for (int id : ids) {
        if (id != original && g_edit->select_scene && !g_edit->select_scene(id)) {
            ++failed; continue;
        }
        VPGScanReq req;
        if (!CallEditSection(&req, &VPGScanThunk)) { ++failed; continue; }
        std::lock_guard<std::mutex> lk(g_vpg_mu);
        g_vpg_objects.insert(g_vpg_objects.end(), req.recs.begin(), req.recs.end());
        total += req.found;
    }
    if (g_edit->select_scene && original >= 0 && ids.size() > 1)
        g_edit->select_scene(original);
    LogF(L"VPG[scan]: all-scenes found=%d sceneFail=%d scenes=%u",
         total, failed, (unsigned)ids.size());
    return VPGFinishScanAndStartWorker(t0);
}

// The worker: file/process I/O ONLY (no SDK calls - off the UI thread).
static void VPGWorker() {
    const ULONGLONG t0 = GetTickCount64();
    std::vector<VPGObjectRec> objs;
    std::vector<std::string> srcs;
    std::wstring project;
    {
        std::lock_guard<std::mutex> lk(g_vpg_mu);
        objs = g_vpg_objects;
        srcs = g_vpg_sources;
        project = g_vpg_project;
    }
    const std::string pref = ReadEncoderPref();
    std::vector<VPGSourceRec> results(srcs.size());
    int ok = 0, reuse = 0, failed = 0, skipped = 0;
    for (size_t i = 0; i < srcs.size(); ++i) {
        if (g_vpg_stop.load()) break;
        VPGSourceRec& r = results[i];
        r.path = srcs[i];
        r.backend = pref;
        r.resolved = VPGResolveSourceWide(r.path, project);
        if (!VPGFileExists(r.resolved)) {
            r.status = VPG_FAIL; r.err = "source not found";
            LogF(L"VPG[transcode]: FAILED src=%hs reason=source not found",
                 r.path.c_str());
            ++failed; continue;
        }
        if (!VPGMp4ProbeSize(r.resolved, &r.ow, &r.oh)) {
            r.status = VPG_FAIL; r.err = "size probe failed";
            LogF(L"VPG[transcode]: FAILED src=%hs reason=size probe failed",
                 r.path.c_str());
            ++failed; continue;
        }
        int tw = 0, th = 0;
        VPGTargetDims(r.ow, r.oh, &tw, &th);
        if (tw == r.ow && th == r.oh) {
            r.status = VPG_SKIP;
            LogF(L"VPG[transcode]: skip src=%hs already %dx%d (at/below proxy res)",
                 r.path.c_str(), r.ow, r.oh);
            ++skipped; continue;
        }
        if (pref == "custom") {
            r.status = VPG_FAIL;
            r.err = "custom backend not supported in-plugin; set proxy-encoder.txt "
                    "to auto/qsvencc/nvenc/ffmpeg or use Tools/make_video_proxy.py";
            LogF(L"VPG[transcode]: FAILED src=%hs reason=custom backend (no template UI yet)",
                 r.path.c_str());
            ++failed; continue;
        }
        std::wstring exe;
        if (!FindEncoderExe(pref, &exe)) {
            r.status = VPG_FAIL; r.err = "encoder not found";
            LogF(L"VPG[transcode]: FAILED src=%hs reason=encoder %hs not found",
                 r.path.c_str(), pref.c_str());
            ++failed; continue;
        }
        // Output next to the source (P1 naming). If that directory is not
        // writable, fall back to <project dir>\ProxyLayerProxy\.
        std::wstring dir = VPGDirName(r.resolved);
        if (!VPGDirWritable(dir)) {
            const size_t s = project.find_last_of(L"\\/");
            std::wstring fb = (s != std::wstring::npos)
                ? project.substr(0, s) + L"\\ProxyLayerProxy" : L"";
            DWORD ferr = 0;
            if (fb.empty() || !TryMakeWritableDir(fb, &ferr)) {
                r.status = VPG_FAIL; r.err = "output dir not writable";
                LogF(L"VPG[transcode]: FAILED src=%hs reason=output dir not writable (err=%u)",
                     r.path.c_str(), ferr);
                ++failed; continue;
            }
            LogF(L"VPG[transcode]: source dir not writable, fallback=%s", fb.c_str());
            dir = fb;
        }
        const std::wstring stem = VPGStemName(r.resolved);
        r.proxy = dir + L"\\" + stem + L".proxy.mp4";
        r.sidecar = dir + L"\\" + stem + L".plv.json";
        // Idempotency: an existing valid pair is reused (no re-encode).
        if (VPGFileExists(r.proxy) && VPGFileExists(r.sidecar) &&
            VPGMp4ProbeSize(r.proxy, &r.pw, &r.ph)) {
            r.status = VPG_REUSE;
            r.ratio = (r.pw > 0) ? std::round((double)r.ow / (double)r.pw * 1e6) / 1e6 : 2.0;
            WIN32_FILE_ATTRIBUTE_DATA fad{};
            if (GetFileAttributesExW(r.proxy.c_str(), GetFileExInfoStandard, &fad))
                r.bytes = ((unsigned long long)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
            LogF(L"VPG[transcode]: reuse proxy=%s (%dx%d, ratio=%.6g)",
                 r.proxy.c_str(), r.pw, r.ph, r.ratio);
            ++reuse; continue;
        }
        std::wstring args;
        const std::wstring cmd = VPGBuildCommand(exe, pref, r.resolved, r.proxy,
                                                 tw, th, &args);
        r.encoderArgs = WideToUtf8(args.c_str());
        const ULONGLONG ts = GetTickCount64();
        LogF(L"VPG[transcode]: [%u/%u] start src=%s target=%dx%d backend=%hs exe=%s",
             (unsigned)(i + 1), (unsigned)srcs.size(), r.resolved.c_str(),
             tw, th, pref.c_str(), exe.c_str());
        bool stopped = false;
        const DWORD exit = VPGRunProcess(cmd, 3600000, &stopped);
        r.durMs = (DWORD)(GetTickCount64() - ts);
        if (stopped) { r.status = VPG_FAIL; r.err = "aborted (host shutdown)"; break; }
        if (exit != 0 || !VPGFileExists(r.proxy)) {
            r.status = VPG_FAIL;
            r.err = "transcode failed";
            LogF(L"VPG[transcode]: FAILED src=%s exit=%u dur=%ums file=%d",
                 r.resolved.c_str(), exit, r.durMs,
                 (int)VPGFileExists(r.proxy));
            ++failed; continue;
        }
        if (!VPGMp4ProbeSize(r.proxy, &r.pw, &r.ph)) {
            r.status = VPG_FAIL; r.err = "proxy size probe failed";
            LogF(L"VPG[transcode]: FAILED src=%s reason=proxy size probe failed",
                 r.resolved.c_str());
            ++failed; continue;
        }
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        if (GetFileAttributesExW(r.proxy.c_str(), GetFileExInfoStandard, &fad))
            r.bytes = ((unsigned long long)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
        r.ratio = (r.pw > 0) ? std::round((double)r.ow / (double)r.pw * 1e6) / 1e6 : 2.0;
        r.fingerprint = VPGFingerprint24(r.resolved);
        // P1-compatible sidecar (same fields; load_side() requires original /
        // proxy / scale_ratio). Written AFTER the transcode succeeded.
        {
            char ratio[32];
            _snprintf_s(ratio, _countof(ratio), _TRUNCATE, "%.6g", r.ratio);
            std::string j;
            j += "{\n";
            j += "  \"version\": 1,\n";
            j += "  \"original\": \"" + VPGJsonEscape(WideToUtf8(r.resolved.c_str())) + "\",\n";
            j += "  \"proxy\": \"" + VPGJsonEscape(WideToUtf8(r.proxy.c_str())) + "\",\n";
            j += "  \"original_size\": [" + std::to_string(r.ow) + ", " + std::to_string(r.oh) + "],\n";
            j += "  \"proxy_size\": [" + std::to_string(r.pw) + ", " + std::to_string(r.ph) + "],\n";
            j += "  \"scale_ratio\": " + std::string(ratio) + ",\n";
            j += "  \"original_fingerprint\": \"" + r.fingerprint + "\",\n";
            j += "  \"proxy_bytes\": " + std::to_string(r.bytes) + ",\n";
            j += "  \"encoder_backend\": \"" + r.backend + "\",\n";
            j += "  \"encoder\": \"" + VPGJsonEscape(r.encoderArgs) + "\",\n";
            j += "  \"export_gate\": \"Use the EXPORT project (original media + "
                 "original scale). AviUtl2 forbids EDIT_SECTION writes during "
                 "output, so an automatic in-process switch is a P2 item.\"\n";
            j += "}\n";
            if (!VPGWriteFileUtf8(r.sidecar, j)) {
                r.status = VPG_FAIL; r.err = "sidecar write failed";
                LogF(L"VPG[transcode]: FAILED src=%s reason=sidecar write failed",
                     r.resolved.c_str());
                ++failed; continue;
            }
        }
        r.status = VPG_OK;
        ++ok;
        LogF(L"VPG[transcode]: [%u/%u] done exit=%u dur=%ums proxy=%s bytes=%llu "
             L"(%dx%d -> %dx%d, ratio=%.6g)",
             (unsigned)(i + 1), (unsigned)srcs.size(), exit, r.durMs,
             r.proxy.c_str(), r.bytes, r.ow, r.oh, r.pw, r.ph, r.ratio);
    }
    // Per-object hardlink fanout (P1 pattern): each object gets its own
    // <stem>.proxy-NN.mp4 NTFS hardlink of the canonical proxy, next to it.
    // NN is assigned per canonical proxy in scan order, so a re-run yields the
    // same names. On any failure the object falls back to the canonical path.
    {
        std::unordered_map<std::wstring, int> fan;
        for (auto& o : objs) {
            if (o.srcIdx < 0 || o.srcIdx >= (int)results.size()) continue;
            const VPGSourceRec& s = results[o.srcIdx];
            if (s.status != VPG_OK && s.status != VPG_REUSE) continue;
            o.proxyFile = WideToUtf8(s.proxy.c_str());
            const int nn = fan[s.proxy]++;
            const std::wstring stemO = VPGStemName(s.resolved);
            wchar_t nb[96];
            _snwprintf_s(nb, _countof(nb), _TRUNCATE, L"%s.proxy-%02d.mp4",
                         stemO.c_str(), nn);
            const std::wstring dst = VPGDirName(s.proxy) + L"\\" + nb;
            if (VPGFileExists(dst)) DeleteFileW(dst.c_str());
            if (CreateHardLinkW(dst.c_str(), s.proxy.c_str(), nullptr)) {
                o.proxyFile = WideToUtf8(dst.c_str());
            } else {
                LogF(L"VPG[fanout]: hardlink failed for %s (err=%u) - using canonical",
                     dst.c_str(), GetLastError());
            }
        }
        std::lock_guard<std::mutex> lk(g_vpg_mu);
        g_vpg_objects = objs;   // per-object proxy paths for apply + map
    }
    if (!g_vpg_stop.load())
        VPGWriteMapFile(project, objs, results);
    else
        Log(L"VPG: aborted - map not written");
    LogF(L"VPG[done]: sources=%u ok=%d reuse=%d skipped=%d failed=%d dur=%ums",
         (unsigned)srcs.size(), ok, reuse, skipped, failed,
         (unsigned)(GetTickCount64() - t0));
    // Stage 2: hand the results to the UI thread and apply them to the live
    // project (ファイル -> proxy, 拡大率 x ratio). Pending flag blocks a new
    // generate pass from clearing the data before apply consumed it.
    if (!g_vpg_stop.load() && (ok + reuse) > 0) {
        std::lock_guard<std::mutex> lk(g_vpg_mu);
        g_vpg_results = results;
        if (g_timer_hwnd && IsWindow(g_timer_hwnd)) {
            g_vpg_apply_pending.store(true);
            PostMessageW(g_timer_hwnd, kMsgVPApply, 0, 0);
            Log(L"VPG[apply]: queued (UI thread)");
        }
    }
    g_vpg_running.store(false);
}

// ---------------------------------------------------------------------------
// P3-2 stage 2: apply the generated proxies to the LIVE project.
// Mirrors the proven VPApplyThunk(): set_object_item_value() writes, SDK
// readback verifies, set_edited_state() marks the project dirty. The restore
// values live in the map file (stage 3 reads them back), so the project text
// itself never needs the P1 metadata lines.
// ---------------------------------------------------------------------------
static bool VPGParseScale(const std::string& s, double* out) {
    // Leading float, optional unit suffix (P1 kept the suffix; we regenerate
    // with %.3f like P1's f'{x*ratio:.3f}').
    const char* p = s.c_str();
    while (*p == ' ' || *p == '\t') ++p;
    char* end = nullptr;
    const double v = std::strtod(p, &end);
    if (end == p) return false;
    *out = v;
    return true;
}
// P3-2 stage 3: parse proxy-vpmap-<hash>.txt (written by VPGWriteMapFile) and
// build the records the A' export gate needs. Row formats (tab-separated):
//   src\t<origFile>\t<proxy>\t<sidecar>\t<ow>x<oh>\t<pw>x<ph>\t<backend>\t<status>
//   obj\t<scene>\t<layer>\t<frame>\t<origFile>\t<origScale>
// obj rows join src rows on the raw ファイル string (both were written from
// the same scan). proxyScale is reconstructed as origScale * (ow/pw).
static bool VPGReadMapFile(const std::wstring& project,
                           std::vector<VideoProxyRec>* out) {
    if (!out) return false;
    out->clear();
    if (project.empty()) return false;
    const std::wstring mp = VPGMapFileFor(project);
    if (mp.empty() || !VPGFileExists(mp)) return false;
    HANDLE h = CreateFileW(mp.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    const DWORD size = GetFileSize(h, nullptr);
    std::string text;
    if (size > 0 && size < 16u * 1024u * 1024u) {
        text.resize(size);
        DWORD got = 0;
        ReadFile(h, &text[0], size, &got, nullptr);
        text.resize(got);
    }
    CloseHandle(h);
    struct SrcRow { std::string proxy; int ow = 0, pw = 0; };
    std::unordered_map<std::string, SrcRow> srcs;
    struct ObjRow { int scene = 0, layer = 0, frame = 0;
                    std::string file, scale, proxy; };
    std::vector<ObjRow> objs;
    auto SplitTab = [](const std::string& line) {
        std::vector<std::string> f;
        size_t p = 0;
        for (;;) {
            const size_t t = line.find('\t', p);
            if (t == std::string::npos) { f.push_back(line.substr(p)); break; }
            f.push_back(line.substr(p, t - p));
            p = t + 1;
        }
        return f;
    };
    auto ParseWH = [](const std::string& s, int* w, int* h) {
        const size_t x = s.find('x');
        if (x == std::string::npos || x == 0 || x + 1 >= s.size()) return false;
        *w = std::atoi(s.substr(0, x).c_str());
        *h = std::atoi(s.substr(x + 1).c_str());
        return *w > 0 && *h > 0;
    };
    size_t pos = 0;
    while (pos < text.size()) {
        const size_t end = text.find('\n', pos);
        std::string line = (end == std::string::npos)
            ? text.substr(pos) : text.substr(pos, end - pos);
        pos = (end == std::string::npos) ? text.size() : end + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        const std::vector<std::string> f = SplitTab(line);
        if (f[0] == "src" && f.size() >= 8) {
            SrcRow s;
            s.proxy = f[2];
            int oh = 0, ph = 0;
            if (ParseWH(f[4], &s.ow, &oh) && ParseWH(f[5], &s.pw, &ph))
                srcs[f[1]] = s;
        } else if (f[0] == "obj" && f.size() >= 6) {
            ObjRow o;
            o.scene = std::atoi(f[1].c_str());
            o.layer = std::atoi(f[2].c_str());
            o.frame = std::atoi(f[3].c_str());
            o.file = f[4];
            o.scale = f[5];
            if (f.size() >= 7) o.proxy = f[6];   // per-object fanout path (v2)
            objs.push_back(o);
        }
    }
    for (const ObjRow& o : objs) {
        const auto it = srcs.find(o.file);
        if (it == srcs.end()) continue;   // source failed / skipped in stage 1
        const SrcRow& s = it->second;
        VideoProxyRec rec;
        rec.scene = o.scene;
        rec.layer = o.layer;
        rec.frame = o.frame;
        rec.origFile = o.file;
        // Per-object fanout path when present and still on disk; the src row's
        // canonical proxy is the fallback (also covers v1 maps without the
        // proxy column).
        rec.proxyFile = s.proxy;
        if (!o.proxy.empty() && VPGFileExists(Utf8ToWide(o.proxy.c_str())))
            rec.proxyFile = o.proxy;
        rec.origScale = o.scale;
        double sc = 0.0;
        if (s.pw > 0 && s.ow > 0 && VPGParseScale(o.scale, &sc)) {
            const double ratio = (double)s.ow / (double)s.pw;
            char buf[64];
            _snprintf_s(buf, _countof(buf), _TRUNCATE, "%.3f", sc * ratio);
            rec.proxyScale = buf;
        }
        out->push_back(rec);
    }
    return true;
}
struct VPGApplyRec {
    int scene = 0, layer = 0, frame = 0;
    std::string origFile, proxyFile;   // UTF-8, as written by set_object_item_value
    std::string origScale, proxyScale; // UTF-8, proxyScale = origScale * ratio
};
struct VPGApplyReq {
    std::vector<VPGApplyRec> recs;
    int found = 0, changed = 0, verified = 0, mismatch = 0, skipped = 0;
};
static void VPGApplyThunk(void* p, EDIT_SECTION* e) {
    VPGApplyReq* r = static_cast<VPGApplyReq*>(p);
    if (!e || !e->set_object_item_value || !e->find_object || !r) return;
    EDIT_INFO info{};
    if (g_edit && g_edit->get_edit_info) g_edit->get_edit_info(&info, sizeof(info));
    for (const VPGApplyRec& rec : r->recs) {
        if (rec.scene != info.scene_id) continue;
        OBJECT_HANDLE o = e->find_object(rec.layer, rec.frame);
        if (!o) { ++r->skipped; continue; }
        // Guard against edits made while the transcode was running: only
        // rewrite objects whose ファイル still equals the scanned original.
        EFFECT_HANDLE list[64] = {};
        const int n = e->get_effect_list ? e->get_effect_list(o, list, 64) : 0;
        std::string curFile;
        for (int i = 0; i < n; ++i) {
            if (CopyEffectName(e, list[i]) == L"動画ファイル") {
                curFile = CopyItem(e, list[i], L"ファイル");
                break;
            }
        }
        const std::wstring origWide = Utf8ToWide(rec.origFile.c_str());
        const std::wstring curWide = Utf8ToWide(curFile.c_str());
        if (!curFile.empty() && curWide != origWide) {
            ++r->skipped;
            LogF(L"VPG[apply]: skip layer=%d frame=%d (file changed since scan)",
                 rec.layer, rec.frame);
            continue;
        }
        bool ok = e->set_object_item_value(
            o, L"動画ファイル", L"ファイル", rec.proxyFile.c_str());
        if (!rec.proxyScale.empty())
            ok = e->set_object_item_value(
                o, L"標準描画", L"拡大率", rec.proxyScale.c_str()) && ok;
        // set_object_item_value() returning true is not proof - read back.
        if (ok && e->get_effect_list && e->get_effect_item_value) {
            std::string readFile, readScale;
            for (int i = 0; i < n; ++i) {
                const std::wstring nm = CopyEffectName(e, list[i]);
                if (nm == L"動画ファイル")
                    readFile = CopyItem(e, list[i], L"ファイル");
                else if (nm == L"標準描画")
                    readScale = CopyItem(e, list[i], L"拡大率");
            }
            const bool fileOk = (readFile == rec.proxyFile);
            const bool scaleOk = rec.proxyScale.empty() ||
                                 (readScale == rec.proxyScale);
            if (r->verified + r->mismatch < 2)
                LogF(L"VPG[apply]: readback file=%d scale=%d "
                     L"wroteLen=%u readLen=%u scaleWroteLen=%u scaleReadLen=%u",
                     (int)fileOk, (int)scaleOk,
                     (unsigned)rec.proxyFile.size(), (unsigned)readFile.size(),
                     (unsigned)rec.proxyScale.size(), (unsigned)readScale.size());
            if (fileOk && scaleOk) ++r->verified; else ++r->mismatch;
        }
        if (ok) ++r->changed;
    }
    if (r->changed && e->set_edited_state) e->set_edited_state();
}
// UI thread (timer window message): snapshot the worker results, walk the
// scenes like VPForAllScenes() and rewrite the project in place.
static int RunVideoProxyApply() {
    if (!OnHostUiThread()) return -3;
    if (!g_vpg_apply_pending.exchange(false)) return 0;   // stale message
    g_vpg_apply_retries.store(0);
    if (!g_edit || !g_edit->call_edit_section_param) return -2;
    if (g_edit->get_edit_state &&
        g_edit->get_edit_state() != EDIT_HANDLE::EDIT_STATE_EDIT) {
        if (g_vpg_apply_retries < 30 && g_timer_hwnd && IsWindow(g_timer_hwnd)) {
            ++g_vpg_apply_retries;
            g_vpg_apply_pending.store(true);   // keep the handoff alive
            LogF(L"VPG[apply]: host not in edit state (state=%d), retry %d/30 in 1s",
                 g_edit->get_edit_state(), g_vpg_apply_retries.load());
            SetTimer(g_timer_hwnd, 3, 1000, nullptr);
        } else {
            Log(L"VPG[apply]: host not in edit state, apply skipped (retries exhausted)");
        }
        return -4;
    }
    if (g_in_all_scenes.load()) return -5;
    const ULONGLONG t0 = GetTickCount64();
    // Snapshot: build per-object apply records from the scan + worker results.
    std::vector<VPGApplyRec> all;
    {
        std::lock_guard<std::mutex> lk(g_vpg_mu);
        for (const VPGObjectRec& o : g_vpg_objects) {
            if (o.srcIdx < 0 || o.srcIdx >= (int)g_vpg_results.size()) continue;
            const VPGSourceRec& s = g_vpg_results[o.srcIdx];
            if (s.status != VPG_OK && s.status != VPG_REUSE) continue;
            VPGApplyRec rec;
            rec.scene = o.scene;
            rec.layer = o.layer;
            rec.frame = o.frame;
            rec.origFile = o.file;
            rec.origScale = o.scale;
            // Prefer the per-object fanout path (worker filled it in); the
            // canonical proxy is the fallback (e.g. hardlink creation failed).
            rec.proxyFile = o.proxyFile.empty()
                ? WideToUtf8(s.proxy.c_str()) : o.proxyFile;
            // proxyScale = origScale x ratio, P1 formatting (%.3f).
            double sc = 0.0;
            if (VPGParseScale(o.scale, &sc) && s.ratio > 0) {
                char buf[64];
                _snprintf_s(buf, _countof(buf), _TRUNCATE, "%.3f", sc * s.ratio);
                rec.proxyScale = buf;
            }
            if (!rec.proxyFile.empty()) all.push_back(rec);
        }
    }
    if (all.empty()) {
        Log(L"VPG[apply]: nothing to apply");
        return 0;
    }
    AllScenesGuard guard;
    EDIT_INFO info{};
    if (g_edit->get_edit_info) g_edit->get_edit_info(&info, sizeof(info));
    const int original = info.scene_id;
    SceneIdList scenes;
    if (g_edit->enum_scene_name) g_edit->enum_scene_name(&scenes, &EnumSceneCb);
    std::vector<int> ids;
    ids.push_back(original);
    if (g_edit->select_scene)
        for (int id : scenes.ids) if (id != original) ids.push_back(id);
    VPGApplyReq total{};
    int failed = 0;
    for (int id : ids) {
        if (id != original && g_edit->select_scene && !g_edit->select_scene(id)) {
            ++failed; continue;
        }
        VPGApplyReq req;
        for (const VPGApplyRec& rec : all)
            if (rec.scene == id) req.recs.push_back(rec);
        req.found = (int)req.recs.size();
        if (req.found == 0) continue;
        if (!CallEditSection(&req, &VPGApplyThunk)) { ++failed; continue; }
        total.changed += req.changed;
        total.verified += req.verified;
        total.mismatch += req.mismatch;
        total.skipped += req.skipped;
    }
    if (g_edit->select_scene && original >= 0 && ids.size() > 1)
        g_edit->select_scene(original);
    LogF(L"VPG[apply]: done recs=%u changed=%d verified=%d mismatch=%d "
         L"skipped=%d sceneFail=%d dur=%ums",
         (unsigned)all.size(), total.changed, total.verified, total.mismatch,
         total.skipped, failed, (unsigned)(GetTickCount64() - t0));
    return total.changed;
}

// Menu callback (runs INSIDE an edit lock): defer like OnMenuAutoProxy.
// Fallback without a timer window: scan the current scene directly here and
// spawn the worker - the worker does no SDK calls, so the lock is not an issue.
static void OnMenuVPGen(EDIT_SECTION* e) {
    if (g_vpg_running.load()) { Log(L"VPG[menu]: already running"); return; }
    if (g_timer_hwnd && IsWindow(g_timer_hwnd)) {
        PostMessageW(g_timer_hwnd, kMsgVPGAll, 1, 0);
        Log(L"VPG[menu]: generate queued (all scenes)");
        return;
    }
    const ULONGLONG t0 = GetTickCount64();
    g_vpg_running.store(true);
    {
        std::lock_guard<std::mutex> lk(g_vpg_mu);
        g_vpg_objects.clear();
        g_vpg_sources.clear();
        g_vpg_project.clear();
    }
    VPGScanReq req;
    VPGScanThunk(&req, e);                 // direct: we already own an EDIT_SECTION
    {
        std::lock_guard<std::mutex> lk(g_vpg_mu);
        g_vpg_objects = req.recs;
    }
    Log(L"VPG[menu]: no timer window, current-scene fallback used");
    VPGFinishScanAndStartWorker(t0);
}

// TEST ONLY: headless dispatch through the timer window (marker gated).
static void VPGTestWorker() {
    for (int i = 0; i < 300 && !g_watch_stop.load(); ++i) {
        if (g_timer_hwnd && IsWindow(g_timer_hwnd)) break;
        Sleep(100);
    }
    if (g_watch_stop.load() || !g_timer_hwnd || !IsWindow(g_timer_hwnd)) return;
    // NO host API from this thread: real-host crash 2026-11-27 19:05 (WER
    // c0000005 @ aviutl2.exe+0x21db30) proved get_edit_state() crashes when
    // called off the UI thread while the host is still loading plugins -
    // same class of bug as the call_edit_section_param crash (+0x215c50).
    // The host parses the command line and loads the project ~10 s after the
    // pump starts, so wait for the OnProjectLoad tick, then let the project
    // settle (media open + first render) before dispatching.
    for (int i = 0; i < 1200 && !g_watch_stop.load(); ++i) {
        if (g_vpg_project_load_tick.load() != 0) break;
        Sleep(100);
    }
    if (g_watch_stop.load()) return;
    for (int i = 0; i < 50 && !g_watch_stop.load(); ++i) Sleep(100);
    if (g_watch_stop.load() || !IsWindow(g_timer_hwnd)) return;
    PostMessageW(g_timer_hwnd, kMsgVPGAll, 1, 0);
    Log(L"VPG[test]: generate pass dispatched (marker, after project load)");
}
// stage 3 reads this map instead of the (host-dropped) project metadata.
// MERGE semantics: objects whose ファイル already points at a proxy are
// skipped by the next scan (already <= proxy resolution) and produce no new
// rows - carrying their old obj/src lines over verbatim keeps the export gate
// working after a re-run of the generate command on a converted project.
// Without the merge, a second menu click would overwrite the map with an
// empty body and silently degrade the next export to proxy quality.
static void VPGWriteMapFile(const std::wstring& project,
                            const std::vector<VPGObjectRec>& objs,
                            const std::vector<VPGSourceRec>& results) {
    if (project.empty()) {
        Log(L"VPG[map]: project path unknown (unsaved) - map not written");
        return;
    }
    const std::wstring mp = VPGMapFileFor(project);
    if (mp.empty()) return;
    auto keyOf = [](int scene, int layer, int frame) {
        return ((long long)scene * 100000 + layer) * 100000 + frame;
    };
    std::string t;
    t += "#ProxyLayer video-proxy map v1\n";
    t += "#project=" + WideToUtf8(project.c_str()) + "\n";
    t += "#created=" + std::to_string(GetTickCount64()) + "\n";
    std::unordered_set<long long> freshKeys;
    std::unordered_set<std::string> carriedSrc;   // dedupe carried src lines
    for (const VPGSourceRec& r : results) {
        if (r.status != VPG_OK && r.status != VPG_REUSE) continue;
        t += "src\t" + r.path + "\t" + WideToUtf8(r.proxy.c_str()) + "\t" +
             WideToUtf8(r.sidecar.c_str()) + "\t" + std::to_string(r.ow) + "x" +
             std::to_string(r.oh) + "\t" + std::to_string(r.pw) + "x" +
             std::to_string(r.ph) + "\t" + r.backend + "\t" +
             (r.status == VPG_OK ? "ok" : "reuse") + "\n";
    }
    for (const VPGObjectRec& o : objs) {
        if (o.srcIdx < 0 || o.srcIdx >= (int)results.size()) continue;
        const VPGSourceRec& r = results[o.srcIdx];
        if (r.status != VPG_OK && r.status != VPG_REUSE) continue;
        t += "obj\t" + std::to_string(o.scene) + "\t" + std::to_string(o.layer) +
             "\t" + std::to_string(o.frame) + "\t" + o.file + "\t" + o.scale +
             "\t" + o.proxyFile + "\n";
        freshKeys.insert(keyOf(o.scene, o.layer, o.frame));
    }
    // Carry over old rows for objects that are already proxied (this scan
    // skipped them): keep the raw obj line and its src line verbatim.
    // ONLY the (scene, layer, frame) key decides - several objects may share
    // one source, so a file-based check would wrongly drop their rows.
    int carried = 0;
    HANDLE h = CreateFileW(mp.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        const DWORD size = GetFileSize(h, nullptr);
        std::string old;
        if (size > 0 && size < 16u * 1024u * 1024u) {
            old.resize(size);
            DWORD got = 0;
            ReadFile(h, &old[0], size, &got, nullptr);
            old.resize(got);
        }
        CloseHandle(h);
        size_t pos = 0;
        std::vector<std::string> oldSrc, oldObj;
        while (pos < old.size()) {
            const size_t end = old.find('\n', pos);
            std::string line = (end == std::string::npos)
                ? old.substr(pos) : old.substr(pos, end - pos);
            pos = (end == std::string::npos) ? old.size() : end + 1;
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.compare(0, 4, "src\t") == 0) oldSrc.push_back(line);
            else if (line.compare(0, 4, "obj\t") == 0) oldObj.push_back(line);
        }
        for (const std::string& line : oldObj) {
            // obj\t<scene>\t<layer>\t<frame>\t<origFile>\t<origScale>[\t<proxy>]
            const char* p = line.c_str() + 4;
            const int scene = std::atoi(p);
            const char* q1 = std::strchr(p, '\t');
            if (!q1) continue;
            const int layer = std::atoi(q1 + 1);
            const char* q2 = std::strchr(q1 + 1, '\t');
            if (!q2) continue;
            const int frame = std::atoi(q2 + 1);
            const char* q3 = std::strchr(q2 + 1, '\t');
            if (!q3) continue;
            const char* f0 = q3 + 1;
            const char* f1 = std::strchr(f0, '\t');
            const std::string file = f1 ? std::string(f0, f1 - f0)
                                        : std::string(f0);
            if (freshKeys.count(keyOf(scene, layer, frame))) continue;
            for (const std::string& sl : oldSrc) {
                if (sl.size() > 4 + file.size() &&
                    sl.compare(4, file.size(), file) == 0 &&
                    sl[4 + file.size()] == '\t') {
                    if (carriedSrc.insert(sl).second) t += sl + "\n";
                    break;
                }
            }
            t += line + "\n";
            ++carried;
        }
    }
    if (VPGWriteFileUtf8(mp, t))
        LogF(L"VPG[map]: written %s (%u bytes, carried=%d)",
             mp.c_str(), (unsigned)t.size(), carried);
    else
        LogF(L"VPG[map]: FAILED to write %s", mp.c_str());
}

static const wchar_t* kPanelClass = L"ProxyLayerSettings";
static HWND g_panel = nullptr;
static HWND g_host_wnd = nullptr;
static HWND g_panel_check  = nullptr;
static HWND g_panel_status = nullptr;
static HWND g_panel_enc_label = nullptr, g_panel_encoder = nullptr;
static HWND g_panel_enc_status = nullptr, g_btn_test = nullptr;
enum : int { IDC_SWITCH = 1001, IDC_OK = 1002, IDC_CANCEL = 1003,
             IDC_ENCODER = 1004, IDC_TEST = 1005 };
// Client-area size (the outer window is computed with AdjustWindowRectEx).
// Bigger than v0.2's 300x220: users with large system fonts clipped the OK /
// Cancel buttons. WM_SIZE now re-lays out every control to the real client
// rect, so font size / DPI can never push buttons out of view again.
// v0.3.8 adds the encoder backend row above the status block.
static const int kPanelW = 360, kPanelH = 360;
static HWND g_btn_ok = nullptr, g_btn_cancel = nullptr;
// Draft state: window edits change ONLY this. OK commits to the global
// preference; Cancel / caption X discards. Menu switches stay immediate.
static std::atomic<bool> g_panel_draft{ false };

static void SetChildFont(HWND h) {
    // Stock objects must NOT be deleted.
    SendMessageW(h, WM_SETFONT, (WPARAM)GetStockObject(DEFAULT_GUI_FONT), FALSE);
}
static void SaveGlobal(bool on) {
    g_auto_proxy.store(on);
    WritePrefSwitch(on);            // GLOBAL - never per-project
}
static void UpdatePanelStatus() {
    if (!g_panel_status) return;
    const bool cur = g_auto_proxy.load();
    const bool draft = g_panel_draft.load();
    const std::wstring fmt = NormNL(T(L"status",
        L"現在: %s   草稿: %s%s\n"
        L"OK を押すと草稿をグローバルに保存します。\n"
        L"全シーンに適用 - AUTO がピクセル密度から倍率を選びます。\n"
        L"出力時は元画像 / スクリプトは「元の幅」「元の高さ」を参照可能"));
    wchar_t buf[512];
    _snwprintf_s(buf, _countof(buf), _TRUNCATE, fmt.c_str(),
        g_auto_proxy.load() ? T(L"on", L"ON").c_str() : T(L"off", L"OFF").c_str(),
        draft ? T(L"on", L"ON").c_str() : T(L"off", L"OFF").c_str(),
        cur == draft ? L"" : T(L"unsaved", L"  (未保存)").c_str());
    SetWindowTextW(g_panel_status, buf);
    if (g_panel_check)
        CheckDlgButton(g_panel, IDC_SWITCH, draft ? BST_CHECKED : BST_UNCHECKED);
}
static void CommitPanel(HWND h) {
    const bool on = g_panel_draft.load();
    SaveGlobal(on);                                   // OK = save globally
    // One click must cover EVERY scene. CommitPanel is a WM_COMMAND handler
    // on the UI thread and owns no edit lock, so ConvertAllScenes() is legal.
    const int n = ConvertAllScenes(on);
    g_watch_dirty.store(true);
    LogF(L"Panel: OK -> saved globally auto-proxy=%s, "
         L"whole-project pass changed %d object(s)",
         on ? L"ON" : L"OFF", n);
    UpdatePanelStatus();
    if (h) ShowWindow(h, SW_HIDE);
}
static void RevertPanel(HWND h) {
    g_panel_draft.store(g_auto_proxy.load());        // Cancel = discard
    Log(L"Panel: Cancel -> not saved");
    if (h) ShowWindow(h, SW_HIDE);
}
static LRESULT CALLBACK PanelWndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_CREATE: {
        HINSTANCE hi = GetModuleHandleW(nullptr);
        const std::wstring sw = T(L"switch", L"自動プロキシ（全シーン、設定を保存）");
        const std::wstring ok = T(L"ok", L"OK");
        const std::wstring cancel = T(L"cancel", L"キャンセル");
        // v0.3.6: record the RESOLVED strings. If a language pack is missing a
        // [Panel] key the host returns the key itself, so this line makes the
        // "title"/"ok" placeholder regression visible without a screenshot.
        LogF(L"Panel[lang]: title='%s' switch='%s' ok='%s' cancel='%s' status='%s' "
             L"encoder='%s' test='%s'",
             T(L"title", L"ProxyLayer 自動プロキシ").c_str(), sw.c_str(),
             ok.c_str(), cancel.c_str(),
             T(L"status", L"現在: %s   草稿: %s%s").c_str(),
             T(L"encoder", L"エンコーダ / Encoder").c_str(),
             T(L"test", L"テスト").c_str());
        g_panel_check = CreateWindowExW(0, L"BUTTON", sw.c_str(),
            WS_VISIBLE | WS_CHILD | BS_AUTOCHECKBOX, 12, 12, 336, 24,
            h, (HMENU)IDC_SWITCH, hi, nullptr);
        HWND sep = CreateWindowExW(0, L"STATIC", L"",
            WS_VISIBLE | WS_CHILD | SS_ETCHEDHORZ, 12, 46, 336, 2,
            h, nullptr, hi, nullptr);
        g_panel_enc_label = CreateWindowExW(0, L"STATIC",
            T(L"encoder", L"エンコーダ / Encoder").c_str(),
            WS_VISIBLE | WS_CHILD | SS_LEFT | SS_NOPREFIX, 12, 54, 200, 20,
            h, nullptr, hi, nullptr);
        g_panel_encoder = CreateWindowExW(0, L"COMBOBOX", L"",
            WS_VISIBLE | WS_CHILD | CBS_DROPDOWNLIST | WS_VSCROLL,
            12, 76, 240, 120, h, (HMENU)IDC_ENCODER, hi, nullptr);
        for (int i = 0; i < kEncoderCount; ++i)
            SendMessageW(g_panel_encoder, CB_ADDSTRING, 0,
                         (LPARAM)kEncoderChoicesW[i]);
        const std::string pref = ReadEncoderPref();
        int sel = 0;
        for (int i = 0; i < kEncoderCount; ++i)
            if (pref == kEncoderChoicesA[i]) { sel = i; break; }
        SendMessageW(g_panel_encoder, CB_SETCURSEL, (WPARAM)sel, 0);
        g_btn_test = CreateWindowExW(0, L"BUTTON",
            T(L"test", L"テスト").c_str(),
            WS_VISIBLE | WS_CHILD | BS_PUSHBUTTON, 264, 76, 84, 24,
            h, (HMENU)IDC_TEST, hi, nullptr);
        g_panel_enc_status = CreateWindowExW(0, L"STATIC", L"",
            WS_VISIBLE | WS_CHILD | SS_LEFT | SS_NOPREFIX, 12, 106, 336, 36,
            h, nullptr, hi, nullptr);
        g_panel_status = CreateWindowExW(0, L"STATIC", L"",
            WS_VISIBLE | WS_CHILD | SS_LEFT | SS_NOPREFIX, 12, 150, 336, 120,
            h, nullptr, hi, nullptr);
        g_btn_ok = CreateWindowExW(0, L"BUTTON", ok.c_str(),
            WS_VISIBLE | WS_CHILD | BS_DEFPUSHBUTTON, 180, 306, 84, 30,
            h, (HMENU)IDC_OK, hi, nullptr);
        g_btn_cancel = CreateWindowExW(0, L"BUTTON", cancel.c_str(),
            WS_VISIBLE | WS_CHILD | BS_PUSHBUTTON, 264, 306, 84, 30,
            h, (HMENU)IDC_CANCEL, hi, nullptr);
        SetChildFont(g_panel_check); SetChildFont(sep);
        SetChildFont(g_panel_enc_label); SetChildFont(g_panel_encoder);
        SetChildFont(g_panel_enc_status); SetChildFont(g_btn_test);
        SetChildFont(g_panel_status); SetChildFont(g_btn_ok); SetChildFont(g_btn_cancel);
        UpdatePanelStatus();
        LogF(L"Panel: encoder pref at open = %hs", pref.c_str());
        return 0;
    }
    case WM_SIZE: {
        // Buttons are pinned to the bottom-right of the REAL client area; the
        // status block takes whatever height is left. Large system fonts can
        // no longer push the buttons outside the window.
        const int cw = (int)LOWORD(l), ch = (int)HIWORD(l);
        if (cw < 120 || ch < 200) return 0;
        const int margin = 12, btnW = 84, btnH = 30, gap = 8;
        const int btnY = ch - btnH - margin;
        const int innerW = cw - margin * 2;
        if (g_btn_ok)
            SetWindowPos(g_btn_ok, nullptr, cw - margin - btnW * 2 - gap, btnY,
                         btnW, btnH, SWP_NOZORDER);
        if (g_btn_cancel)
            SetWindowPos(g_btn_cancel, nullptr, cw - margin - btnW, btnY,
                         btnW, btnH, SWP_NOZORDER);
        if (g_panel_check)
            SetWindowPos(g_panel_check, nullptr, margin, 12, innerW, 24,
                         SWP_NOZORDER);
        if (g_panel_enc_label)
            SetWindowPos(g_panel_enc_label, nullptr, margin, 52, innerW, 20,
                         SWP_NOZORDER);
        if (g_panel_encoder)
            SetWindowPos(g_panel_encoder, nullptr, margin, 74,
                         innerW - btnW - gap, 120, SWP_NOZORDER);
        if (g_btn_test)
            SetWindowPos(g_btn_test, nullptr, cw - margin - btnW, 74,
                         btnW, 24, SWP_NOZORDER);
        if (g_panel_enc_status)
            SetWindowPos(g_panel_enc_status, nullptr, margin, 104, innerW, 40,
                         SWP_NOZORDER);
        if (g_panel_status) {
            const int top = 150, hgt = btnY - top - 10;
            SetWindowPos(g_panel_status, nullptr, margin, top,
                         innerW, hgt > 40 ? hgt : 40, SWP_NOZORDER);
        }
        return 0;
    }
    case WM_COMMAND: {
        const int id = LOWORD(w);
        if (id == IDC_SWITCH) {
            // Draft only: nothing is applied or saved until OK.
            g_panel_draft.store(IsDlgButtonChecked(h, IDC_SWITCH) == BST_CHECKED);
            UpdatePanelStatus();
            return 0;
        }
        if (id == IDC_ENCODER && HIWORD(w) == CBN_SELCHANGE) {
            const int sel = (int)SendMessageW(g_panel_encoder, CB_GETCURSEL, 0, 0);
            if (sel >= 0 && sel < kEncoderCount)
                WriteEncoderPref(kEncoderChoicesA[sel]);
            return 0;
        }
        if (id == IDC_TEST) {
            const std::string backend = ReadEncoderPref();
            const std::wstring result = TestEncoderBackend(backend);
            if (g_panel_enc_status)
                SetWindowTextW(g_panel_enc_status, result.c_str());
            LogF(L"Panel: encoder test [%hs] -> %s",
                 backend.c_str(), result.c_str());
            return 0;
        }
        if (id == IDC_OK)     { CommitPanel(h); SetFocus(nullptr); return 0; }
        if (id == IDC_CANCEL) { RevertPanel(h); SetFocus(nullptr); return 0; }
        return 0;
    }
    case WM_CLOSE:
        // Caption X behaves like Cancel: discard the draft, never destroy the
        // HWND (the menu must be able to reopen it).
        RevertPanel(h);
        return 0;
    case WM_DESTROY:
        g_panel = nullptr; g_panel_check = nullptr; g_panel_status = nullptr;
        g_btn_ok = nullptr; g_btn_cancel = nullptr;
        g_panel_enc_label = nullptr; g_panel_encoder = nullptr;
        g_panel_enc_status = nullptr; g_btn_test = nullptr;
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}
// The window starts hidden on purpose (a stray floating window previously
// confused the QSVEnc save-dialog matcher). Both menus TOGGLE it, so a second
// click always closes it. The switch keeps working with the window closed,
// because its state lives in the project + global preference file.
// Re-centre on the host's current monitor every time the panel opens. The
// initial CW_USEDEFAULT position went stale after the host was moved to a
// different display, which is one way a "shown" window can be off-screen.
static void CenterPanelOnHost(HWND h) {
    if (!h || !g_host_wnd || !IsWindow(g_host_wnd)) return;
    RECT r{}, w{};
    if (!GetWindowRect(g_host_wnd, &r) || !GetWindowRect(h, &w)) return;
    const int winW = (int)(w.right - w.left), winH = (int)(w.bottom - w.top);
    int x = (int)r.left + ((int)(r.right - r.left) - winW) / 2;
    int y = (int)r.top  + ((int)(r.bottom - r.top)  - winH) / 2;
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    HMONITOR mon = MonitorFromWindow(g_host_wnd, MONITOR_DEFAULTTONEAREST);
    if (mon && GetMonitorInfoW(mon, &mi)) {
        x = std::max<int>((int)mi.rcWork.left,
                          std::min<int>(x, (int)mi.rcWork.right  - winW));
        y = std::max<int>((int)mi.rcWork.top,
                          std::min<int>(y, (int)mi.rcWork.bottom - winH));
    }
    SetWindowPos(h, nullptr, x, y, 0, 0,
                 SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
}
// A hidden owned popup created with CW_USEDEFAULT is often left BELOW other
// host top-level windows, and SetForegroundWindow() alone can be refused by
// the Windows foreground lock. The topmost -> not-topmost cycle raises it
// reliably; AttachThreadInput is the last-resort fallback.
static void ForcePanelToFront(HWND h) {
    CenterPanelOnHost(h);
    ShowWindow(h, SW_SHOWNORMAL);
    SetWindowPos(h, HWND_TOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
    SetWindowPos(h, HWND_NOTOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
    BringWindowToTop(h);
    SetForegroundWindow(h);
    SetActiveWindow(h);
    if (GetForegroundWindow() != h) {
        HWND fg = GetForegroundWindow();
        const DWORD t1 = GetWindowThreadProcessId(fg, nullptr);
        const DWORD t2 = GetWindowThreadProcessId(h,  nullptr);
        if (t1 && t2 && t1 != t2 && AttachThreadInput(t1, t2, TRUE)) {
            SetForegroundWindow(h);
            BringWindowToTop(h);
            AttachThreadInput(t1, t2, FALSE);
        }
    }
}
static void TogglePanel(const wchar_t* why) {
    if (!g_panel || !IsWindow(g_panel)) return;
    if (IsWindowVisible(g_panel)) {
        RevertPanel(g_panel);                       // closing = discard draft
        LogF(L"Panel: hidden by toggle (%s)", why);
    } else {
        g_panel_draft.store(g_auto_proxy.load());   // fresh draft on each open
        UpdatePanelStatus();
        ForcePanelToFront(g_panel);
        LogF(L"Panel: shown (%s) fg=%s visible=%s", why,
             GetForegroundWindow() == g_panel ? L"ok" : L"blocked",
             IsWindowVisible(g_panel) ? L"yes" : L"no");
    }
}
static void OnConfigMenu(HWND, HINSTANCE) { TogglePanel(L"設定 menu"); }
static void OnMenuPanel(EDIT_SECTION*)    { TogglePanel(L"編集 menu"); }
static void CreatePanel(HOST_APP_TABLE* host) {
    if (!host) return;
    g_host_wnd = (g_edit && g_edit->get_host_app_window)
        ? g_edit->get_host_app_window() : nullptr;
    WNDCLASSEXW wc = {};
    wc.cbSize        = sizeof(wc);
    wc.lpfnWndProc   = &PanelWndProc;
    wc.hInstance     = GetModuleHandleW(nullptr);
    wc.lpszClassName = kPanelClass;
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc.hCursor       = LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_ARROW));
    if (!RegisterClassExW(&wc)) {
        LogF(L"Panel: RegisterClassExW failed (%u)", GetLastError());
        return;
    }
    // WS_POPUPWINDOW = WS_POPUP | WS_BORDER | WS_SYSMENU; + WS_CAPTION gives
    // a real title bar with an X. Same style as GCMZDrops Settings.
    const DWORD style = WS_POPUPWINDOW | WS_CAPTION;
    RECT rc{ 0, 0, kPanelW, kPanelH };
    AdjustWindowRectEx(&rc, style, FALSE, WS_EX_DLGMODALFRAME);
    const int winW = rc.right - rc.left, winH = rc.bottom - rc.top;
    const std::wstring title = T(L"title", L"ProxyLayer 自動プロキシ");
    g_panel = CreateWindowExW(WS_EX_DLGMODALFRAME, kPanelClass,
        title.c_str(), style,
        CW_USEDEFAULT, CW_USEDEFAULT, winW, winH,
        g_host_wnd, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!g_panel) { Log(L"Panel: CreateWindowExW failed"); return; }
    // Centre over the host without showing or activating it.
    if (g_host_wnd && IsWindow(g_host_wnd)) {
        RECT r{};
        if (GetWindowRect(g_host_wnd, &r)) {
            const int x = r.left + ((r.right - r.left) - winW) / 2;
            const int y = r.top  + ((r.bottom - r.top)  - winH) / 2;
            SetWindowPos(g_panel, HWND_TOP, x, y, 0, 0,
                         SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        }
    }
    Log(L"Panel: settings dialog created (hidden, closable)");
}

// TEST ONLY: prove the window can actually be dismissed through every path.
static std::thread g_paneltest_thread;
static bool PanelTestMarkerExists() {
    const std::wstring p = PluginDataFile(L"proxy-paneltest.on");
    return !p.empty() && GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES;
}
static void PanelTestWorker() {
    for (int i = 0; i < 100 && !g_watch_stop.load(); ++i) Sleep(100);
    if (g_watch_stop.load()) return;
    if (!g_panel || !IsWindow(g_panel)) {
        Log(L"Panel[test]: VERDICT=FAIL (no window)");
        return;
    }
    ShowWindow(g_panel, SW_SHOW);
    const bool shown = IsWindowVisible(g_panel) != FALSE;
    SendMessageW(g_panel, WM_CLOSE, 0, 0);            // caption X
    const bool hiddenByClose = IsWindowVisible(g_panel) == FALSE;
    const bool alive = IsWindow(g_panel) != FALSE;     // must NOT be destroyed
    ShowWindow(g_panel, SW_SHOW);
    SendMessageW(g_panel, WM_COMMAND, MAKEWPARAM(IDC_CANCEL, BN_CLICKED), 0);
    const bool hiddenByButton = IsWindowVisible(g_panel) == FALSE;
    TogglePanel(L"test");
    const bool shownByToggle = IsWindowVisible(g_panel) != FALSE;
    TogglePanel(L"test");
    const bool hiddenByToggle = IsWindowVisible(g_panel) == FALSE;
    // OK must save globally; Cancel / X must not.
    const bool globalBefore = PrefSwitchExists();
    g_panel_draft.store(!globalBefore);
    RevertPanel(nullptr);                              // Cancel
    const bool cancelKept = (PrefSwitchExists() == globalBefore);
    g_panel_draft.store(!globalBefore);
    SaveGlobal(g_panel_draft.load());                   // OK
    const bool okWrote = (PrefSwitchExists() == g_panel_draft.load());
    WritePrefSwitch(globalBefore); g_auto_proxy.store(globalBefore);
    // Real OK button click: saves globally, applies, and closes.
    ShowWindow(g_panel, SW_SHOW);
    g_panel_draft.store(g_auto_proxy.load());
    SendMessageW(g_panel, WM_COMMAND, MAKEWPARAM(IDC_OK, BN_CLICKED), 0);
    const bool hiddenByOk = IsWindowVisible(g_panel) == FALSE;
    WritePrefSwitch(globalBefore); g_auto_proxy.store(globalBefore);
    LogF(L"Panel[test]: show=%d X hide=%d alive=%d cancel hide=%d "
         L"toggle show=%d toggle hide=%d cancelKept=%d okWrote=%d ok hide=%d",
         (int)shown, (int)hiddenByClose, (int)alive, (int)hiddenByButton,
         (int)shownByToggle, (int)hiddenByToggle,
         (int)cancelKept, (int)okWrote, (int)hiddenByOk);
    LogF(L"Panel[test]: VERDICT=%s",
         (shown && hiddenByClose && alive && hiddenByButton &&
          shownByToggle && hiddenByToggle && cancelKept && okWrote && hiddenByOk)
             ? L"PASS" : L"FAIL");
}

// TEST ONLY: strict whitelist + downstream compensation data.
static std::thread g_safety_thread;
static bool SafetyTestMarkerExists() {
    const std::wstring p = PluginDataFile(L"proxy-safety-test.on");
    return !p.empty() && GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES;
}
struct SafetyArgs { int proxies = 0, srcW = 0, srcH = 0; };
static void SafetyCheckThunk(void* p, EDIT_SECTION* e) {
    SafetyArgs* a = static_cast<SafetyArgs*>(p);
    EDIT_INFO info{};
    if (g_edit && g_edit->get_edit_info) g_edit->get_edit_info(&info, sizeof(info));
    for (int l = 0; l <= std::min(std::max(info.layer_max, 0), 20); ++l) {
        OBJECT_HANDLE o = e->find_object ? e->find_object(l, 0) : nullptr;
        if (!o) continue;
        EFFECT_HANDLE list[32] = {};
        const int n = e->get_effect_list ? e->get_effect_list(o, list, 32) : 0;
        for (int i = 0; i < n; ++i) {
            const std::wstring nm = CopyEffectName(e, list[i]);
            if (nm != L"ProxyLayer") continue;
            ++a->proxies;
            // Both values must be copied: the second get_effect_item_value()
            // invalidates the pointer returned by the first (plugin2.h:542).
            const std::string w = CopyItem(e, list[i], L"元の幅");
            const std::string h = CopyItem(e, list[i], L"元の高さ");
            if (!w.empty()) a->srcW = std::atoi(w.c_str());
            if (!h.empty()) a->srcH = std::atoi(h.c_str());
        }
    }
}
static void SafetyTestWorker() {
    for (int i = 0; i < 130 && !g_watch_stop.load(); ++i) Sleep(100);
    if (g_watch_stop.load()) return;
    const struct { const wchar_t* n; bool e; } names[] = {
        { L"画像ファイル", true }, { L"画像ファイル (アルファ付き)", true },
        { L"画像文件", true }, { L"Image File", true },
        { L"音声ファイル", false }, { L"動画ファイル", false },
        { L"3Dモデル", false }, { L"OBJファイル", false },
        { L"VRMブリッジ", false }, { L"体積光", false },
        { L"標準描画", false }, { nullptr, false }
    };
    int nOk = 0, nTotal = 0;
    for (int i = 0; names[i].n; ++i) {
        ++nTotal;
        if (IsImageEffect(names[i].n) == names[i].e) ++nOk;
    }
    const struct { const char* p; bool e; } paths[] = {
        { "a.png", true }, { "B.JPG", true }, { "c.tiff", true },
        { "d.wav", false }, { "e.obj", false }, { "f.vrm", false },
        { "g.mp4", false }
    };
    int pOk = 0, pTotal = 0;
    for (const auto& x : paths) {
        ++pTotal;
        if (IsImagePath(x.p) == x.e) ++pOk;
    }
    SafetyArgs a{};
    if (g_edit && g_edit->call_edit_section_param)
        CallEditSection(&a, &SafetyCheckThunk);
    const bool compOk = (a.proxies > 0 && a.srcW > 0 && a.srcH > 0);
    LogF(L"Safety[test]: names %d/%d paths %d/%d proxies=%d 元の幅=%d 元の高さ=%d",
         nOk, nTotal, pOk, pTotal, a.proxies, a.srcW, a.srcH);
    LogF(L"Safety[test]: VERDICT=%s",
         (nOk == nTotal && pOk == pTotal && compOk) ? L"PASS" : L"FAIL");
}

//------------------------------------------------------------------------------
// Exported entry points
//------------------------------------------------------------------------------
extern "C" __declspec(dllexport) FILTER_PLUGIN_TABLE* GetFilterPluginTable(void) {
    return &filter_plugin_table;
}
extern "C" __declspec(dllexport) bool InitializePlugin(DWORD version) {
    g_host_version = version;
    LogF(L"InitializePlugin host=%u (0x%08X)", version, version);
    return true;
}
extern "C" __declspec(dllexport) void UninitializePlugin() {
    g_vp_export_stop.store(true);
    if (g_vp_export_thread.joinable()) g_vp_export_thread.join();
    // P3-2 stage 1: the transcode worker honours the stop flag between and
    // during encoder runs (child process terminated), so this join is bounded.
    g_vpg_stop.store(true);
    if (g_vpg_test_thread.joinable()) g_vpg_test_thread.join();
    if (g_vpg_thread.joinable()) g_vpg_thread.join();
    VideoProxyRemoveHooks();
    PerfFlush("EXIT");        // never lose the last (short) telemetry window
    g_watch_stop.store(true);
    g_autotest_stop.store(true);
    // Stop the UI-thread timer FIRST: no new edit-section jobs can start
    // while the test workers are being joined.
    if (g_timer_hwnd && IsWindow(g_timer_hwnd)) {
        KillTimer(g_timer_hwnd, 1);
        DestroyWindow(g_timer_hwnd);
    }
    g_timer_hwnd = nullptr;
    if (g_autotest_thread.joinable()) g_autotest_thread.join();
    if (g_paneltest_thread.joinable()) g_paneltest_thread.join();
    if (g_safety_thread.joinable()) g_safety_thread.join();
    if (g_panel && IsWindow(g_panel)) DestroyWindow(g_panel);
    g_panel = nullptr;
    UnregisterClassW(kPanelClass, GetModuleHandleW(nullptr));
    UnregisterClassW(kTimerClass, GetModuleHandleW(nullptr));
}
extern "C" __declspec(dllexport) void InitializeLogger(LOG_HANDLE* logger) {
    g_logger = logger;
}
extern "C" __declspec(dllexport) void InitializeCache(CACHE_HANDLE* cache) {
    g_cache = cache;
}
extern "C" __declspec(dllexport) void RegisterPlugin(HOST_APP_TABLE* host) {
    g_host = host;
    if (!host) return;
    if (host->create_edit_handle) g_edit = host->create_edit_handle();
    // The host main window's thread IS the UI thread that owns EDIT_SECTION.
    // Capture it before creating anything so off-thread edit calls can be
    // detected (and marshalled) instead of crashing the host.
    HWND hostWnd = (g_edit && g_edit->get_host_app_window)
        ? g_edit->get_host_app_window() : nullptr;
    g_ui_thread = (hostWnd && IsWindow(hostWnd))
        ? GetWindowThreadProcessId(hostWnd, nullptr) : GetCurrentThreadId();
    CreateTimerWindow();
    VideoProxyInstallHooks();
    // Read the global switch HERE, not only in OnProjectLoad. A restored
    // session or a project opened from the command line does not necessarily
    // fire the project-load callback, which left the switch OFF forever.
    g_auto_proxy.store(PrefSwitchExists());
    g_watch_dirty.store(true);
    LogF(L"RegisterPlugin: auto-proxy=%s (global preference)",
         g_auto_proxy.load() ? L"ON" : L"OFF");
    if (host->register_filter_plugin) host->register_filter_plugin(&filter_plugin_table);
    if (host->register_clear_cache_handler) host->register_clear_cache_handler(&OnClearCache);
    if (host->register_project_load_handler) host->register_project_load_handler(&OnProjectLoad);
    if (host->register_project_save_handler) host->register_project_save_handler(&OnProjectSave);
    if (host->register_event_listener) {
        host->register_event_listener(EVENT_TYPE::CHANGE_EDIT_STATE, nullptr, &OnStateChanged);
        // Wake the background watcher whenever the scene/objects change. The
        // listener itself only sets a flag - EDIT_SECTION writes are illegal
        // inside an event callback.
        host->register_event_listener(EVENT_TYPE::UPDATE_OBJECT, nullptr, &OnObjectsUpdated);
        host->register_event_listener(EVENT_TYPE::CHANGE_EDIT_SCENE, nullptr, &OnObjectsUpdated);
        host->register_event_listener(EVENT_TYPE::CHANGE_FOCUS_OBJECT, nullptr, &OnObjectsUpdated);
    }
    // One switch for the whole scene: available from both the 編集 menu and
    // the object right-click menu. '\' creates a submenu.
    // register_*_menu() may keep the pointer, so store the translated strings
    // in process-lifetime buffers rather than passing a temporary.
    static std::wstring m[7];
    m[0] = L"ProxyLayer\\" + T(L"menu.auto", L"自動プロキシ (ON/OFF)");
    m[1] = L"ProxyLayer\\" + T(L"menu.settings", L"設定ウィンドウ (表示/非表示)");
    m[2] = L"ProxyLayer\\" + T(L"menu.keepall", L"全レイヤーを元画像に維持");
    m[3] = L"ProxyLayer\\" + T(L"menu.restore", L"プロキシを全て復元");
    m[4] = m[0];
    m[5] = T(L"title", L"ProxyLayer 自動プロキシ");
    m[6] = L"ProxyLayer\\" + T(L"menu.vpgen", L"動画プロキシを生成（この工程）");
    if (host->register_edit_menu) {
        host->register_edit_menu(m[0].c_str(), &OnMenuAutoProxy);
        host->register_edit_menu(m[1].c_str(), &OnMenuPanel);
        host->register_edit_menu(m[2].c_str(), &OnMenuKeepAll);
        host->register_edit_menu(m[3].c_str(), &OnMenuRestoreAll);
        host->register_edit_menu(m[6].c_str(), &OnMenuVPGen);
    }
    if (host->register_object_menu)
        host->register_object_menu(m[4].c_str(), &OnMenuAutoProxy);
    if (host->register_config_menu)
        host->register_config_menu(m[5].c_str(), &OnConfigMenu);
    const bool lifecycleTest = AutoTestMarkerExists();
    const bool panelTest = PanelTestMarkerExists();
    const bool safetyTest = SafetyTestMarkerExists();
    // Lifecycle-only automation hosts deliberately get NO extra window, so the
    // QSVEnc save-dialog matcher can never be confused. Panel-close tests do
    // need the HWND, but it stays hidden except for a few milliseconds.
    if (lifecycleTest && !panelTest && !safetyTest) {
        Log(L"RegisterPlugin: test marker -> settings window disabled");
    } else {
        CreatePanel(host);
    }
    if (lifecycleTest) g_autotest_thread  = std::thread(&AutoTestWorker);
    if (panelTest)     g_paneltest_thread = std::thread(&PanelTestWorker);
    if (safetyTest)    g_safety_thread    = std::thread(&SafetyTestWorker);
    // NO background watcher thread any more: RunPeriodicPass() is driven by
    // the UI-thread WM_TIMER created above.
    LogF(L"RegisterPlugin: editHandle=%p cache=%p logger=%p",
         (void*)g_edit, (void*)g_cache, (void*)g_logger);
    {
        const std::string pref = ReadEncoderPref();
        std::wstring exe;
        const bool found = FindEncoderExe(pref, &exe);
        LogF(L"Panel: encoder pref=%hs detected=%d exe=%s",
             pref.c_str(), (int)found,
             exe.empty() ? L"(none)" : exe.c_str());
    }
    // TEST ONLY: with proxy-encodertest.on, open the panel and dispatch the
    // encoder probe button so a headless real-host run can verify the new UI
    // without simulating mouse input. Does not touch the auto-proxy switch.
    const std::wstring etm = PluginDataFile(L"proxy-encodertest.on");
    if (!etm.empty() &&
        GetFileAttributesW(etm.c_str()) != INVALID_FILE_ATTRIBUTES &&
        g_panel && IsWindow(g_panel)) {
        ShowWindow(g_panel, SW_SHOW);
        SendMessageW(g_panel, WM_COMMAND, MAKEWPARAM(IDC_TEST, BN_CLICKED), 0);
        Log(L"Panel[enc-test]: auto probe dispatched");
    }
    const std::wstring vpm = PluginDataFile(L"proxy-vpexport.on");
    if (!vpm.empty() &&
        GetFileAttributesW(vpm.c_str()) != INVALID_FILE_ATTRIBUTES) {
        g_vp_export_stop.store(false);
        g_vp_export_thread = std::thread(&VPExportWorker);
        Log(L"VideoProxy[test]: marker found - headless export worker armed");
    }
    // P3-2 stage 1 test marker: dispatch the generate pass once, headless.
    const std::wstring vgm = PluginDataFile(L"proxy-vpgen.on");
    if (!vgm.empty() &&
        GetFileAttributesW(vgm.c_str()) != INVALID_FILE_ATTRIBUTES) {
        g_vpg_test_thread = std::thread(&VPGTestWorker);
        Log(L"VPG[test]: marker found - generate pass armed");
    }
}

//------------------------------------------------------------------------------
// Pixel helpers
//------------------------------------------------------------------------------
static inline float HalfToFloat(uint16_t h) {
    uint32_t sign = (uint32_t)(h & 0x8000u) << 16;
    uint32_t e = (h >> 10) & 0x1Fu, m = h & 0x3FFu, f;
    if (e == 0) {
        if (m == 0) f = sign;
        else {
            uint32_t ee = 113;
            while (!(m & 0x400u)) { m <<= 1; --ee; }
            m &= 0x3FFu;
            f = sign | (ee << 23) | (m << 13);
        }
    } else if (e == 31) {
        f = sign | 0x7F800000u | (m << 13);
    } else {
        f = sign | ((e + 112u) << 23) | (m << 13);
    }
    float out; std::memcpy(&out, &f, 4); return out;
}
static inline uint8_t U8(float x) {
    if (!(x > 0.f)) return 0;           // also catches NaN
    if (x >= 1.f) return 255;
    return (uint8_t)(x * 255.f + 0.5f);
}
static inline uint8_t U16To8(uint16_t x) { return (uint8_t)((x + 128u) / 257u); }

struct SourceView {
    const uint8_t* data = nullptr;
    int w = 0, h = 0, pitch = 0;
    INPUT_PIXEL_FORMAT fmt = INPUT_PIXEL_FORMAT::RGBA;
};

// Returns the source pixel as PIXEL_RGBA, preserving the host's own alpha
// convention. filter2.h defines INPUT_PIXEL_FORMAT::RGBA as
// "DXGI_FORMAT_R8G8B8A8_UNORM ※PIXEL_RGBA" - i.e. the SAME struct and the
// SAME premultiplied representation that set_image_data() consumes. Only a
// channel swap / 16-to-8 conversion is needed here. Pre-multiplying RGB by
// alpha again (v0.3.1 and earlier) dimmed every translucent pixel twice:
// measured 50%-alpha cyan rendered at ~0.56x brightness. Do NOT re-add it.
static inline PIXEL_RGBA ReadSourcePixel(const SourceView& s, int x, int y) {
    const uint8_t* p = s.data + (size_t)y * (size_t)s.pitch;
    PIXEL_RGBA o{};
    switch (s.fmt) {
    case INPUT_PIXEL_FORMAT::RGBA: { // R8G8B8A8_UNORM, host-native PIXEL_RGBA
        const uint8_t* q = p + (size_t)x * 4u;
        o = PIXEL_RGBA{ q[0], q[1], q[2], q[3] };
        break;
    }
    case INPUT_PIXEL_FORMAT::BGRA: { // B8G8R8A8_UNORM, swap R/B only
        const uint8_t* q = p + (size_t)x * 4u;
        o = PIXEL_RGBA{ q[2], q[1], q[0], q[3] };
        break;
    }
    case INPUT_PIXEL_FORMAT::BGR: { // B8G8R8X8_UNORM, opaque
        const uint8_t* q = p + (size_t)x * 4u;
        o = PIXEL_RGBA{ q[2], q[1], q[0], 255 };
        break;
    }
    case INPUT_PIXEL_FORMAT::PA64: { // R16G16B16A16_UNORM, premultiplied
        const uint16_t* q = (const uint16_t*)(p + (size_t)x * 8u);
        o = PIXEL_RGBA{ U16To8(q[0]), U16To8(q[1]), U16To8(q[2]), U16To8(q[3]) };
        break;
    }
    case INPUT_PIXEL_FORMAT::HF64: { // R16G16B16A16_FLOAT, premultiplied
        const uint16_t* q = (const uint16_t*)(p + (size_t)x * 8u);
        o = PIXEL_RGBA{ U8(HalfToFloat(q[0])), U8(HalfToFloat(q[1])),
                        U8(HalfToFloat(q[2])), U8(HalfToFloat(q[3])) };
        break;
    }
    default: { // best effort: treat as BGRA
        const uint8_t* q = p + (size_t)x * 4u;
        o = PIXEL_RGBA{ q[2], q[1], q[0], q[3] };
        break;
    }
    }
    return o;
}

// Box downsample in the host's premultiplied space (linear, so translucent
// edges keep correct colour/alpha without un-premultiply round trips).
static std::vector<PIXEL_RGBA> Downsample(const SourceView& s, int div) {
    const int pw = std::max(1, (s.w + div - 1) / div);
    const int ph = std::max(1, (s.h + div - 1) / div);
    std::vector<PIXEL_RGBA> out((size_t)pw * (size_t)ph);
    for (int py = 0; py < ph; ++py) {
        for (int px = 0; px < pw; ++px) {
            uint32_t r = 0, g = 0, b = 0, a = 0, n = 0;
            const int y0 = py * div, y1 = std::min(s.h, y0 + div);
            const int x0 = px * div, x1 = std::min(s.w, x0 + div);
            for (int y = y0; y < y1; ++y) {
                for (int x = x0; x < x1; ++x) {
                    PIXEL_RGBA q = ReadSourcePixel(s, x, y);
                    r += q.r; g += q.g; b += q.b; a += q.a; ++n;
                }
            }
            if (!n) n = 1;
            out[(size_t)py * pw + px] = PIXEL_RGBA{
                (uint8_t)(r / n), (uint8_t)(g / n), (uint8_t)(b / n), (uint8_t)(a / n) };
        }
    }
    return out;
}

// Convert the host premultiplied buffer -> straight alpha for PNG files.
static std::vector<uint8_t> ToStraightRGBA8(const std::vector<PIXEL_RGBA>& pm) {
    std::vector<uint8_t> out(pm.size() * 4u);
    for (size_t i = 0; i < pm.size(); ++i) {
        const uint8_t a = pm[i].a;
        if (a == 0) { out[i * 4] = out[i * 4 + 1] = out[i * 4 + 2] = 0; }
        else {
            out[i * 4 + 0] = (uint8_t)std::min(255, (int)pm[i].r * 255 / a);
            out[i * 4 + 1] = (uint8_t)std::min(255, (int)pm[i].g * 255 / a);
            out[i * 4 + 2] = (uint8_t)std::min(255, (int)pm[i].b * 255 / a);
        }
        out[i * 4 + 3] = a;
    }
    return out;
}

//------------------------------------------------------------------------------
// Proxy store: official CACHE_HANDLE (cross-frame, main memory) + proxy PNG
//------------------------------------------------------------------------------
struct ProxyEntry {
    int div = 1, pw = 0, ph = 0;
    std::wstring key;             // content hash, also used for resource naming
    std::vector<PIXEL_RGBA> pm;   // premultiplied, for set_image_data()
    std::wstring png_path;        // for "image:" VRAM-cached resource
    bool png_ready = false;
    bool marked = false;
};
static std::unordered_map<std::wstring, ProxyEntry> g_proxies;

// Source dimensions remembered per (path + size + mtime). Once a proxy has
// been built we never need the host to hand us the FULL decoded original again:
// asking for it every frame forces the host to decode (or thrash its LRU with)
// 40 MPx images. PV.aup2 has ~100 such sources, so this was the dominant cost.
struct SrcDims { int w = 0, h = 0; };
static std::unordered_map<std::wstring, SrcDims> g_src_dims;  // guarded by g_mu

// AUTO level: degrade only when the source is genuinely large. Below ~2 Mpx a
// preview proxy costs more than it saves, so leave it alone entirely.
// AUTO v2 chose div from the SOURCE / SCENE pixel ratio, targeting ~1 texel
// per screen pixel. AUTO v3 fixes a real-project blind spot discovered from
// ProxyLayer-perf.log telemetry:
//
//   FILTER_PROC_VIDEO::scene describes the scene CURRENTLY BEING RENDERED.
//   A PV project often keeps character art in a huge sub-scene (this user's
//   PV工程.aup2 has two 10000x6250 = 62.5 Mpx sub-scenes) that is then scaled
//   down into a 2048x1080 master. A 62.5 Mpx source inside a 62.5 Mpx scene
//   yields need = 1.00 -> div = 1 -> NO PROXY AT ALL, so every frame decodes
//   the full-resolution original. Measured on that project: auto1 = 69.6% of
//   all calls, decode_avg = 56 ms, decode_max = 313 ms, fast = 28.4%.
//
//   A canvas that large is a COMPOSITING WORK CANVAS, not what the viewer
//   sees; only the master composite (here 2048x1080) is displayed. Clamp the
//   effective "screen" to a 1080p-class preview budget. Canvases up to 4K are
//   left completely untouched, so AUTO v2's deliberate "4K is sharper" rule
//   still holds for real master scenes. Preview-only: export restores L0.
//
//   10000x6250 sub-scene, 62.5 Mpx src : sqrt(62.5/2.77)=4.75 -> 8  (was 1)
//    8000x5000 sub-scene, 40.0 Mpx src : sqrt(40.0/2.77)=3.80 -> 8  (was 1)
//    3840x2160 master,    56.0 Mpx src : sqrt(56.0/8.29)=2.60 -> 4  (unchanged)
//    1920x1080 master,     4.19 Mpx src: sqrt( 4.19/2.07)=1.42 -> 2  (unchanged)
//    1920x1080 master,     2.07 Mpx src: sqrt( 2.07/2.07)=1.00 -> 1  (unchanged)
//
// Measured frame times (12 x 7000x8000, VramCacheSize=1024) justify the
// aggressive preview-only downscale: div=1 ~1216 ms, div=4 ~64 ms,
// div=8 ~19 ms. The export gate always restores the original.
static constexpr double kPreviewBudgetPx   = 2048.0 * 1080.0 * 1.25; // ~2.77 Mpx
static constexpr double kOversizedScenePx  = 3840.0 * 2160.0 * 1.50; // ~12.44 Mpx
static constexpr double kHugeSourcePx      = 16.0 * 1000000.0;        // 16 Mpx
// composited = this object lives in a sub-scene being rendered INTO another
// scene (SCENE_INFO::origin_id != id). Its canvas is never the final picture.
static double EffectiveScenePixels(int sw, int sh, bool composited) {
    double scene = (double)sw * (double)sh;
    if (scene < 1.0) scene = 1920.0 * 1080.0;   // sane fallback
    // Sub-scenes and oversized work canvases are clamped; an ordinary 1080p/4K
    // master scene keeps its true resolution (AUTO v2 "4K is sharper" holds).
    if (composited || scene > kOversizedScenePx) {
        if (scene > kPreviewBudgetPx) scene = kPreviewBudgetPx;
    }
    return scene;
}
static int DivFromNeed(double need) {
    if (need <= 1.0001) return 1;               // source is not larger than screen
    int div = 1;
    while (div < 8 && (double)div < need) div <<= 1;
    return div;
}
// capped (optional) reports whether the v3 rules raised div above what the
// raw scene resolution would have produced. Telemetry only; no behaviour.
static int AutoDiv(int w, int h, int sw, int sh, bool composited,
                   bool* capped = nullptr) {
    const double src = (double)w * (double)h;
    double raw = (double)sw * (double)sh;
    if (raw < 1.0) raw = 1920.0 * 1080.0;
    const int rawDiv = DivFromNeed(std::sqrt(src / raw));
    int div = DivFromNeed(std::sqrt(src / EffectiveScenePixels(sw, sh, composited)));
    // Absolute floor: a genuinely huge source must NEVER stay at div=1 in
    // preview, whatever the scene reports. Otherwise every frame decodes the
    // full-resolution original (measured 56 ms avg / 313 ms peak). Manual
    // levels bypass AutoDiv entirely, so users keep a full-resolution escape.
    if (div == 1 && src >= kHugeSourcePx) div = 2;
    if (capped) *capped = (div > rawDiv);
    return div;
}
static double AutoNeed(int w, int h, int sw, int sh, bool composited) {
    const double src = (double)w * (double)h;
    return std::sqrt(src / EffectiveScenePixels(sw, sh, composited));
}

// Some hosts run with a restricted token: %TEMP% can be writable from a normal
// process yet return ERROR_ACCESS_DENIED from inside the render worker. Probe
// several candidate directories and actually verify writability with a temp
// file, rather than assuming CreateDirectoryW() succeeding is enough.
static bool TryMakeWritableDir(const std::wstring& d, DWORD* err) {
    if (d.empty()) { *err = ERROR_INVALID_PARAMETER; return false; }
    DWORD a = GetFileAttributesW(d.c_str());
    if (a == INVALID_FILE_ATTRIBUTES) {
        if (!CreateDirectoryW(d.c_str(), nullptr)) { *err = GetLastError(); return false; }
    } else if (!(a & FILE_ATTRIBUTE_DIRECTORY)) {
        *err = ERROR_ALREADY_EXISTS; return false;
    }
    const std::wstring probe = d + L"\\.pl_write_test";
    HANDLE h = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_HIDDEN, nullptr);
    if (h == INVALID_HANDLE_VALUE) { *err = GetLastError(); return false; }
    CloseHandle(h);
    DeleteFileW(probe.c_str());
    *err = 0;
    return true;
}

static std::wstring CacheDir() {
    static std::wstring resolved;
    static bool done = false;
    if (done) return resolved;
    done = true;                       // resolve once; do not spam the log

    std::vector<std::wstring> cands;
    wchar_t tmp[MAX_PATH] = {};
    if (GetTempPathW(MAX_PATH, tmp) && tmp[0])
        cands.push_back(std::wstring(tmp) + L"aviutl2_proxylayer");

    // Cache must live INSIDE the host's writable data folder (derived from the
    // DLL location), never next to aviutl2.exe. Creating <exedir>\data makes
    // AviUtl2 switch to a portable data root and silently reset the entire
    // environment (language/plugins/layout) to defaults.
    const std::wstring dllCache = PluginDataFile(L"ProxyLayerCache");
    if (!dllCache.empty()) cands.push_back(dllCache);
    wchar_t la[MAX_PATH] = {};
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", la, MAX_PATH) && la[0])
        cands.push_back(std::wstring(la) + L"\\AviUtl2ProxyLayer");

    for (const auto& c : cands) {
        DWORD err = 0;
        if (TryMakeWritableDir(c, &err)) {
            resolved = c + L"\\";
            LogF(L"CacheDir selected: %s", c.c_str());
            return resolved;
        }
        LogF(L"CacheDir rejected: %s err=%u", c.c_str(), err);
    }
    Log(L"CacheDir: no writable dir; proxies stay in memory only");
    return L"";                        // GetProxy() then skips the on-disk PNG
}

static std::wstring MakeKey(const std::wstring& file, int div, int w, int h,
                            bool mark) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    uint64_t sz = 0, mt = 0;
    if (GetFileAttributesExW(file.c_str(), GetFileExInfoStandard, &fad)) {
        sz = ((uint64_t)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
        mt = ((uint64_t)fad.ftLastWriteTime.dwHighDateTime << 32) |
             fad.ftLastWriteTime.dwLowDateTime;
    }
    uint64_t hv = 1469598103934665603ull;
    auto mix = [&](uint64_t x) { hv ^= x; hv *= 1099511628211ull; };
    for (wchar_t c : file) { mix((unsigned char)(c & 0xFF)); mix((unsigned char)(c >> 8)); }
    mix(sz); mix(mt); mix((uint64_t)div); mix((uint64_t)w); mix((uint64_t)h);
    mix((uint64_t)(mark ? 1 : 0));
    mix(0x50524F58'76303200ull); // "PROXv02\0" schema tag (v02 = mark in key)
    wchar_t buf[48];
    _snwprintf_s(buf, _countof(buf), _TRUNCATE, L"%016llX_%d_%dx%d", hv, div, w, h);
    return buf;
}

// Stable key for one source file, independent of div / scene resolution.
static std::wstring FileKeyFor(const std::wstring& file) {
    return MakeKey(file, 0, 0, 0, false);   // hashes path + size + mtime
}
static ProxyEntry* FindProxy(const std::wstring& key) {
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_proxies.find(key);
    return (it != g_proxies.end() && !it->second.pm.empty())
        ? &it->second : nullptr;
}
static bool WriteProxyPng(const std::wstring& path, const ProxyEntry& e) {
    if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) return true;
    std::vector<uint8_t> straight = ToStraightRGBA8(e.pm);
    std::vector<uint8_t> bytes = png::encode_rgba8(straight.data(), e.pw, e.ph);
    HANDLE hf = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                            CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf == INVALID_HANDLE_VALUE) {
        LogF(L"proxy PNG create failed: %s err=%u", path.c_str(), GetLastError());
        return false;
    }
    DWORD written = 0;
    BOOL ok = WriteFile(hf, bytes.data(), (DWORD)bytes.size(), &written, nullptr);
    CloseHandle(hf);
    if (!ok || written != bytes.size()) { DeleteFileW(path.c_str()); return false; }
    return true;
}

static ProxyEntry* GetProxy(const std::wstring& file, int div,
                            const SourceView& src, bool mark) {
    const std::wstring key = MakeKey(file, div, src.w, src.h, mark);
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_proxies.find(key);
    if (it != g_proxies.end()) return &it->second;

    ProxyEntry e;
    e.div = div;
    e.key = key;
    e.pw = std::max(1, (src.w + div - 1) / div);
    e.ph = std::max(1, (src.h + div - 1) / div);

    // 1) official cross-frame main-memory image cache (cache2.h)
    const std::wstring cname = L"ProxyLayer\\" + key;
    if (g_cache && g_cache->get_image_cache && g_cache->create_image_cache) {
        CACHE_IMAGE c = g_cache->get_image_cache(g_cache, cname.c_str());
        if (c && c.width == e.pw && c.height == e.ph) {
            e.pm.assign(c.buffer, c.buffer + (size_t)e.pw * e.ph);
        } else {
            e.pm = Downsample(src, div);
            CACHE_IMAGE nc = g_cache->create_image_cache(g_cache, cname.c_str(), e.pw, e.ph);
            if (nc && nc.buffer)
                std::memcpy(nc.buffer, e.pm.data(), e.pm.size() * sizeof(PIXEL_RGBA));
        }
    } else {
        e.pm = Downsample(src, div);
    }

    // Debug marker BEFORE the PNG is written, so the "image:" VRAM texture and
    // the set_image_data() path both show it. Magenta is deliberately chosen:
    // the alignment fiducial detector only accepts pure-ish red (b < 95).
    if (mark) {
        const int bw = std::max(2, e.ph / 40);
        for (int y = 0; y < bw; ++y)
            for (int x = 0; x < e.pw; ++x)
                e.pm[(size_t)y * e.pw + x] = PIXEL_RGBA{ 255, 0, 255, 255 };
        e.marked = true;
    }

    // 2) proxy PNG on disk, loaded by host as "image:<path>" -> VRAM resident
    const std::wstring dir = CacheDir();
    if (!dir.empty()) {
        e.png_path = dir + key + L".png";
        e.png_ready = WriteProxyPng(e.png_path, e);
    }
    LogF(L"proxy built key=%s div=%d %dx%d -> %dx%d png=%d",
         key.c_str(), div, src.w, src.h, e.pw, e.ph, (int)e.png_ready);

    auto res = g_proxies.emplace(key, std::move(e));
    return &res.first->second;
}

// Safe fallback for every proxy failure: reproduce the original full-res image
// rather than returning false with nothing drawn (which yields a blank object).
static bool FallbackL0(FILTER_PROC_VIDEO* v, const SourceView& src, const wchar_t* why) {
    if (why && *why) {
        static std::atomic<int> n{ 0 };   // do not flood the host log at 30 fps
        if (n.fetch_add(1) < 5) Log(why);
    }
    const int W = src.w, H = src.h;
    // L0 used to re-convert the WHOLE image pixel-by-pixel and allocate a
    // second full-size buffer. For a 10000x6250 source that is a 250 MB
    // allocation + 62.5M virtual calls per frame, which showed up as
    // ~300 ms per filter invocation on real projects. The host's file cache
    // is already PIXEL_RGBA, so hand it straight to set_image_data().
    if (src.fmt == INPUT_PIXEL_FORMAT::RGBA && src.pitch == W * 4) {
        v->set_image_data(reinterpret_cast<const PIXEL_RGBA*>(src.data), W, H);
        return true;
    }
    std::vector<PIXEL_RGBA> full((size_t)W * H);
    if (src.fmt == INPUT_PIXEL_FORMAT::RGBA && src.pitch > W * 4) {
        // Padded rows: one memcpy per row instead of one call per pixel.
        for (int y = 0; y < H; ++y)
            std::memcpy(full.data() + (size_t)y * W,
                        src.data + (size_t)y * (size_t)src.pitch,
                        (size_t)W * sizeof(PIXEL_RGBA));
    } else {
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x)
                full[(size_t)y * W + x] = ReadSourcePixel(src, x, y);
    }
    v->set_image_data(full.data(), W, H);
    return true;
}

// Fast path keeps src.data == nullptr. Only a rare texture rejection needs the
// real full-resolution buffer, so decode it lazily there instead of on every
// frame.
static bool LazyL0(FILTER_PROC_VIDEO* v, const SourceView& src,
                   const std::wstring& file, const wchar_t* why) {
    if (src.data) return FallbackL0(v, src, why);
    if (!g_cache || !g_cache->get_image_file_cache) {
        Log(L"lazy L0: image cache unavailable"); return false;
    }
    CACHE_FILE_IMAGE img = g_cache->get_image_file_cache(file.c_str());
    if (!img || !img.buffer || img.width <= 0 || img.height <= 0) {
        Log(L"lazy L0: source decode failed");
        if (why && *why) Log(why);
        return false;
    }
    SourceView real{ (const uint8_t*)img.buffer, img.width, img.height,
                     img.pitch > 0 ? img.pitch : img.width * 4, img.format };
    return FallbackL0(v, real, why);
}

// Production path: upload the 1/div proxy texture, then scale the object's
// relative draw size back up. Geometry, camera and the whole downstream
// effect chain therefore stay identical to the original full-res image.
static bool DrawProxy(FILTER_PROC_VIDEO* v, ProxyEntry& px, int div) {
    v->set_image_data(px.pm.data(), px.pw, px.ph);
    // param is a RELATIVE setting (same as obj.ox / obj.sx).
    v->param->sx *= (float)div;
    v->param->sy *= (float)div;
    return true;
}

//------------------------------------------------------------------------------
// Probe
//------------------------------------------------------------------------------
static std::unordered_map<std::wstring, int> g_probe_count;
static void Probe(FILTER_PROC_VIDEO* v, int mode, int div, int state,
                  int W, int H) {
    if (!item_probe.value) return;
    wchar_t k[128];
    _snwprintf_s(k, _countof(k), _TRUNCATE, L"%lld_%d_%d_%d",
                 (long long)v->object->effect_id, mode, div, state);
    std::lock_guard<std::mutex> lk(g_mu);
    int& n = g_probe_count[k];
    ++n;
    if (n > 3 && (n % 120) != 0) return;

    OBJECT_IMAGE_PARAM base{};
    bool has_base = false;
    if (v->get_output_image_param)
        has_base = v->get_output_image_param(nullptr, 0.0, &base, sizeof(base));
    int cm = -1;
    if (v->get_camera_mode) cm = (int)v->get_camera_mode();
    bool cam_target = v->object->is_camera_target();
    bool cam_obj = v->get_camera_control_object && v->get_camera_control_object() != nullptr;

    const OBJECT_IMAGE_PARAM& p = *v->param;
    LogF(L"PROBE id=%lld f=%d mode=%d div=%d state=%d | src=%dx%d obj=%dx%d "
         L"camMode=%d camTarget=%d camObj=%d | param xyz=(%.2f,%.2f,%.2f) "
         L"r=(%.2f,%.2f,%.2f) s=(%.3f,%.3f,%.3f) c=(%.2f,%.2f,%.2f) a=%.2f | "
         L"base=%d base_s=(%.3f,%.3f,%.3f) base_c=(%.2f,%.2f,%.2f)",
         (long long)v->object->effect_id, v->object->frame, mode, div, state,
         W, H, v->object->width, v->object->height,
         cm, (int)cam_target, (int)cam_obj,
         p.x, p.y, p.z, p.rx, p.ry, p.rz, p.sx, p.sy, p.sz,
         p.cx, p.cy, p.cz, p.alpha,
         (int)has_base, base.sx, base.sy, base.sz, base.cx, base.cy, base.cz);
}

//------------------------------------------------------------------------------
// Performance telemetry (aggregated, one line per 60 filter invocations,
// plus a guaranteed final flush when the plugin unloads).
//------------------------------------------------------------------------------
struct PerfAgg {
    std::mutex mu;
    int    calls = 0, fast = 0, slow = 0;
    double sum_total = 0, sum_decode = 0, max_decode = 0;
    int    div_hist[7] = {};          // index = min(6, log2(div))
    ULONGLONG window_start = 0;
};
static PerfAgg g_perf;
// Why did a call end up on the L0 (full-resolution) path? Surfaced in the
// perf log so a slow project can be diagnosed without attaching a debugger.
static std::atomic<int> g_stat_gated{ 0 };      // export/save gate or unknown state
static std::atomic<int> g_stat_keep{ 0 };       // このレイヤーは元画像を維持
static std::atomic<int> g_stat_div1{ 0 };       // AUTO decided no downscale needed
static std::atomic<int> g_stat_cap{ 0 };        // preview budget raised div (v3 fix hit)
static std::atomic<int> g_stat_subscene{ 0 };   // rendered inside a composited sub-scene
static std::atomic<int> g_stat_scene_big{ 0 };  // scene canvas larger than preview budget
static std::atomic<int> g_stat_scene_maxw{ 0 }; // widest scene canvas seen in window
static std::atomic<int> g_stat_div1_maxmp{ 0 };// largest source (Mpx) among div=1 frames
static void NoteMaxW(int w) {
    int cur = g_stat_scene_maxw.load();
    while (w > cur && !g_stat_scene_maxw.compare_exchange_weak(cur, w)) {}
}
static void NoteDiv1Mpx(int mp) {
    int cur = g_stat_div1_maxmp.load();
    while (mp > cur && !g_stat_div1_maxmp.compare_exchange_weak(cur, mp)) {}
}

// Caller must hold g_perf.mu. Writes one summary line and resets the window.
static void PerfFlushLocked(const char* tag) {
    if (g_perf.calls <= 0) return;
    const ULONGLONG now = GetTickCount64();
    const double win = (double)(now - g_perf.window_start) / 1000.0;
    char line[700];
    SYSTEMTIME st; GetLocalTime(&st);
    _snprintf_s(line, _countof(line), _TRUNCATE,
        "[%02u/%02u %02u:%02u:%02u] %s calls=%d win=%.2fs fast=%d slow=%d "
        "filter_avg=%.3fms filter_sum=%.1fms decode_avg=%.3fms decode_max=%.1fms "
        "div[1]=%d [2]=%d [4]=%d [8]=%d [16]=%d [32]=%d [64]=%d "
        "L0:gate=%d keep=%d auto1=%d cap=%d sub=%d big=%d maxw=%d d1mp=%d veto=%d pair=%d\n",
        st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, tag,
        g_perf.calls, win, g_perf.fast, g_perf.slow,
        g_perf.sum_total / g_perf.calls, g_perf.sum_total,
        g_perf.slow ? g_perf.sum_decode / g_perf.slow : 0.0,
        g_perf.max_decode,
        g_perf.div_hist[0], g_perf.div_hist[1], g_perf.div_hist[2],
        g_perf.div_hist[3], g_perf.div_hist[4], g_perf.div_hist[5],
        g_perf.div_hist[6],
        g_stat_gated.exchange(0), g_stat_keep.exchange(0), g_stat_div1.exchange(0),
        g_stat_cap.exchange(0), g_stat_subscene.exchange(0),
        g_stat_scene_big.exchange(0), g_stat_scene_maxw.exchange(0),
        g_stat_div1_maxmp.exchange(0), g_size_veto.exchange(0),
        g_size_pair.exchange(0));
    PerfLogLine(line);
    g_perf.calls = g_perf.fast = g_perf.slow = 0;
    g_perf.sum_total = g_perf.sum_decode = g_perf.max_decode = 0;
    std::memset(g_perf.div_hist, 0, sizeof(g_perf.div_hist));
    g_perf.window_start = now;
}
static void PerfFlush(const char* tag) {
    std::lock_guard<std::mutex> lk(g_perf.mu);
    PerfFlushLocked(tag);
}

struct PerfRecorder {
    LARGE_INTEGER t0;
    double decode_ms = 0;
    bool   fast = false;
    int    div = 0, W = 0, H = 0;
    PerfRecorder() { QueryPerformanceCounter(&t0); }
    ~PerfRecorder() {
        LARGE_INTEGER e, f;
        QueryPerformanceCounter(&e);
        QueryPerformanceFrequency(&f);
        if (f.QuadPart <= 0 || div <= 0) return;  // setup-only early return
        const double total =
            (double)(e.QuadPart - t0.QuadPart) * 1000.0 / (double)f.QuadPart;
        std::lock_guard<std::mutex> lk(g_perf.mu);
        if (g_perf.window_start == 0) g_perf.window_start = GetTickCount64();
        ++g_perf.calls;
        g_perf.sum_total += total;
        if (fast) ++g_perf.fast; else ++g_perf.slow;
        if (decode_ms > 0) {
            g_perf.sum_decode += decode_ms;
            if (decode_ms > g_perf.max_decode) g_perf.max_decode = decode_ms;
        }
        int lg = 0;
        for (int d = div; d > 1 && lg < 6; d >>= 1) ++lg;
        g_perf.div_hist[lg]++;
        if (g_perf.calls >= 60) PerfFlushLocked("W");
    }
};

//------------------------------------------------------------------------------
// Main filter proc
//------------------------------------------------------------------------------
bool func_proc_video(FILTER_PROC_VIDEO* v) {
    if (!v || !v->param || !v->object) return false;
    PerfRecorder perf;

    int state = -1;
    if (g_edit && g_edit->get_edit_state) {
        state = g_edit->get_edit_state();
    } else if (g_event_state.load() >= 0) {
        state = g_event_state.load();
    }
    const bool saving = (state == EDIT_HANDLE::EDIT_STATE_SAVE) || item_sim_save.value;

    constexpr int mode = 3;   // fixed production path, see Effect settings
    const int level = std::min(5, std::max(0, (int)item_level.value));
    int div = (level == 0) ? 0 : (1 << level);   // 0 = AUTO unresolved
    const bool auto_level = (level == 0);
    bool gated = false;

    // Hard export gate. If we cannot read the edit state at all, stay on L0:
    // a proxy that leaks into an export is worse than no optimisation.
    if ((saving && item_force_l0.value) || state < 0) {
        static std::atomic<int> gate_logged{ 0 };
        if (item_probe.value && gate_logged.fetch_add(1) < 3)
            LogF(L"EXPORT GATE fired state=%d sim=%d mode %d div=%d -> L0 (div=1)",
                 state, (int)item_sim_save.value, mode, div);
        div = 1; gated = true;
    }

    const std::wstring file = item_file.value ? item_file.value : L"";
    if (file.empty()) { Log(L"no source file configured"); return false; }
    if (!g_cache || !g_cache->get_image_file_cache) {
        Log(L"InitializeCache was not called; staying on L0");
        return false;
    }
    const int scene_w = (v->scene && v->scene->width  > 0) ? v->scene->width  : 1920;
    const int scene_h = (v->scene && v->scene->height > 0) ? v->scene->height : 1080;
    // SCENE_INFO::origin_id is the scene that STARTED this render. When it
    // differs from id we are inside a sub-scene being composited into the
    // master. Its width/height then describe the sub-scene canvas, NOT what
    // the viewer sees - exactly the case AUTO v2 mis-measured.
    const bool composited = (v->scene && v->scene->origin_id != v->scene->id);
    if (composited) g_stat_subscene.fetch_add(1);
    if ((double)scene_w * (double)scene_h > kOversizedScenePx)
        g_stat_scene_big.fetch_add(1);
    NoteMaxW(scene_w);
    const bool mark = item_mark.value;
    const std::wstring fkey = FileKeyFor(file);

    // ---- Source dimensions remembered across frames -----------------------
    // The host's decoded 40 MPx original is only needed ONCE, when the proxy
    // is built. Asking for it on every frame made PV.aup2 (~100 such sources)
    // thrash the image cache and largely cancelled the proxy speed-up.
    SrcDims dims;
    bool haveDims = false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_src_dims.find(fkey);
        if (it != g_src_dims.end() && it->second.w > 0 && it->second.h > 0) {
            dims = it->second;
            haveDims = true;
        }
    }
    if (auto_level && !gated && haveDims)
        div = AutoDiv(dims.w, dims.h, scene_w, scene_h, composited);
    const bool wantL0 = gated || item_keep_original.value || div == 1;
    if (gated)                  g_stat_gated.fetch_add(1);
    if (item_keep_original.value) g_stat_keep.fetch_add(1);
    if (!gated && !item_keep_original.value && div == 1) g_stat_div1.fetch_add(1);

    // ---- FAST PATH: proxy already built -> never decode the original ------
    ProxyEntry* px = nullptr;
    if (!wantL0 && haveDims && div >= 2) {
        const std::wstring key = MakeKey(file, div, dims.w, dims.h, mark);
        px = FindProxy(key);
    }

    auto common = [&](const SourceView& src, int W, int H) -> bool {
        perf.W = W; perf.H = H; perf.div = div;
        // This object really is full resolution. Tell the luaJIT proxy so it
        // never rewrites an obj.w/obj.h that coincidentally equals some other
        // object's downscaled proxy dimension.
        if (wantL0 && W > 0 && H > 0) RegisterNativeSize(W, H);
        // Count once per invocation (both fast and slow paths funnel here):
        // did the v3 preview budget raise div above what the raw scene would
        // have produced? This is the direct proof the sub-scene fix is active.
        if (auto_level && !gated && W > 0 && H > 0) {
            bool capHit = false;
            (void)AutoDiv(W, H, scene_w, scene_h, composited, &capHit);
            if (capHit) g_stat_cap.fetch_add(1);
            if (div == 1 && !item_keep_original.value)
                NoteDiv1Mpx((int)(((double)W * (double)H) / 1000000.0 + 0.5));
        }
        {
            static std::unordered_map<std::wstring, int> active_seen;
            wchar_t ak[256];
            _snwprintf_s(ak, _countof(ak), _TRUNCATE, L"%lld_%d_%d_%d",
                         (long long)v->object->effect_id, mode, div, state);
            std::lock_guard<std::mutex> lk(g_mu);
            if (active_seen.emplace(ak, 1).second) {
                LogF(L"ProxyLayer ACTIVE id=%lld mode=%d level=%s div=%d state=%d | "
                     L"%dx%d (%.1f MPx) -> %dx%d | scene=%dx%d need=%.2f | %s | file=%s",
                     (long long)v->object->effect_id, mode,
                     auto_level ? L"AUTO" : L"MANUAL", div, state,
                     W, H, (double)W * (double)H / 1000000.0,
                     (W + div - 1) / div, (H + div - 1) / div,
                     scene_w, scene_h, AutoNeed(W, H, scene_w, scene_h, composited),
                     src.data ? L"decoded" : L"proxy-cache", file.c_str());
            }
        }
        Probe(v, mode, div, state, W, H);
        if (item_keep_original.value)
            return LazyL0(v, src, file, L"layer opted out, original size preserved");
        if (div == 1)
            return LazyL0(v, src, file, nullptr);
        if (!px || px->pm.empty())
            return LazyL0(v, src, file, L"proxy build failed; falling back to L0");
        if (div > 1) RegisterSizeMap(px->pw, px->ph, W, H);
        return DrawProxy(v, *px, div);
    };

    if (px) {
        perf.fast = true;
        SourceView empty{};
        return common(empty, dims.w, dims.h);   // img never requested
    }

    // ---- SLOW PATH: first frame for this (file, div), L0 or export --------
    LARGE_INTEGER t0d, t1d, freq;
    QueryPerformanceCounter(&t0d);
    CACHE_FILE_IMAGE img = g_cache->get_image_file_cache(file.c_str());
    QueryPerformanceCounter(&t1d);
    QueryPerformanceFrequency(&freq);
    if (freq.QuadPart > 0)
        perf.decode_ms = (double)(t1d.QuadPart - t0d.QuadPart) * 1000.0
                         / (double)freq.QuadPart;
    if (!img || !img.buffer || img.width <= 0 || img.height <= 0) {
        LogF(L"get_image_file_cache failed for %s", file.c_str());
        return false;
    }
    SourceView src;
    src.data  = (const uint8_t*)img.buffer;
    src.w     = img.width;
    src.h     = img.height;
    src.pitch = img.pitch > 0 ? img.pitch : img.width * 4;
    src.fmt   = img.format;
    const int W = src.w, H = src.h;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_src_dims[fkey] = SrcDims{ W, H };
    }
    if (auto_level && !gated) div = AutoDiv(W, H, scene_w, scene_h, composited);
    if (div < 1) div = 1;

    // YUY2 / YC48 are not 4-byte-per-pixel layouts; reading them through the
    // RGBA path would overrun a row. Refuse rather than risk a bad access.
    if (src.fmt == INPUT_PIXEL_FORMAT::YUY2 ||
        src.fmt == INPUT_PIXEL_FORMAT::YC48 ||
        src.pitch < W * 4) {
        LogF(L"unsupported pixel format=%d pitch=%d; ProxyLayer disabled for this file",
             (int)src.fmt, src.pitch);
        return false;
    }
    if (!wantL0 && div >= 2)
        px = GetProxy(file, div, src, mark);
    return common(src, W, H);        // img stays alive through the whole call
}
