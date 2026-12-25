#include "ue2_hook.h"
#include "chat_overlay.h"
#include "codec.h"
#include "config.h"
#include "win_lock.h"

#include <atomic>
#include <cstring>
#include <deque>
#include <imm.h>

namespace swat4chat {

// Minimal UE2 binary-compatible structs verified against SWAT4 1.1, SWAT4X, SEF, FR, FRTE Core.dll / Engine.dll
struct UObject;
struct UFunction;
struct FOutputDevice;
struct UViewport;

struct FName {
    int32_t Index;
};

struct FString {
    wchar_t* Data;
    int32_t ArrayNum;
    int32_t ArrayMax;
};

struct FFrame {
    void* Vftable;      // +0x00 (inherits FOutputDevice)
    UFunction* Node;    // +0x04
    UObject* Object;    // +0x08
    uint8_t* Code;      // +0x0C
    uint8_t* Locals;    // +0x10
};

// Exported Core.dll / Engine.dll function typedefs (32-bit x86 MSVC __thiscall ABI)
using FnGetName = const wchar_t* (__attribute__((thiscall)) *)(const UObject* self);
using FnFNameStar = const wchar_t* (__attribute__((thiscall)) *)(const FName* self);
using FnFNameCtor = void (__attribute__((thiscall)) *)(FName* self, const wchar_t* name, int32_t findType);
using FnFindFunction = UFunction* (__attribute__((thiscall)) *)(UObject* self, FName name, int32_t global);
using FnProcessEvent = void (__attribute__((thiscall)) *)(UObject* self, UFunction* fn, void* parms, void* result);
using FnProcessInternal = void (__attribute__((thiscall)) *)(UObject* self, FFrame* stack, void* result);
using FnViewportExec = int32_t (__attribute__((thiscall)) *)(UViewport* self, const wchar_t* cmd, FOutputDevice* ar);
using FnFStringCtorW = void (__attribute__((thiscall)) *)(FString* self, const wchar_t* src);
using FnFStringDtor = void (__attribute__((thiscall)) *)(FString* self);

struct DetourPatch {
    uint8_t* target = nullptr;
    uint8_t* trampoline = nullptr;
    uint8_t savedBytes[16] = {};
    size_t patchLen = 0;
    bool active = false;
};

static FnGetName g_fnGetName = nullptr;
static FnFNameStar g_fnFNameStar = nullptr;
static FnFNameCtor g_fnFNameCtor = nullptr;
static FnFindFunction g_fnFindFunction = nullptr;
static FnProcessEvent g_fnProcessEvent = nullptr;
static FnFStringCtorW g_fnFStringCtorW = nullptr;
static FnFStringDtor g_fnFStringDtor = nullptr;
static FOutputDevice** g_pGNull = nullptr;

static DetourPatch g_patchProcessInternal;
static DetourPatch g_patchViewportExec;
static FnProcessInternal g_origProcessInternal = nullptr;
static FnViewportExec g_origViewportExec = nullptr;

static std::atomic<bool> g_hooksInstalled{false};
static std::atomic<bool> g_hooksAttempted{false};
static std::atomic<bool> g_inSelfClose{false};
static std::atomic<bool> g_winDrvImeShield{false};

// ============================================================================
// WinDrv.dll IMM32.dll IAT Shield
// When AutoDisableIme=1 detaches HWND's HIMC via ImmAssociateContextEx(0),
// SWAT4's WinDrv.dll sees ImmGetContext()==NULL and spams "Creating IME context."
// + ImmCreateContext() thousands of times, leaking HIMC/TSF handles and stalling typing.
// Shielding WinDrv.dll's 6 IMM32 IAT slots stops the fight completely (0 leaks, 0 stalls)
// while our own ChatOverlay calls real IMM32.dll directly.
// ============================================================================
static const HIMC kWinDrvSentinelHimc = reinterpret_cast<HIMC>(static_cast<uintptr_t>(0x53574154u));

using FnImmGetContext = HIMC (WINAPI*)(HWND);
using FnImmReleaseContext = BOOL (WINAPI*)(HWND, HIMC);
using FnImmCreateContext = HIMC (WINAPI*)();
using FnImmAssociateContext = HIMC (WINAPI*)(HWND, HIMC);
using FnImmDestroyContext = BOOL (WINAPI*)(HIMC);
using FnImmGetCompositionStringW = LONG (WINAPI*)(HIMC, DWORD, LPVOID, DWORD);

struct IatSlotPatch {
    void** slot = nullptr;
    void* original = nullptr;
};

static IatSlotPatch g_winDrvImmSlots[6];
static int g_winDrvImmSlotCount = 0;
static FnImmGetContext g_origWinDrvImmGetContext = nullptr;
static FnImmReleaseContext g_origWinDrvImmReleaseContext = nullptr;
static FnImmCreateContext g_origWinDrvImmCreateContext = nullptr;
static FnImmAssociateContext g_origWinDrvImmAssociateContext = nullptr;
static FnImmDestroyContext g_origWinDrvImmDestroyContext = nullptr;
static FnImmGetCompositionStringW g_origWinDrvImmGetCompStrW = nullptr;

static HIMC WINAPI Hooked_WinDrv_ImmGetContext(HWND hwnd) {
    if (g_winDrvImeShield.load(std::memory_order_acquire)) {
        return kWinDrvSentinelHimc;
    }
    return g_origWinDrvImmGetContext ? g_origWinDrvImmGetContext(hwnd) : nullptr;
}

static BOOL WINAPI Hooked_WinDrv_ImmReleaseContext(HWND hwnd, HIMC himc) {
    if (himc == kWinDrvSentinelHimc) return TRUE;
    return g_origWinDrvImmReleaseContext ? g_origWinDrvImmReleaseContext(hwnd, himc) : TRUE;
}

static HIMC WINAPI Hooked_WinDrv_ImmCreateContext() {
    if (g_winDrvImeShield.load(std::memory_order_acquire)) {
        return kWinDrvSentinelHimc;
    }
    return g_origWinDrvImmCreateContext ? g_origWinDrvImmCreateContext() : nullptr;
}

static HIMC WINAPI Hooked_WinDrv_ImmAssociateContext(HWND hwnd, HIMC himc) {
    if (g_winDrvImeShield.load(std::memory_order_acquire)) {
        return kWinDrvSentinelHimc;
    }
    if (himc == kWinDrvSentinelHimc) return nullptr;
    return g_origWinDrvImmAssociateContext ? g_origWinDrvImmAssociateContext(hwnd, himc) : nullptr;
}

static BOOL WINAPI Hooked_WinDrv_ImmDestroyContext(HIMC himc) {
    if (himc == kWinDrvSentinelHimc) return TRUE;
    return g_origWinDrvImmDestroyContext ? g_origWinDrvImmDestroyContext(himc) : TRUE;
}

static LONG WINAPI Hooked_WinDrv_ImmGetCompositionStringW(HIMC himc, DWORD dwIndex, LPVOID lpBuf, DWORD dwBufLen) {
    if (himc == kWinDrvSentinelHimc) return 0;
    return g_origWinDrvImmGetCompStrW ? g_origWinDrvImmGetCompStrW(himc, dwIndex, lpBuf, dwBufLen) : 0;
}

static bool AsciiEqualsI_Local(const char* a, const char* b) {
    if (!a || !b) return false;
    while (*a && *b) {
        char ca = (*a >= 'A' && *a <= 'Z') ? (char)(*a + ('a' - 'A')) : *a;
        char cb = (*b >= 'A' && *b <= 'Z') ? (char)(*b + ('a' - 'A')) : *b;
        if (ca != cb) return false;
        ++a; ++b;
    }
    return *a == '\0' && *b == '\0';
}

static void PatchOneWinDrvIatSlot(void** slot, void* hookFn, void** outOrig) {
    if (!slot || !hookFn || g_winDrvImmSlotCount >= 6) return;
    DWORD oldProt = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &oldProt)) return;
    void* orig = *slot;
    *outOrig = orig;
    *slot = hookFn;
    DWORD dummy = 0;
    VirtualProtect(slot, sizeof(void*), oldProt, &dummy);
    g_winDrvImmSlots[g_winDrvImmSlotCount++] = { slot, orig };
}

static void InstallWinDrvImmIatShield() {
    if (g_winDrvImmSlotCount > 0) return;
    HMODULE hWinDrv = GetModuleHandleW(L"WinDrv.dll");
    if (!hWinDrv) return;

    auto* base = reinterpret_cast<uint8_t*>(hWinDrv);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_IMPORT) return;

    const IMAGE_DATA_DIRECTORY& impDir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (impDir.VirtualAddress == 0) return;

    const auto* desc = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + impDir.VirtualAddress);
    for (; desc->Name != 0; ++desc) {
        const char* dllName = reinterpret_cast<const char*>(base + desc->Name);
        if (!AsciiEqualsI_Local(dllName, "imm32.dll")) continue;

        const auto* origThunk = reinterpret_cast<const IMAGE_THUNK_DATA32*>(
            base + (desc->OriginalFirstThunk ? desc->OriginalFirstThunk : desc->FirstThunk));
        auto* iatThunk = reinterpret_cast<IMAGE_THUNK_DATA32*>(base + desc->FirstThunk);

        for (; origThunk->u1.AddressOfData != 0; ++origThunk, ++iatThunk) {
            if (IMAGE_SNAP_BY_ORDINAL32(origThunk->u1.Ordinal)) continue;
            const auto* ibn = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + origThunk->u1.AddressOfData);
            const char* fn = reinterpret_cast<const char*>(ibn->Name);
            void** slot = reinterpret_cast<void**>(&iatThunk->u1.Function);

            if (std::strcmp(fn, "ImmGetContext") == 0) {
                PatchOneWinDrvIatSlot(slot, reinterpret_cast<void*>(&Hooked_WinDrv_ImmGetContext), reinterpret_cast<void**>(&g_origWinDrvImmGetContext));
            } else if (std::strcmp(fn, "ImmReleaseContext") == 0) {
                PatchOneWinDrvIatSlot(slot, reinterpret_cast<void*>(&Hooked_WinDrv_ImmReleaseContext), reinterpret_cast<void**>(&g_origWinDrvImmReleaseContext));
            } else if (std::strcmp(fn, "ImmCreateContext") == 0) {
                PatchOneWinDrvIatSlot(slot, reinterpret_cast<void*>(&Hooked_WinDrv_ImmCreateContext), reinterpret_cast<void**>(&g_origWinDrvImmCreateContext));
            } else if (std::strcmp(fn, "ImmAssociateContext") == 0) {
                PatchOneWinDrvIatSlot(slot, reinterpret_cast<void*>(&Hooked_WinDrv_ImmAssociateContext), reinterpret_cast<void**>(&g_origWinDrvImmAssociateContext));
            } else if (std::strcmp(fn, "ImmDestroyContext") == 0) {
                PatchOneWinDrvIatSlot(slot, reinterpret_cast<void*>(&Hooked_WinDrv_ImmDestroyContext), reinterpret_cast<void**>(&g_origWinDrvImmDestroyContext));
            } else if (std::strcmp(fn, "ImmGetCompositionStringW") == 0) {
                PatchOneWinDrvIatSlot(slot, reinterpret_cast<void*>(&Hooked_WinDrv_ImmGetCompositionStringW), reinterpret_cast<void**>(&g_origWinDrvImmGetCompStrW));
            }
        }
    }
    DebugLog("Installed WinDrv.dll IMM32 IAT shield (%d slots patched)", g_winDrvImmSlotCount);
}

static void UninstallWinDrvImmIatShield() {
    g_winDrvImeShield.store(false, std::memory_order_release);
    for (int i = 0; i < g_winDrvImmSlotCount; ++i) {
        if (g_winDrvImmSlots[i].slot && g_winDrvImmSlots[i].original) {
            DWORD oldProt = 0;
            if (VirtualProtect(g_winDrvImmSlots[i].slot, sizeof(void*), PAGE_READWRITE, &oldProt)) {
                *g_winDrvImmSlots[i].slot = g_winDrvImmSlots[i].original;
                DWORD dummy = 0;
                VirtualProtect(g_winDrvImmSlots[i].slot, sizeof(void*), oldProt, &dummy);
            }
        }
    }
    g_winDrvImmSlotCount = 0;
}

void SetWinDrvImeShieldEnabled(bool enabled) {
    g_winDrvImeShield.store(enabled, std::memory_order_release);
}

// Captured live UE2 pointers (accessed on game thread)
static UViewport* g_viewport = nullptr;
static UObject* g_guiController = nullptr;
static UObject* g_activeChatPanel = nullptr;
static int g_sendChatDepth = 0;
static bool g_capturedInCurrentSend = false;

struct PendingSendItem {
    std::wstring wireText;
    bool isGlobal = true;
};

static WinLock g_queueMutex;
static std::deque<PendingSendItem> g_sendQueue;
static bool g_pendingCloseVanilla = false;
static uint32_t g_tagCounter = 0;
static uint64_t g_lastChunkSentMs = 0;

// Follow MSVC incremental-link thunk (E9 rel32) if present.
static uint8_t* ResolveJumpThunk(void* proc) {
    if (!proc) return nullptr;
    uint8_t* p = static_cast<uint8_t*>(proc);
    for (int hops = 0; hops < 4; ++hops) {
        if (p[0] == 0xE9) {
            int32_t rel = 0;
            std::memcpy(&rel, p + 1, sizeof(rel));
            p = p + 5 + rel;
        } else {
            break;
        }
    }
    return p;
}

static bool InstallDetour(DetourPatch& patch, uint8_t* target, size_t stealLen, void* detourFn) {
    if (!target || stealLen < 5 || stealLen > 12 || !detourFn) return false;
    uint8_t* tramp = static_cast<uint8_t*>(VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!tramp) return false;

    std::memcpy(patch.savedBytes, target, stealLen);
    std::memcpy(tramp, target, stealLen);
    // Append JMP back to target + stealLen
    tramp[stealLen] = 0xE9;
    int32_t backRel = (int32_t)((target + stealLen) - (tramp + stealLen + 5));
    std::memcpy(tramp + stealLen + 1, &backRel, sizeof(backRel));
    FlushInstructionCache(GetCurrentProcess(), tramp, stealLen + 5);

    DWORD oldProt = 0;
    if (!VirtualProtect(target, stealLen, PAGE_EXECUTE_READWRITE, &oldProt)) {
        VirtualFree(tramp, 0, MEM_RELEASE);
        return false;
    }
    target[0] = 0xE9;
    int32_t fwdRel = (int32_t)(static_cast<uint8_t*>(detourFn) - (target + 5));
    std::memcpy(target + 1, &fwdRel, sizeof(fwdRel));
    for (size_t i = 5; i < stealLen; ++i) {
        target[i] = 0x90; // NOP
    }
    DWORD dummy = 0;
    VirtualProtect(target, stealLen, oldProt, &dummy);
    FlushInstructionCache(GetCurrentProcess(), target, stealLen);

    patch.target = target;
    patch.trampoline = tramp;
    patch.patchLen = stealLen;
    patch.active = true;
    return true;
}

static void RemoveDetour(DetourPatch& patch) {
    if (!patch.active || !patch.target) return;
    DWORD oldProt = 0;
    if (VirtualProtect(patch.target, patch.patchLen, PAGE_EXECUTE_READWRITE, &oldProt)) {
        std::memcpy(patch.target, patch.savedBytes, patch.patchLen);
        DWORD dummy = 0;
        VirtualProtect(patch.target, patch.patchLen, oldProt, &dummy);
        FlushInstructionCache(GetCurrentProcess(), patch.target, patch.patchLen);
    }
    if (patch.trampoline) {
        VirtualFree(patch.trampoline, 0, MEM_RELEASE);
        patch.trampoline = nullptr;
    }
    patch.active = false;
}

static bool ReadSafeFString(const FString* fs, std::wstring& out) {
    out.clear();
    if (!fs) return false;
    if (!fs->Data || fs->ArrayNum <= 0) return true;
    if (reinterpret_cast<uintptr_t>(fs->Data) < 0x10000u) return false;
    if (fs->ArrayNum > 4096 || fs->ArrayMax < fs->ArrayNum) return false;
    int32_t len = fs->ArrayNum;
    if (len > 0 && fs->Data[len - 1] == L'\0') --len;
    if (len > 0) out.assign(fs->Data, (size_t)len);
    return true;
}

// __fastcall with dummy EDX matches 32-bit x86 MSVC __thiscall (ECX=this, stack args RTL, callee cleans stack)
static void __fastcall Hooked_ProcessInternal(UObject* self, void* /*edx*/, FFrame* stack, void* result) {
    if (self && stack && reinterpret_cast<uintptr_t>(stack->Node) >= 0x10000u && g_fnGetName) {
        const wchar_t* fnName = g_fnGetName(reinterpret_cast<const UObject*>(stack->Node));
        if (fnName) {
            const wchar_t c0 = fnName[0];
            if (c0 == L'O') {
                if (wcscmp(fnName, L"OnMessageRecieved") == 0) {
                    // SwatGUIController::OnMessageRecieved(String Msg, Name Type)
                    if (stack->Locals && g_fnFNameStar) {
                        g_guiController = self;
                        const FString* pMsg = reinterpret_cast<const FString*>(stack->Locals + 0x00);
                        const FName* pType = reinterpret_cast<const FName*>(stack->Locals + 0x0C);
                        std::wstring msgText;
                        if (ReadSafeFString(pMsg, msgText)) {
                            const wchar_t* typeName = g_fnFNameStar(pType);
                            if (typeName && typeName[0]) {
                                bool suppress = ChatOverlay::Instance().OnIncomingGameMessage(typeName, msgText);
                                if (suppress) {
                                    DebugLog("OnMessageRecieved handled & suppressed (type=%ls, len=%u)", typeName, (unsigned)msgText.size());
                                    if (result) {
                                        *reinterpret_cast<uint32_t*>(result) = 1;
                                    }
                                    return;
                                }
                            }
                        }
                    }
                } else if (wcscmp(fnName, L"OpenChatEntry") == 0) {
                    // SwatChatPanel::OpenChatEntry(bool bSendGlobal)
                    bool isGlobal = true;
                    if (stack->Locals) {
                        isGlobal = ((*reinterpret_cast<const uint32_t*>(stack->Locals)) & 1u) != 0;
                    }
                    g_origProcessInternal(self, stack, result);
                    g_activeChatPanel = self;
                    DebugLog("OpenChatEntry intercepted: panel=%p global=%d", self, isGlobal ? 1 : 0);
                    ChatOverlay::Instance().OpenInput(isGlobal);
                    return;
                }
            } else if (c0 == L'S') {
                if (wcscmp(fnName, L"SendMessageToChat") == 0) {
                    // SwatGUIController::SendMessageToChat loops over multiple SwatChatPanel instances;
                    // track nesting so we capture each broadcast exactly once in our overlay.
                    ++g_sendChatDepth;
                    bool prevCaptured = g_capturedInCurrentSend;
                    if (g_sendChatDepth == 1) {
                        g_capturedInCurrentSend = false;
                    }
                    g_origProcessInternal(self, stack, result);
                    --g_sendChatDepth;
                    g_capturedInCurrentSend = (g_sendChatDepth == 0) ? false : prevCaptured;
                    return;
                }
            } else if (c0 == L'A') {
                if (wcscmp(fnName, L"AddChat") == 0 && stack->Locals) {
                    // SwatChatPanel::AddChat(String NewText, optional bool newIsChat)
                    const FString* pNewText = reinterpret_cast<const FString*>(stack->Locals + 0x00);
                    const bool newIsChat = ((*reinterpret_cast<const uint32_t*>(stack->Locals + 0x0C)) & 1u) != 0;
                    std::wstring rawText;
                    if (ReadSafeFString(pNewText, rawText) && !rawText.empty()) {
                        const bool alreadyCaptured = (g_sendChatDepth > 0 && g_capturedInCurrentSend);
                        bool suppress = ChatOverlay::Instance().OnGameAddChat(rawText, newIsChat, alreadyCaptured);
                        if (g_sendChatDepth > 0) {
                            g_capturedInCurrentSend = true;
                        }
                        if (suppress) {
                            return;
                        }
                    }
                }
            } else if (c0 == L'C') {
                if (wcscmp(fnName, L"CloseChatEntry") == 0) {
                    if (self == g_activeChatPanel) {
                        g_activeChatPanel = nullptr;
                        if (!g_inSelfClose.load(std::memory_order_acquire)) {
                            ChatOverlay::Instance().CloseInputFromGame();
                        }
                    }
                }
            } else if (c0 == L'H') {
                if (wcscmp(fnName, L"Hide") == 0 && self == g_activeChatPanel) {
                    g_activeChatPanel = nullptr;
                    if (!g_inSelfClose.load(std::memory_order_acquire)) {
                        ChatOverlay::Instance().CloseInputFromGame();
                    }
                }
            }
        }
    }
    g_origProcessInternal(self, stack, result);
}

static int32_t __fastcall Hooked_ViewportExec(UViewport* self, void* /*edx*/, const wchar_t* cmd, FOutputDevice* ar) {
    if (self) {
        g_viewport = self;
    }
    return g_origViewportExec(self, cmd, ar);
}

bool InstallUe2Hooks(bool installWinDrvImeShield) {
    if (g_hooksInstalled.load(std::memory_order_acquire)) return true;
    if (g_hooksAttempted.exchange(true)) return false;

    HMODULE hCore = GetModuleHandleW(L"Core.dll");
    HMODULE hEngine = GetModuleHandleW(L"Engine.dll");
    if (!hCore || !hEngine) {
        DebugLog("Core.dll (%p) or Engine.dll (%p) not loaded yet; will retry", hCore, hEngine);
        g_hooksAttempted.store(false);
        return false;
    }

    g_fnGetName = reinterpret_cast<FnGetName>(GetProcAddress(hCore, "?GetName@UObject@@QBEPBGXZ"));
    g_fnFNameStar = reinterpret_cast<FnFNameStar>(GetProcAddress(hCore, "??DFName@@QBEPBGXZ"));
    g_fnFNameCtor = reinterpret_cast<FnFNameCtor>(GetProcAddress(hCore, "??0FName@@QAE@PBGW4EFindName@@@Z"));
    g_fnFindFunction = reinterpret_cast<FnFindFunction>(GetProcAddress(hCore, "?FindFunction@UObject@@QAEPAVUFunction@@VFName@@H@Z"));
    g_fnProcessEvent = reinterpret_cast<FnProcessEvent>(GetProcAddress(hCore, "?ProcessEvent@UObject@@UAEXPAVUFunction@@PAX1@Z"));
    g_fnFStringCtorW = reinterpret_cast<FnFStringCtorW>(GetProcAddress(hCore, "??0FString@@QAE@PBG@Z"));
    g_fnFStringDtor = reinterpret_cast<FnFStringDtor>(GetProcAddress(hCore, "??1FString@@QAE@XZ"));
    g_pGNull = reinterpret_cast<FOutputDevice**>(GetProcAddress(hCore, "?GNull@@3PAVFOutputDevice@@A"));

    void* procPI = reinterpret_cast<void*>(GetProcAddress(hCore, "?ProcessInternal@UObject@@QAEXAAUFFrame@@QAX@Z"));
    void* procVE = reinterpret_cast<void*>(GetProcAddress(hEngine, "?Exec@UViewport@@UAEHPBGAAVFOutputDevice@@@Z"));

    if (!g_fnGetName || !g_fnFNameStar || !procPI || !procVE) {
        DebugLog("Missing required Core/Engine exports: GetName=%p FName*=%p PI=%p VE=%p",
                 g_fnGetName, g_fnFNameStar, procPI, procVE);
        return false;
    }

    uint8_t* realPI = ResolveJumpThunk(procPI);
    uint8_t* realVE = ResolveJumpThunk(procVE);

    // Validate exact verified prologues before patching memory!
    // ProcessInternal: 81 EC 08 04 00 00 (sub esp, 0x408 — 6 bytes)
    size_t piLen = 0;
    if (realPI[0] == 0x81 && realPI[1] == 0xEC) {
        piLen = 6;
    } else if (realPI[0] == 0x55 && realPI[1] == 0x8B && realPI[2] == 0xEC && realPI[3] == 0x6A) {
        piLen = 5;
    }

    // UViewport::Exec: 55 8B EC 6A FF (push ebp; mov ebp,esp; push -1 — 5 bytes)
    size_t veLen = 0;
    if (realVE[0] == 0x55 && realVE[1] == 0x8B && realVE[2] == 0xEC && realVE[3] == 0x6A) {
        veLen = 5;
    }

    if (piLen == 0 || veLen == 0) {
        DebugLog("Unexpected prologue bytes: PI=%02X %02X %02X %02X, VE=%02X %02X %02X %02X",
                 realPI[0], realPI[1], realPI[2], realPI[3],
                 realVE[0], realVE[1], realVE[2], realVE[3]);
        return false;
    }

    if (!InstallDetour(g_patchProcessInternal, realPI, piLen, reinterpret_cast<void*>(&Hooked_ProcessInternal))) {
        DebugLog("Failed to detour ProcessInternal");
        return false;
    }
    g_origProcessInternal = reinterpret_cast<FnProcessInternal>(g_patchProcessInternal.trampoline);

    if (!InstallDetour(g_patchViewportExec, realVE, veLen, reinterpret_cast<void*>(&Hooked_ViewportExec))) {
        DebugLog("Failed to detour UViewport::Exec");
        RemoveDetour(g_patchProcessInternal);
        return false;
    }
    g_origViewportExec = reinterpret_cast<FnViewportExec>(g_patchViewportExec.trampoline);

    g_tagCounter = (uint32_t)(GetTickCount() & 0xFFFFu);
    if (installWinDrvImeShield) {
        InstallWinDrvImmIatShield();
    }
    g_hooksInstalled.store(true, std::memory_order_release);
    DebugLog("UE2 hooks installed cleanly! PI=%p (len=%u), VE=%p (len=%u)", realPI, (unsigned)piLen, realVE, (unsigned)veLen);
    return true;
}

void UninstallUe2Hooks() {
    if (!g_hooksInstalled.exchange(false)) return;
    UninstallWinDrvImmIatShield();
    RemoveDetour(g_patchViewportExec);
    RemoveDetour(g_patchProcessInternal);
    g_origViewportExec = nullptr;
    g_origProcessInternal = nullptr;
    g_viewport = nullptr;
    g_guiController = nullptr;
    g_activeChatPanel = nullptr;
}

bool AreUe2HooksActive() {
    return g_hooksInstalled.load(std::memory_order_acquire);
}

void QueueOutgoingChat(const std::wstring& userText, bool isGlobal) {
    WinLockGuard lk(g_queueMutex);
    auto chunks = EncodeOutgoingChat(userText, g_tagCounter);
    for (const auto& c : chunks) {
        if (!c.empty()) {
            g_sendQueue.push_back({ c, isGlobal });
        }
    }
}

void RequestCloseVanillaChatEntry() {
    WinLockGuard lk(g_queueMutex);
    g_pendingCloseVanilla = true;
}

static void CallAddChatMessageFallback(const std::wstring& msg, bool isGlobal) {
    if (!g_guiController || !g_fnFNameCtor || !g_fnFindFunction || !g_fnProcessEvent ||
        !g_fnFStringCtorW || !g_fnFStringDtor) {
        return;
    }
    FName fnName{0};
    g_fnFNameCtor(&fnName, L"AddChatMessage", 0 /* FNAME_Find */);
    if (fnName.Index == 0) return;
    UFunction* fn = g_fnFindFunction(g_guiController, fnName, 0);
    if (!fn) return;

    struct AddChatMessageParms {
        FString Msg;
        uint32_t bIsGlobal;
    };
    AddChatMessageParms parms{};
    g_fnFStringCtorW(&parms.Msg, msg.c_str());
    parms.bIsGlobal = isGlobal ? 1u : 0u;
    g_fnProcessEvent(g_guiController, fn, &parms, nullptr);
    g_fnFStringDtor(&parms.Msg);
}

void FlushPendingGameActions() {
    if (!g_hooksInstalled.load(std::memory_order_acquire)) return;

    bool doClose = false;
    PendingSendItem item;
    bool hasSend = false;
    const uint64_t nowMs = GetTickCount64();

    {
        WinLockGuard lk(g_queueMutex);
        if (g_pendingCloseVanilla) {
            doClose = true;
            g_pendingCloseVanilla = false;
        }
        if (!g_sendQueue.empty()) {
            // Space multi-chunk sends by 180ms so strict server anti-spam never drops chunk 2..4
            if (g_lastChunkSentMs == 0 || (nowMs - g_lastChunkSentMs) >= 180) {
                item = g_sendQueue.front();
                g_sendQueue.pop_front();
                hasSend = true;
                g_lastChunkSentMs = nowMs;
            }
        }
    }

    if (doClose && g_activeChatPanel && g_fnFNameCtor && g_fnFindFunction && g_fnProcessEvent) {
        UObject* panel = g_activeChatPanel;
        FName fnName{0};
        g_fnFNameCtor(&fnName, L"CloseChatEntry", 0 /* FNAME_Find */);
        UFunction* fn = (fnName.Index != 0) ? g_fnFindFunction(panel, fnName, 0) : nullptr;
        if (fn) {
            g_inSelfClose.store(true, std::memory_order_release);
            g_fnProcessEvent(panel, fn, nullptr, nullptr);
            g_inSelfClose.store(false, std::memory_order_release);
            DebugLog("Closed vanilla SwatChatPanel=%p cleanly", panel);
        }
        g_activeChatPanel = nullptr;
    }

    if (hasSend) {
        if (g_viewport && g_origViewportExec && g_pGNull && *g_pGNull) {
            std::wstring cmd = (item.isGlobal ? L"Say " : L"TeamSay ") + item.wireText;
            g_origViewportExec(g_viewport, cmd.c_str(), *g_pGNull);
            DebugLog("Sent via UViewport::Exec (%s, len=%u)", item.isGlobal ? "Say" : "TeamSay", (unsigned)item.wireText.size());
        } else {
            CallAddChatMessageFallback(item.wireText, item.isGlobal);
            DebugLog("Sent via AddChatMessage fallback (global=%d, len=%u)", item.isGlobal ? 1 : 0, (unsigned)item.wireText.size());
        }
    }

    // Flush any expired incomplete multi-chunk messages so partial deliveries still appear
    ChatOverlay::Instance().Tick(nowMs);
}

} // namespace swat4chat
