#include "chat_overlay.h"
#include "config.h"
#include "ue2_hook.h"
#include "win_lock.h"

#include <windows.h>
#include <d3d9.h>
#include <atomic>
#include <cstdint>
#include <cstring>

namespace swat4chat {
HMODULE g_selfModule = nullptr;
}

using namespace swat4chat;

namespace {

// ============================================================================
// Real dinput8.dll passthrough state
// ============================================================================
HMODULE g_realDInput8 = nullptr;
WinLock g_initMutex;
PluginConfig g_cfg;
bool g_configLoaded = false;

using FnDirectInput8Create = HRESULT (WINAPI*)(HINSTANCE, DWORD, REFIID, LPVOID*, LPUNKNOWN);
using FnDllCanUnloadNow = HRESULT (WINAPI*)();
using FnDllGetClassObject = HRESULT (WINAPI*)(REFCLSID, REFIID, LPVOID*);
using FnDllRegisterServer = HRESULT (WINAPI*)();
using FnDllUnregisterServer = HRESULT (WINAPI*)();
using FnGetdfDIJoystick = const void* (WINAPI*)();

FnDirectInput8Create g_origDirectInput8Create = nullptr;
FnDllCanUnloadNow g_origDllCanUnloadNow = nullptr;
FnDllGetClassObject g_origDllGetClassObject = nullptr;
FnDllRegisterServer g_origDllRegisterServer = nullptr;
FnDllUnregisterServer g_origDllUnregisterServer = nullptr;
FnGetdfDIJoystick g_origGetdfDIJoystick = nullptr;

// ============================================================================
// Direct3D9 inline detour / IAT fallback state
// ============================================================================
using FnDirect3DCreate9 = IDirect3D9* (WINAPI*)(UINT);

struct D3D9Detour {
    uint8_t* target = nullptr;
    uint8_t* trampoline = nullptr;
    uint8_t savedBytes[16] = {};
    size_t patchLen = 0;
    bool active = false;
};

D3D9Detour g_d3d9Detour;
FnDirect3DCreate9 g_origDirect3DCreate9 = nullptr;
void** g_patchedIatSlot = nullptr;
std::atomic<bool> g_d3d9Hooked{false};

// ntdll LdrRegisterDllNotification minimal ABI declarations (Vista+)
struct MyUnicodeString {
    USHORT Length;
    USHORT MaximumLength;
    PWSTR Buffer;
};
struct MyLdrDllLoadedData {
    ULONG Flags;
    const MyUnicodeString* FullDllName;
    const MyUnicodeString* BaseDllName;
    PVOID DllBase;
    ULONG SizeOfImage;
};
union MyLdrDllNotificationData {
    MyLdrDllLoadedData Loaded;
    MyLdrDllLoadedData Unloaded;
};
using FnLdrDllNotification = VOID (CALLBACK*)(ULONG Reason, const MyLdrDllNotificationData* Data, PVOID Context);
using FnLdrRegisterDllNotification = LONG (NTAPI*)(ULONG Flags, FnLdrDllNotification Callback, PVOID Context, PVOID* Cookie);
using FnLdrUnregisterDllNotification = LONG (NTAPI*)(PVOID Cookie);

PVOID g_ldrCookie = nullptr;

// ============================================================================
// Zero-Wrapper D3D9 VTable Hook State (returns genuine realD3D / realDev to SWAT4!)
// Eliminates all COM wrapper refcount/identity conflicts on Win10 22H2 Alt+Tab
// and draws cleanly inside SWAT4's existing EndScene() (zero double BeginScene,
// zero interference during UD3DRenderDevice::SetRes() bootstrap Present!).
// ============================================================================
using FnD3D9CreateDevice = HRESULT (STDMETHODCALLTYPE*)(
    IDirect3D9*, UINT, D3DDEVTYPE, HWND, DWORD, D3DPRESENT_PARAMETERS*, IDirect3DDevice9**);
using FnDevRelease = ULONG (STDMETHODCALLTYPE*)(IDirect3DDevice9*);
using FnDevTestCoopLevel = HRESULT (STDMETHODCALLTYPE*)(IDirect3DDevice9*);
using FnDevReset = HRESULT (STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRESENT_PARAMETERS*);
using FnDevPresent = HRESULT (STDMETHODCALLTYPE*)(
    IDirect3DDevice9*, const RECT*, const RECT*, HWND, const RGNDATA*);
using FnDevEndScene = HRESULT (STDMETHODCALLTYPE*)(IDirect3DDevice9*);

constexpr size_t kD3D9Slot_CreateDevice = 16;
constexpr size_t kDevSlot_Release = 2;
constexpr size_t kDevSlot_TestCoopLevel = 3;
constexpr size_t kDevSlot_Reset = 16;
constexpr size_t kDevSlot_Present = 17;
constexpr size_t kDevSlot_EndScene = 42;

struct D3D9VtableHook {
    void** vtbl = nullptr;
    FnD3D9CreateDevice origCreateDevice = nullptr;
};

struct DevVtableHook {
    void** vtbl = nullptr;
    FnDevRelease origRelease = nullptr;
    FnDevTestCoopLevel origTestCoopLevel = nullptr;
    FnDevReset origReset = nullptr;
    FnDevPresent origPresent = nullptr;
    FnDevEndScene origEndScene = nullptr;
};

constexpr int kMaxVtableCache = 64;
WinLock g_vtblMutex;
D3D9VtableHook g_d3dVtables[kMaxVtableCache];
std::atomic<int> g_d3dVtableCount{0};
DevVtableHook g_devVtables[kMaxVtableCache];
std::atomic<int> g_devVtableCount{0};
DevVtableHook g_activeDevHook; // Fast lock-free copy for the currently active device
FnDevRelease g_fallbackOrigRelease = nullptr;
FnDevTestCoopLevel g_fallbackOrigTestCoop = nullptr;
FnDevReset g_fallbackOrigReset = nullptr;
FnDevPresent g_fallbackOrigPresent = nullptr;
FnDevEndScene g_fallbackOrigEndScene = nullptr;
FnD3D9CreateDevice g_fallbackOrigCreateDevice = nullptr;

IDirect3DDevice9* g_activeRealDev = nullptr;
HWND g_targetWnd = nullptr;
bool g_windowed = true;
bool g_deviceLost = false;
bool g_deviceInitPending = false;
bool g_renderedThisFrame = false;
bool g_inOverlayRender = false;
bool g_startupHooksDone = false;
std::atomic<DWORD> g_releaseGuardTid{0};

HWND g_hookedHwnd = nullptr;
WNDPROC g_origWndProc = nullptr;
bool g_origWndProcUnicode = true;

// Resolve an export directly from a loaded module's PE Export Address Table
// so Windows apphelp.dll GetProcAddress shims cannot hijack or recurse into us.
void* ResolveRealModuleExport(HMODULE mod, const char* funcName) {
    if (!mod || !funcName) return nullptr;
    const auto* base = reinterpret_cast<const uint8_t*>(mod);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) {
        return reinterpret_cast<void*>(GetProcAddress(mod, funcName));
    }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_EXPORT) {
        return reinterpret_cast<void*>(GetProcAddress(mod, funcName));
    }
    const IMAGE_DATA_DIRECTORY& expData = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (expData.VirtualAddress == 0 || expData.Size == 0) {
        return reinterpret_cast<void*>(GetProcAddress(mod, funcName));
    }
    const auto* expDir = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(base + expData.VirtualAddress);
    const auto* nameRvas = reinterpret_cast<const DWORD*>(base + expDir->AddressOfNames);
    const auto* ordinals = reinterpret_cast<const WORD*>(base + expDir->AddressOfNameOrdinals);
    const auto* funcRvas = reinterpret_cast<const DWORD*>(base + expDir->AddressOfFunctions);

    for (DWORD i = 0; i < expDir->NumberOfNames; ++i) {
        const char* curName = reinterpret_cast<const char*>(base + nameRvas[i]);
        if (std::strcmp(curName, funcName) == 0) {
            const WORD ordIdx = ordinals[i];
            if (ordIdx >= expDir->NumberOfFunctions) break;
            const DWORD rva = funcRvas[ordIdx];
            if (rva >= expData.VirtualAddress && rva < expData.VirtualAddress + expData.Size) {
                return reinterpret_cast<void*>(GetProcAddress(mod, funcName));
            }
            return const_cast<uint8_t*>(base + rva);
        }
    }
    return reinterpret_cast<void*>(GetProcAddress(mod, funcName));
}

inline wchar_t AsciiLowerW(wchar_t c) noexcept {
    return (c >= L'A' && c <= L'Z') ? (wchar_t)(c + (L'a' - L'A')) : c;
}

inline char AsciiLowerA(char c) noexcept {
    return (c >= 'A' && c <= 'Z') ? (char)(c + ('a' - 'A')) : c;
}

bool AsciiEqualsI(const char* a, const char* b) noexcept {
    if (!a || !b) return false;
    while (*a && *b) {
        if (AsciiLowerA(*a++) != AsciiLowerA(*b++)) return false;
    }
    return (*a == '\0' && *b == '\0');
}

bool UnicodeStringEqualsI(const MyUnicodeString* us, const wchar_t* lit) {
    if (!us || !us->Buffer || !lit) return false;
    const size_t n = us->Length / sizeof(wchar_t);
    size_t i = 0;
    for (; i < n && lit[i] != L'\0'; ++i) {
        if (AsciiLowerW(us->Buffer[i]) != AsciiLowerW(lit[i])) return false;
    }
    return (i == n && lit[i] == L'\0');
}

// ============================================================================
// One-time WndProc hook (installed once on first real EndScene AFTER WinDrv &
// DirectInput8 have initialized; NEVER mutated/probed during Alt+Tab!)
// ============================================================================
LRESULT CALLBACK Hooked_WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

void DetachWndProcOnUnload() {
    if (g_hookedHwnd && g_origWndProc && IsWindow(g_hookedHwnd)) {
        LONG_PTR curProc = g_origWndProcUnicode
            ? GetWindowLongPtrW(g_hookedHwnd, GWLP_WNDPROC)
            : GetWindowLongPtrA(g_hookedHwnd, GWLP_WNDPROC);
        if (curProc == reinterpret_cast<LONG_PTR>(&Hooked_WndProc)) {
            if (g_origWndProcUnicode) {
                SetWindowLongPtrW(g_hookedHwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(g_origWndProc));
            } else {
                SetWindowLongPtrA(g_hookedHwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(g_origWndProc));
            }
        }
    }
    g_hookedHwnd = nullptr;
    g_origWndProc = nullptr;
}

LRESULT CALLBACK Hooked_WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_NCDESTROY && hwnd == g_hookedHwnd) {
        WNDPROC orig = g_origWndProc;
        bool isUni = g_origWndProcUnicode;
        g_hookedHwnd = nullptr;
        g_origWndProc = nullptr;
        if (orig) {
            return isUni ? CallWindowProcW(orig, hwnd, msg, wParam, lParam)
                         : CallWindowProcA(orig, hwnd, msg, wParam, lParam);
        }
        return isUni ? DefWindowProcW(hwnd, msg, wParam, lParam)
                     : DefWindowProcA(hwnd, msg, wParam, lParam);
    }

    LRESULT customRes = 0;
    if (ChatOverlay::Instance().HandleWndProc(hwnd, msg, wParam, lParam, customRes)) {
        return customRes;
    }
    if (g_origWndProc) {
        return g_origWndProcUnicode ? CallWindowProcW(g_origWndProc, hwnd, msg, wParam, lParam)
                                    : CallWindowProcA(g_origWndProc, hwnd, msg, wParam, lParam);
    }
    return g_origWndProcUnicode ? DefWindowProcW(hwnd, msg, wParam, lParam)
                                : DefWindowProcA(hwnd, msg, wParam, lParam);
}

void AttachWndProcOnce(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return;
    if (hwnd == g_hookedHwnd && g_origWndProc) return;
    if (g_hookedHwnd && g_hookedHwnd != hwnd) {
        DetachWndProcOnUnload();
    }
    const bool isUni = (IsWindowUnicode(hwnd) != FALSE);
    LONG_PTR curProc = isUni ? GetWindowLongPtrW(hwnd, GWLP_WNDPROC) : GetWindowLongPtrA(hwnd, GWLP_WNDPROC);
    if (curProc == reinterpret_cast<LONG_PTR>(&Hooked_WndProc)) {
        g_hookedHwnd = hwnd;
        return;
    }
    g_hookedHwnd = hwnd;
    g_origWndProcUnicode = isUni;
    if (g_origWndProcUnicode) {
        g_origWndProc = reinterpret_cast<WNDPROC>(
            SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&Hooked_WndProc)));
    } else {
        g_origWndProc = reinterpret_cast<WNDPROC>(
            SetWindowLongPtrA(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&Hooked_WndProc)));
    }
    DebugLog("Attached WndProc hook once on hwnd=%p (unicode=%d, prev=%p)", hwnd, g_origWndProcUnicode ? 1 : 0, g_origWndProc);
}

// ============================================================================
// VTable Patching Helpers
// ============================================================================
bool WriteVtableSlot(void** vtbl, size_t slot, void* newFn) {
    if (!vtbl || !newFn) return false;
    DWORD oldProt = 0;
    if (!VirtualProtect(&vtbl[slot], sizeof(void*), PAGE_READWRITE, &oldProt)) {
        return false;
    }
    vtbl[slot] = newFn;
    DWORD dummy = 0;
    VirtualProtect(&vtbl[slot], sizeof(void*), oldProt, &dummy);
    return true;
}

const D3D9VtableHook* FindD3D9Vtable(void** vtbl) {
    const int n = g_d3dVtableCount.load(std::memory_order_acquire);
    for (int i = n - 1; i >= 0; --i) {
        if (g_d3dVtables[i].vtbl == vtbl) return &g_d3dVtables[i];
    }
    return (n > 0) ? &g_d3dVtables[n - 1] : nullptr;
}

const DevVtableHook* FindDevVtable(void** vtbl) {
    if (vtbl && g_activeDevHook.vtbl == vtbl && g_activeDevHook.origRelease) {
        return &g_activeDevHook;
    }
    const int n = g_devVtableCount.load(std::memory_order_acquire);
    for (int i = n - 1; i >= 0; --i) {
        if (g_devVtables[i].vtbl == vtbl) return &g_devVtables[i];
    }
    if (g_activeDevHook.origRelease) return &g_activeDevHook;
    return (n > 0) ? &g_devVtables[n - 1] : nullptr;
}

ULONG STDMETHODCALLTYPE Hooked_DevRelease(IDirect3DDevice9* self);
HRESULT STDMETHODCALLTYPE Hooked_TestCooperativeLevel(IDirect3DDevice9* self);
HRESULT STDMETHODCALLTYPE Hooked_Reset(IDirect3DDevice9* self, D3DPRESENT_PARAMETERS* pp);
HRESULT STDMETHODCALLTYPE Hooked_Present(IDirect3DDevice9* self, const RECT* src, const RECT* dst, HWND dstWnd, const RGNDATA* dirty);
HRESULT STDMETHODCALLTYPE Hooked_EndScene(IDirect3DDevice9* self);
HRESULT STDMETHODCALLTYPE Hooked_CreateDevice(IDirect3D9* self, UINT Adapter, D3DDEVTYPE DeviceType, HWND hFocusWindow,
                                              DWORD BehaviorFlags, D3DPRESENT_PARAMETERS* pp, IDirect3DDevice9** ppDev);

void HookD3D9Vtable(IDirect3D9* d3d) {
    if (!d3d) return;
    void** vtbl = *reinterpret_cast<void***>(d3d);
    if (!vtbl) return;

    WinLockGuard lk(g_vtblMutex);
    void* curSlot = vtbl[kD3D9Slot_CreateDevice];
    if (curSlot == reinterpret_cast<void*>(&Hooked_CreateDevice)) {
        return; // Already live-patched
    }

    FnD3D9CreateDevice orig = reinterpret_cast<FnD3D9CreateDevice>(curSlot);
    g_fallbackOrigCreateDevice = orig;

    // Update existing entry if address was reused, or append / recycle oldest slot (never hits a cap!)
    const int n = g_d3dVtableCount.load(std::memory_order_relaxed);
    int idx = -1;
    for (int i = 0; i < n; ++i) {
        if (g_d3dVtables[i].vtbl == vtbl) { idx = i; break; }
    }
    bool appended = false;
    if (idx < 0) {
        if (n < kMaxVtableCache) {
            idx = n;
            appended = true;
        } else {
            idx = 0;
        }
    }
    g_d3dVtables[idx].vtbl = vtbl;
    g_d3dVtables[idx].origCreateDevice = orig;
    if (appended) {
        g_d3dVtableCount.store(n + 1, std::memory_order_release);
    }


    if (WriteVtableSlot(vtbl, kD3D9Slot_CreateDevice, reinterpret_cast<void*>(&Hooked_CreateDevice))) {
        DebugLog("Hooked IDirect3D9 vtable=%p slot[16] CreateDevice=%p", vtbl, curSlot);
    }
}

void HookDeviceVtable(IDirect3DDevice9* dev) {
    if (!dev) return;
    void** vtbl = *reinterpret_cast<void***>(dev);
    if (!vtbl) return;

    WinLockGuard lk(g_vtblMutex);
    // Real Windows d3d9.dll embeds a writable per-instance vtable inside EVERY IDirect3DDevice9
    // (realDev + 0x2F5C). On repeated Alt+Tab / Alt+Enter, d3d9.dll allocates fresh vtables or
    // re-initializes reused heap addresses with unhooked pointers. Always inspect live slots and
    // re-patch whenever unhooked, with no fixed limit on Alt+Tab count!
    DevVtableHook fresh{};
    fresh.vtbl = vtbl;

    const DevVtableHook* existing = nullptr;
    const int n = g_devVtableCount.load(std::memory_order_relaxed);
    int existingIdx = -1;
    for (int i = 0; i < n; ++i) {
        if (g_devVtables[i].vtbl == vtbl) {
            existing = &g_devVtables[i];
            existingIdx = i;
            break;
        }
    }

    auto resolveOrig = [](void* cur, void* hookFn, void* prevOrig, void* fallback) -> void* {
        if (cur && cur != hookFn) return cur;
        if (prevOrig) return prevOrig;
        return fallback;
    };

    fresh.origRelease = reinterpret_cast<FnDevRelease>(resolveOrig(
        vtbl[kDevSlot_Release], reinterpret_cast<void*>(&Hooked_DevRelease),
        existing ? reinterpret_cast<void*>(existing->origRelease) : nullptr,
        reinterpret_cast<void*>(g_fallbackOrigRelease)));
    fresh.origTestCoopLevel = reinterpret_cast<FnDevTestCoopLevel>(resolveOrig(
        vtbl[kDevSlot_TestCoopLevel], reinterpret_cast<void*>(&Hooked_TestCooperativeLevel),
        existing ? reinterpret_cast<void*>(existing->origTestCoopLevel) : nullptr,
        reinterpret_cast<void*>(g_fallbackOrigTestCoop)));
    fresh.origReset = reinterpret_cast<FnDevReset>(resolveOrig(
        vtbl[kDevSlot_Reset], reinterpret_cast<void*>(&Hooked_Reset),
        existing ? reinterpret_cast<void*>(existing->origReset) : nullptr,
        reinterpret_cast<void*>(g_fallbackOrigReset)));
    fresh.origPresent = reinterpret_cast<FnDevPresent>(resolveOrig(
        vtbl[kDevSlot_Present], reinterpret_cast<void*>(&Hooked_Present),
        existing ? reinterpret_cast<void*>(existing->origPresent) : nullptr,
        reinterpret_cast<void*>(g_fallbackOrigPresent)));
    fresh.origEndScene = reinterpret_cast<FnDevEndScene>(resolveOrig(
        vtbl[kDevSlot_EndScene], reinterpret_cast<void*>(&Hooked_EndScene),
        existing ? reinterpret_cast<void*>(existing->origEndScene) : nullptr,
        reinterpret_cast<void*>(g_fallbackOrigEndScene)));

    if (fresh.origRelease) g_fallbackOrigRelease = fresh.origRelease;
    if (fresh.origTestCoopLevel) g_fallbackOrigTestCoop = fresh.origTestCoopLevel;
    if (fresh.origReset) g_fallbackOrigReset = fresh.origReset;
    if (fresh.origPresent) g_fallbackOrigPresent = fresh.origPresent;
    if (fresh.origEndScene) g_fallbackOrigEndScene = fresh.origEndScene;

    g_activeDevHook = fresh;

    int idx = existingIdx;
    bool appended = false;
    if (idx < 0) {
        if (n < kMaxVtableCache) {
            idx = n;
            appended = true;
        } else {
            // Shift oldest entry out (per-device dynamic vtables from earlier Alt+Tabs are already freed)
            for (int i = 1; i < kMaxVtableCache; ++i) {
                g_devVtables[i - 1] = g_devVtables[i];
            }
            idx = kMaxVtableCache - 1;
        }
    }
    g_devVtables[idx] = fresh;
    if (appended) {
        g_devVtableCount.store(n + 1, std::memory_order_release);
    }

    bool patchedAny = false;
    if (vtbl[kDevSlot_Release] != reinterpret_cast<void*>(&Hooked_DevRelease)) {
        WriteVtableSlot(vtbl, kDevSlot_Release, reinterpret_cast<void*>(&Hooked_DevRelease));
        patchedAny = true;
    }
    if (vtbl[kDevSlot_TestCoopLevel] != reinterpret_cast<void*>(&Hooked_TestCooperativeLevel)) {
        WriteVtableSlot(vtbl, kDevSlot_TestCoopLevel, reinterpret_cast<void*>(&Hooked_TestCooperativeLevel));
        patchedAny = true;
    }
    if (vtbl[kDevSlot_Reset] != reinterpret_cast<void*>(&Hooked_Reset)) {
        WriteVtableSlot(vtbl, kDevSlot_Reset, reinterpret_cast<void*>(&Hooked_Reset));
        patchedAny = true;
    }
    if (vtbl[kDevSlot_Present] != reinterpret_cast<void*>(&Hooked_Present)) {
        WriteVtableSlot(vtbl, kDevSlot_Present, reinterpret_cast<void*>(&Hooked_Present));
        patchedAny = true;
    }
    if (vtbl[kDevSlot_EndScene] != reinterpret_cast<void*>(&Hooked_EndScene)) {
        WriteVtableSlot(vtbl, kDevSlot_EndScene, reinterpret_cast<void*>(&Hooked_EndScene));
        patchedAny = true;
    }

    if (patchedAny) {
        DebugLog("Hooked IDirect3DDevice9 vtable=%p (Release=%p TestCoop=%p Reset=%p Present=%p EndScene=%p)",
                 vtbl,
                 reinterpret_cast<void*>(fresh.origRelease),
                 reinterpret_cast<void*>(fresh.origTestCoopLevel),
                 reinterpret_cast<void*>(fresh.origReset),
                 reinterpret_cast<void*>(fresh.origPresent),
                 reinterpret_cast<void*>(fresh.origEndScene));
    }
}

void UnhookAllVtables() {
    WinLockGuard lk(g_vtblMutex);
    // Only restore the currently active device's vtable (older per-device dynamic vtables were
    // embedded in already-freed IDirect3DDevice9 instances and must not be dereferenced!).
    if (g_activeRealDev && g_activeDevHook.vtbl) {
        void** vtbl = *reinterpret_cast<void***>(g_activeRealDev);
        if (vtbl == g_activeDevHook.vtbl) {
            if (vtbl[kDevSlot_Release] == reinterpret_cast<void*>(&Hooked_DevRelease) && g_activeDevHook.origRelease)
                WriteVtableSlot(vtbl, kDevSlot_Release, reinterpret_cast<void*>(g_activeDevHook.origRelease));
            if (vtbl[kDevSlot_TestCoopLevel] == reinterpret_cast<void*>(&Hooked_TestCooperativeLevel) && g_activeDevHook.origTestCoopLevel)
                WriteVtableSlot(vtbl, kDevSlot_TestCoopLevel, reinterpret_cast<void*>(g_activeDevHook.origTestCoopLevel));
            if (vtbl[kDevSlot_Reset] == reinterpret_cast<void*>(&Hooked_Reset) && g_activeDevHook.origReset)
                WriteVtableSlot(vtbl, kDevSlot_Reset, reinterpret_cast<void*>(g_activeDevHook.origReset));
            if (vtbl[kDevSlot_Present] == reinterpret_cast<void*>(&Hooked_Present) && g_activeDevHook.origPresent)
                WriteVtableSlot(vtbl, kDevSlot_Present, reinterpret_cast<void*>(g_activeDevHook.origPresent));
            if (vtbl[kDevSlot_EndScene] == reinterpret_cast<void*>(&Hooked_EndScene) && g_activeDevHook.origEndScene)
                WriteVtableSlot(vtbl, kDevSlot_EndScene, reinterpret_cast<void*>(g_activeDevHook.origEndScene));
        }
    }
    g_activeDevHook = {};
    g_devVtableCount.store(0, std::memory_order_release);

    const int n = g_d3dVtableCount.load(std::memory_order_relaxed);
    for (int i = 0; i < n; ++i) {
        auto& e = g_d3dVtables[i];
        if (e.vtbl && e.origCreateDevice && e.vtbl[kD3D9Slot_CreateDevice] == reinterpret_cast<void*>(&Hooked_CreateDevice)) {
            WriteVtableSlot(e.vtbl, kD3D9Slot_CreateDevice, reinterpret_cast<void*>(e.origCreateDevice));
        }
    }
    g_d3dVtableCount.store(0, std::memory_order_release);
}

// ============================================================================
// Hooked D3D9 Methods (100% genuine realD3D / realDev pointers!)
// ============================================================================
HRESULT STDMETHODCALLTYPE Hooked_CreateDevice(IDirect3D9* self, UINT Adapter, D3DDEVTYPE DeviceType, HWND hFocusWindow,
                                              DWORD BehaviorFlags, D3DPRESENT_PARAMETERS* pp, IDirect3DDevice9** ppDev) {
    const auto* entry = self ? FindD3D9Vtable(*reinterpret_cast<void***>(self)) : nullptr;
    if (!entry || !entry->origCreateDevice) return D3DERR_INVALIDCALL;

    if (g_activeRealDev) {
        ChatOverlay::Instance().OnLostDevice();
    }

    HRESULT hr = entry->origCreateDevice(self, Adapter, DeviceType, hFocusWindow, BehaviorFlags, pp, ppDev);
    IDirect3DDevice9* realDev = (ppDev) ? *ppDev : nullptr;
    DebugLog("IDirect3D9::CreateDevice -> hr=0x%08lX realDev=%p hwnd=%p windowed=%d (%ux%u)",
             (unsigned long)hr, realDev, hFocusWindow,
             pp ? (int)pp->Windowed : -1,
             pp ? (unsigned)pp->BackBufferWidth : 0u,
             pp ? (unsigned)pp->BackBufferHeight : 0u);

    if (SUCCEEDED(hr) && realDev && g_cfg.enabled) {
        g_activeRealDev = realDev;
        g_targetWnd = hFocusWindow ? hFocusWindow : (pp ? pp->hDeviceWindow : nullptr);
        g_windowed = pp ? (pp->Windowed != FALSE) : true;
        g_deviceLost = false;
        g_deviceInitPending = true;
        g_renderedThisFrame = false;
        HookDeviceVtable(realDev);
    }
    return hr;
}

ULONG STDMETHODCALLTYPE Hooked_DevRelease(IDirect3DDevice9* self) {
    const auto* entry = self ? FindDevVtable(*reinterpret_cast<void***>(self)) : nullptr;
    if (!entry || !entry->origRelease) return 0;

    const DWORD tid = GetCurrentThreadId();
    if (self == g_activeRealDev && g_releaseGuardTid.load(std::memory_order_acquire) != tid) {
        g_releaseGuardTid.store(tid, std::memory_order_release);
        // Probe exact public refcount safely (AddRef + origRelease restores it unchanged)
        self->AddRef();
        ULONG curRef = entry->origRelease(self);
        const int ourTexCnt = ChatOverlay::Instance().ActiveTextureCount();
        if (curRef <= static_cast<ULONG>(1 + ourTexCnt)) {
            // Free our overlay textures BEFORE origRelease so realDev cleanly drops to refcount 0!
            ChatOverlay::Instance().ReleaseD3DResourcesOnly();
        }
        ULONG r = entry->origRelease(self);
        if (r == 0) {
            ChatOverlay::Instance().OnLostDevice();
            g_activeRealDev = nullptr;
            g_deviceLost = false;
            g_deviceInitPending = false;
            DebugLog("Real IDirect3DDevice9=%p released cleanly (refcount=0)", self);
        }
        g_releaseGuardTid.store(0, std::memory_order_release);
        return r;
    }
    return entry->origRelease(self);
}

HRESULT STDMETHODCALLTYPE Hooked_TestCooperativeLevel(IDirect3DDevice9* self) {
    const auto* entry = self ? FindDevVtable(*reinterpret_cast<void***>(self)) : nullptr;
    if (!entry || !entry->origTestCoopLevel) return D3DERR_INVALIDCALL;

    HRESULT hr = entry->origTestCoopLevel(self);
    if (self == g_activeRealDev) {
        if (hr == D3DERR_DEVICELOST || hr == D3DERR_DEVICENOTRESET) {
            if (!g_deviceLost) {
                g_deviceLost = true;
                DebugLog("TestCooperativeLevel -> 0x%08lX; releasing overlay D3D resources", (unsigned long)hr);
                ChatOverlay::Instance().OnLostDevice();
            }
        } else if (hr == D3D_OK && g_deviceLost) {
            g_deviceLost = false;
        }
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE Hooked_Reset(IDirect3DDevice9* self, D3DPRESENT_PARAMETERS* pp) {
    const auto* entry = self ? FindDevVtable(*reinterpret_cast<void***>(self)) : nullptr;
    if (!entry || !entry->origReset) return D3DERR_INVALIDCALL;

    const bool isActive = (self == g_activeRealDev);
    if (isActive) {
        DebugLog("IDirect3DDevice9::Reset (windowed=%d)", pp ? (int)pp->Windowed : -1);
        g_deviceLost = true;
        ChatOverlay::Instance().OnLostDevice();
    }

    HRESULT hr = entry->origReset(self, pp);
    if (isActive && SUCCEEDED(hr)) {
        g_deviceLost = false;
        if (pp && pp->hDeviceWindow) g_targetWnd = pp->hDeviceWindow;
        if (pp) g_windowed = (pp->Windowed != FALSE);
        g_deviceInitPending = true;
        g_renderedThisFrame = false;
        // Real d3d9.dll can re-populate per-device vtable slots during Reset(); re-verify hooks.
        HookDeviceVtable(self);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE Hooked_EndScene(IDirect3DDevice9* self) {
    const auto* entry = self ? FindDevVtable(*reinterpret_cast<void***>(self)) : nullptr;
    if (!entry || !entry->origEndScene) return D3DERR_INVALIDCALL;

    if (g_cfg.enabled && self == g_activeRealDev && !g_deviceLost && !g_inOverlayRender) {
        if (!g_startupHooksDone) {
            g_startupHooksDone = true;
            DebugLog("First EndScene(): initializing UE2 hooks & WndProc (hwnd=%p windowed=%d)",
                     g_targetWnd, g_windowed ? 1 : 0);
            SetWinDrvImeShieldEnabled(g_cfg.enabled && g_cfg.autoDisableIme);
            InstallUe2Hooks(g_cfg.autoDisableIme);
            if (g_targetWnd) AttachWndProcOnce(g_targetWnd);
        } else if (!AreUe2HooksActive()) {
            InstallUe2Hooks(g_cfg.autoDisableIme);
        }

        if (g_deviceInitPending) {
            g_deviceInitPending = false;
            ChatOverlay::Instance().OnDeviceCreated(self, g_targetWnd, g_windowed);
        }

        if (!g_renderedThisFrame) {
            FlushPendingGameActions();

            if (ChatOverlay::Instance().NeedsRender()) {
                // Only draw overlay when RenderTarget 0 is the main backbuffer (skip Optiwand/helmet-cam RTT passes)
                IDirect3DSurface9* rt0 = nullptr;
                IDirect3DSurface9* bb0 = nullptr;
                bool isMainBackBuf = true;
                if (SUCCEEDED(self->GetRenderTarget(0, &rt0)) && rt0) {
                    if (SUCCEEDED(self->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb0)) && bb0) {
                        isMainBackBuf = (rt0 == bb0);
                        bb0->Release();
                    }
                    rt0->Release();
                }

                if (isMainBackBuf) {
                    g_renderedThisFrame = true;
                    g_inOverlayRender = true;
                    ChatOverlay::Instance().Render(self);
                    g_inOverlayRender = false;
                }
            }
        }
    }
    return entry->origEndScene(self);
}

HRESULT STDMETHODCALLTYPE Hooked_Present(IDirect3DDevice9* self, const RECT* src, const RECT* dst,
                                         HWND dstWnd, const RGNDATA* dirty) {
    const auto* entry = self ? FindDevVtable(*reinterpret_cast<void***>(self)) : nullptr;
    if (!entry || !entry->origPresent) return D3DERR_INVALIDCALL;

    if (self == g_activeRealDev) {
        g_renderedThisFrame = false;
    }

    // Pure passthrough Present(): zero BeginScene/EndScene, zero drawing, zero Win32 messages!
    HRESULT hr = entry->origPresent(self, src, dst, dstWnd, dirty);
    if (self == g_activeRealDev) {
        if (hr == D3DERR_DEVICELOST || hr == D3DERR_DEVICENOTRESET) {
            if (!g_deviceLost) {
                g_deviceLost = true;
                DebugLog("Present -> 0x%08lX; releasing overlay D3D resources", (unsigned long)hr);
                ChatOverlay::Instance().OnLostDevice();
            }
        } else if (SUCCEEDED(hr) && g_deviceLost) {
            g_deviceLost = false;
        }
    }
    return hr;
}

// ============================================================================
// Configuration & real dinput8.dll loading (always called outside DllMain)
// ============================================================================
void EnsureConfigLoaded() {
    WinLockGuard lk(g_initMutex);
    if (!g_configLoaded) {
        g_configLoaded = true;
        g_cfg = LoadPluginConfig();
        ChatOverlay::Instance().Initialize(g_cfg);
        DebugLog("Swat4CnChat v1.5.7 (Win7-Win11 zero-wrapper EndScene, lang=%s) initialized (enabled=%d, unified=%d, events=%d, suppress=%d, fade=%ds, bgA=%d, autoW=%d, autoDisableIme=%d, d3d9Hooked=%d)",
                 g_cfg.uiEnglish ? "en" : "zh",
                 g_cfg.enabled ? 1 : 0, g_cfg.unifiedChat ? 1 : 0, g_cfg.showGameEvents ? 1 : 0,
                 g_cfg.suppressVanillaChat ? 1 : 0, g_cfg.fadeSeconds, g_cfg.bgOpacity,
                 g_cfg.autoScaleWidth ? 1 : 0, g_cfg.autoDisableIme ? 1 : 0, g_d3d9Hooked.load() ? 1 : 0);
    }
}

void EnsureRealDInput8Loaded() {
    EnsureConfigLoaded();
    WinLockGuard lk(g_initMutex);
    if (g_realDInput8) return;

    wchar_t sysDir[MAX_PATH] = {};
    GetSystemDirectoryW(sysDir, MAX_PATH);
    std::wstring sysPath = std::wstring(sysDir) + L"\\dinput8.dll";
    g_realDInput8 = LoadLibraryW(sysPath.c_str());
    DebugLog("System dinput8.dll load (%ls) -> %p", sysPath.c_str(), g_realDInput8);
    if (!g_realDInput8) return;

    g_origDirectInput8Create = reinterpret_cast<FnDirectInput8Create>(ResolveRealModuleExport(g_realDInput8, "DirectInput8Create"));
    g_origDllCanUnloadNow = reinterpret_cast<FnDllCanUnloadNow>(ResolveRealModuleExport(g_realDInput8, "DllCanUnloadNow"));
    g_origDllGetClassObject = reinterpret_cast<FnDllGetClassObject>(ResolveRealModuleExport(g_realDInput8, "DllGetClassObject"));
    g_origDllRegisterServer = reinterpret_cast<FnDllRegisterServer>(ResolveRealModuleExport(g_realDInput8, "DllRegisterServer"));
    g_origDllUnregisterServer = reinterpret_cast<FnDllUnregisterServer>(ResolveRealModuleExport(g_realDInput8, "DllUnregisterServer"));
    g_origGetdfDIJoystick = reinterpret_cast<FnGetdfDIJoystick>(ResolveRealModuleExport(g_realDInput8, "GetdfDIJoystick"));
}

// ============================================================================
// Direct3DCreate9 Detour (patches slot[16] CreateDevice & returns REAL IDirect3D9!)
// ============================================================================
IDirect3D9* WINAPI Hooked_Direct3DCreate9(UINT sdkVersion) {
    EnsureConfigLoaded();
    if (!g_origDirect3DCreate9) return nullptr;
    IDirect3D9* realD3D = g_origDirect3DCreate9(sdkVersion);
    if (!realD3D) return nullptr;
    if (!g_cfg.enabled) return realD3D;

    // Only hook D3D9 instances created after D3DDrv.dll is loaded (skip unrelated OS DDRAW/WMI probes)
    HMODULE hD3DDrv = GetModuleHandleW(L"D3DDrv.dll");
    DebugLog("Direct3DCreate9(sdk=%u) -> realD3D=%p (D3DDrv=%p)", sdkVersion, realD3D, hD3DDrv);
    if (hD3DDrv) {
        HookD3D9Vtable(realD3D);
    }
    return realD3D;
}

// Loader-lock-safe 5-byte inline detour on d3d9.dll!Direct3DCreate9
bool TryInstallD3D9InlineHook(HMODULE hD3D9) {
    if (!hD3D9 || g_d3d9Hooked.load(std::memory_order_acquire)) return g_d3d9Hooked.load();

    void* proc = ResolveRealModuleExport(hD3D9, "Direct3DCreate9");
    if (!proc) return false;
    auto* target = static_cast<uint8_t*>(proc);

    // Follow incremental jump thunk if present
    for (int hop = 0; hop < 4 && target[0] == 0xE9; ++hop) {
        int32_t rel = 0;
        std::memcpy(&rel, target + 1, sizeof(rel));
        target = target + 5 + rel;
    }

    // Match verified safe x86 prologues with zero relative operands:
    size_t stealLen = 0;
    if (target[0] == 0x8B && target[1] == 0xFF && target[2] == 0x55 && target[3] == 0x8B && target[4] == 0xEC) {
        stealLen = 5;
    } else if (target[0] == 0x55 && target[1] == 0x8B && target[2] == 0xEC && target[3] == 0x6A) {
        stealLen = 5;
    } else if (target[0] == 0x55 && target[1] == 0x8B && target[2] == 0xEC && target[3] == 0x83 && target[4] == 0xEC) {
        stealLen = 6;
    } else if (target[0] == 0x55 && target[1] == 0x8B && target[2] == 0xEC && target[3] == 0x81 && target[4] == 0xEC) {
        stealLen = 9;
    } else if (target[0] == 0x55 && target[1] == 0x89 && target[2] == 0xE5 && target[3] == 0x83 && target[4] == 0xEC) {
        stealLen = 6;
    } else if (target[0] == 0x55 && target[1] == 0x89 && target[2] == 0xE5 &&
               ((target[3] == 0x53 && target[4] == 0x56) || (target[3] == 0x57 && target[4] == 0x56))) {
        stealLen = 5;
    }
    if (stealLen == 0) return false;

    auto* tramp = static_cast<uint8_t*>(VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!tramp) return false;

    std::memcpy(g_d3d9Detour.savedBytes, target, stealLen);
    std::memcpy(tramp, target, stealLen);
    tramp[stealLen] = 0xE9;
    int32_t backRel = static_cast<int32_t>((target + stealLen) - (tramp + stealLen + 5));
    std::memcpy(tramp + stealLen + 1, &backRel, sizeof(backRel));
    FlushInstructionCache(GetCurrentProcess(), tramp, stealLen + 5);

    DWORD oldProt = 0;
    if (!VirtualProtect(target, stealLen, PAGE_EXECUTE_READWRITE, &oldProt)) {
        VirtualFree(tramp, 0, MEM_RELEASE);
        return false;
    }

    g_origDirect3DCreate9 = reinterpret_cast<FnDirect3DCreate9>(tramp);
    target[0] = 0xE9;
    int32_t fwdRel = static_cast<int32_t>(reinterpret_cast<uint8_t*>(&Hooked_Direct3DCreate9) - (target + 5));
    std::memcpy(target + 1, &fwdRel, sizeof(fwdRel));
    for (size_t i = 5; i < stealLen; ++i) {
        target[i] = 0x90;
    }
    DWORD dummy = 0;
    VirtualProtect(target, stealLen, oldProt, &dummy);
    FlushInstructionCache(GetCurrentProcess(), target, stealLen);

    g_d3d9Detour.target = target;
    g_d3d9Detour.trampoline = tramp;
    g_d3d9Detour.patchLen = stealLen;
    g_d3d9Detour.active = true;
    g_d3d9Hooked.store(true, std::memory_order_release);
    return true;
}

// Fallback: patch D3DDrv.dll's IAT slot for d3d9.dll!Direct3DCreate9 if a third-party d3d9.dll
// (ReShade/DXVK/dgVoodoo) had a non-standard prologue.
bool TryHookD3DDrvIat(HMODULE hD3DDrv) {
    if (!hD3DDrv || g_d3d9Hooked.load(std::memory_order_acquire)) return g_d3d9Hooked.load();

    auto* base = reinterpret_cast<uint8_t*>(hD3DDrv);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_IMPORT) return false;

    const IMAGE_DATA_DIRECTORY& impDir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (impDir.VirtualAddress == 0) return false;

    const auto* desc = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + impDir.VirtualAddress);
    for (; desc->Name != 0; ++desc) {
        const char* dllName = reinterpret_cast<const char*>(base + desc->Name);
        if (!AsciiEqualsI(dllName, "d3d9.dll")) continue;

        const auto* origThunk = reinterpret_cast<const IMAGE_THUNK_DATA32*>(
            base + (desc->OriginalFirstThunk ? desc->OriginalFirstThunk : desc->FirstThunk));
        auto* iatThunk = reinterpret_cast<IMAGE_THUNK_DATA32*>(base + desc->FirstThunk);

        for (; origThunk->u1.AddressOfData != 0; ++origThunk, ++iatThunk) {
            if (IMAGE_SNAP_BY_ORDINAL32(origThunk->u1.Ordinal)) continue;
            const auto* ibn = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + origThunk->u1.AddressOfData);
            if (std::strcmp(reinterpret_cast<const char*>(ibn->Name), "Direct3DCreate9") == 0) {
                void** slot = reinterpret_cast<void**>(&iatThunk->u1.Function);
                DWORD oldProt = 0;
                if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &oldProt)) return false;
                g_origDirect3DCreate9 = reinterpret_cast<FnDirect3DCreate9>(*slot);
                *slot = reinterpret_cast<void*>(&Hooked_Direct3DCreate9);
                DWORD dummy = 0;
                VirtualProtect(slot, sizeof(void*), oldProt, &dummy);
                g_patchedIatSlot = slot;
                g_d3d9Hooked.store(true, std::memory_order_release);
                return true;
            }
        }
    }
    return false;
}

void RemoveD3D9Hook() {
    UnhookAllVtables();
    if (g_d3d9Detour.active && g_d3d9Detour.target) {
        DWORD oldProt = 0;
        if (VirtualProtect(g_d3d9Detour.target, g_d3d9Detour.patchLen, PAGE_EXECUTE_READWRITE, &oldProt)) {
            std::memcpy(g_d3d9Detour.target, g_d3d9Detour.savedBytes, g_d3d9Detour.patchLen);
            DWORD dummy = 0;
            VirtualProtect(g_d3d9Detour.target, g_d3d9Detour.patchLen, oldProt, &dummy);
            FlushInstructionCache(GetCurrentProcess(), g_d3d9Detour.target, g_d3d9Detour.patchLen);
        }
        if (g_d3d9Detour.trampoline) {
            VirtualFree(g_d3d9Detour.trampoline, 0, MEM_RELEASE);
            g_d3d9Detour.trampoline = nullptr;
        }
        g_d3d9Detour.active = false;
    }
    if (g_patchedIatSlot && g_origDirect3DCreate9) {
        DWORD oldProt = 0;
        if (VirtualProtect(g_patchedIatSlot, sizeof(void*), PAGE_READWRITE, &oldProt)) {
            *g_patchedIatSlot = reinterpret_cast<void*>(g_origDirect3DCreate9);
            DWORD dummy = 0;
            VirtualProtect(g_patchedIatSlot, sizeof(void*), oldProt, &dummy);
        }
        g_patchedIatSlot = nullptr;
    }
    g_d3d9Hooked.store(false, std::memory_order_release);
}

VOID CALLBACK LdrDllNotificationCallback(ULONG reason, const MyLdrDllNotificationData* data, PVOID /*ctx*/) {
    if (reason != 1 /* LDR_DLL_NOTIFICATION_REASON_LOADED */ || !data) return;
    if (g_d3d9Hooked.load(std::memory_order_acquire)) return;

    if (UnicodeStringEqualsI(data->Loaded.BaseDllName, L"d3d9.dll")) {
        TryInstallD3D9InlineHook(reinterpret_cast<HMODULE>(data->Loaded.DllBase));
    } else if (UnicodeStringEqualsI(data->Loaded.BaseDllName, L"D3DDrv.dll")) {
        HMODULE hD3D9 = GetModuleHandleW(L"d3d9.dll");
        if (hD3D9 && TryInstallD3D9InlineHook(hD3D9)) return;
        TryHookD3DDrvIat(reinterpret_cast<HMODULE>(data->Loaded.DllBase));
    }
}

void RegisterDllLoadHook() {
    HMODULE hNtdll = GetModuleHandleW(L"ntdll.dll");
    if (!hNtdll) return;
    auto fnReg = reinterpret_cast<FnLdrRegisterDllNotification>(GetProcAddress(hNtdll, "LdrRegisterDllNotification"));
    if (fnReg) {
        fnReg(0, &LdrDllNotificationCallback, nullptr, &g_ldrCookie);
    }
}

void UnregisterDllLoadHook() {
    if (!g_ldrCookie) return;
    HMODULE hNtdll = GetModuleHandleW(L"ntdll.dll");
    if (hNtdll) {
        auto fnUnreg = reinterpret_cast<FnLdrUnregisterDllNotification>(GetProcAddress(hNtdll, "LdrUnregisterDllNotification"));
        if (fnUnreg) fnUnreg(g_ldrCookie);
    }
    g_ldrCookie = nullptr;
}

} // namespace

// ============================================================================
// Exported dinput8.dll passthrough entry points (all 6 original ordinals)
// ============================================================================
extern "C" {

HRESULT WINAPI Proxy_DirectInput8Create(HINSTANCE hinst, DWORD dwVersion, REFIID riidltf, LPVOID* ppvOut, LPUNKNOWN punkOuter) {
    EnsureRealDInput8Loaded();
    if (!g_origDirectInput8Create) return E_FAIL;
    return g_origDirectInput8Create(hinst, dwVersion, riidltf, ppvOut, punkOuter);
}

HRESULT WINAPI Proxy_DllCanUnloadNow() {
    EnsureRealDInput8Loaded();
    return g_origDllCanUnloadNow ? g_origDllCanUnloadNow() : S_FALSE;
}

HRESULT WINAPI Proxy_DllGetClassObject(REFCLSID rclsid, REFIID riid, LPVOID* ppv) {
    EnsureRealDInput8Loaded();
    return g_origDllGetClassObject ? g_origDllGetClassObject(rclsid, riid, ppv) : CLASS_E_CLASSNOTAVAILABLE;
}

HRESULT WINAPI Proxy_DllRegisterServer() {
    EnsureRealDInput8Loaded();
    return g_origDllRegisterServer ? g_origDllRegisterServer() : E_FAIL;
}

HRESULT WINAPI Proxy_DllUnregisterServer() {
    EnsureRealDInput8Loaded();
    return g_origDllUnregisterServer ? g_origDllUnregisterServer() : E_FAIL;
}

const void* WINAPI Proxy_GetdfDIJoystick() {
    EnsureRealDInput8Loaded();
    return g_origGetdfDIJoystick ? g_origGetdfDIJoystick() : nullptr;
}

} // extern "C"

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpvReserved) {
    if (fdwReason == DLL_PROCESS_ATTACH) {
        g_selfModule = hinstDLL;
        DisableThreadLibraryCalls(hinstDLL);
        // Hook already-loaded SysWOW64\d3d9.dll immediately (Win10/11 DDRAW pre-loads it before WinDrv/D3DDrv!)
        HMODULE hD3D9 = GetModuleHandleW(L"d3d9.dll");
        if (!TryInstallD3D9InlineHook(hD3D9)) {
            // If D3DDrv.dll is already loaded (e.g. custom ReShade/DXVK prologue), try IAT hook right away.
            HMODULE hD3DDrv = GetModuleHandleW(L"D3DDrv.dll");
            if (!TryHookD3DDrvIat(hD3DDrv)) {
                // If d3d9.dll isn't loaded yet (e.g. Win7/8/Wine), register an ntdll DLL load notification
                // so we catch d3d9.dll / D3DDrv.dll the instant it loads.
                RegisterDllLoadHook();
            }
        }
    } else if (fdwReason == DLL_PROCESS_DETACH) {
        UnregisterDllLoadHook();
        // Only tear down COM/GDI/IMM resources on explicit FreeLibrary (lpvReserved == nullptr).
        // During ExitProcess (lpvReserved != nullptr), d3d9.dll/imm32.dll may already be detached.
        if (lpvReserved == nullptr) {
            DetachWndProcOnUnload();
            UninstallUe2Hooks();
            RemoveD3D9Hook();
            ChatOverlay::Instance().Shutdown();
        }
    }
    return TRUE;
}
