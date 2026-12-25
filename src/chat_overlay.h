#pragma once

#include "codec.h"
#include "config.h"
#include "tsf_ime.h"
#include "win_lock.h"

#include <windows.h>
#include <d3d9.h>
#include <cstdint>
#include <deque>
#include <string>
#include <vector>

namespace swat4chat {

// Resolve an installed Windows font face, with automatic Windows 7 fallback
// (e.g. Microsoft YaHei UI -> Microsoft YaHei -> SimHei -> SimSun -> Segoe UI).
std::wstring ResolveOverlayFontFace(HDC dc, const std::wstring& requested);

// Compute adaptive chat panel width & left margin for any game resolution (1920px reference).
int ComputeAdaptivePanelWidth(int viewW, int viewH, int baseWidth, int posX, bool autoScaleWidth);
int ComputeAdaptivePosX(int viewW, int viewH, int basePosX, bool autoScaleWidth);

enum class ChatChannel : int {
    Global = 0,
    Team = 1,
    Web = 2,
    Admin = 3,
    Event = 4,
};

struct ChatMessage {
    ChatChannel channel = ChatChannel::Global;
    std::wstring sender;
    std::wstring location;
    std::wstring text;
    std::vector<RichTextSpan> richSpans; // Non-empty for UE2 rich-text game events (SwatChatPanel::AddChat)
    uint64_t timestampMs = 0;
};

class ChatOverlay {
public:
    static ChatOverlay& Instance();

    void Initialize(const PluginConfig& cfg);
    void Shutdown();

    // Device lifecycle hooks
    void OnDeviceCreated(IDirect3DDevice9* device, HWND hwnd, bool windowed);
    void OnLostDevice();
    void ReleaseD3DResourcesOnly();
    int ActiveTextureCount() const;
    void OnResetDevice(IDirect3DDevice9* device, HWND hwnd, bool windowed);
    bool NeedsRender() const;
    void Render(IDirect3DDevice9* device);

    // Game-thread periodic tick (flushes expired multi-chunk buffers)
    void Tick(uint64_t nowMs);

    // Called from UE2 OnMessageRecieved hook; returns true to suppress vanilla SwatChatPanel display.
    bool OnIncomingGameMessage(const wchar_t* typeName, const std::wstring& rawMsg);

    // Called from UE2 SwatChatPanel::AddChat hook for formatted in-game event broadcasts (kills, arrests,
    // joins/leaves, votes, objectives, server/mod notices). Returns true to suppress vanilla SwatChatPanel.
    bool OnGameAddChat(const std::wstring& rawFormattedText, bool isChat, bool alreadyCapturedInBroadcast);

    // Chat input box open/close lifecycle
    void OpenInput(bool isGlobal);
    void CloseInputFromGame();
    bool IsInputOpen() const;

    // Win32 WndProc hook (returns true if message was consumed and must not reach WinDrv)
    bool HandleWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, LRESULT& outResult);

    // Unit-test / diagnostic helper: add message directly
    void PushMessage(ChatChannel ch, const std::wstring& sender, const std::wstring& location, const std::wstring& text);

    // TSF candidate callback helpers
    bool IsWindowed() const;
    bool ShouldUseInGameCandidateBar() const;
    void OnTsfCandidatesUpdated(const std::vector<std::wstring>& candidates, int selection);

private:
    ChatOverlay() = default;

    void CloseInputInternal(bool closeVanilla, bool submitText, bool deferImeDisable = false);
    void ScheduleDeferredDisableIme(uint64_t delayMs);
    void EnsureNotTopmostIfWindowed(HWND hwnd);
    void EnableImeForWindow(HWND hwnd);
    void DisableImeForWindow(HWND hwnd);
    void RestoreImeOnShutdown(HWND hwnd);
    void UpdateImeCompositionPosition(HWND hwnd, bool force = false);
    void RefreshImeCandidates(HIMC himc);
    void InsertTextAtCaret(const std::wstring& s);
    void PasteClipboard();
    void CopyAllToClipboard();

    // GDI offscreen rasterization + D3D9 texture upload (D3DPOOL_MANAGED primary, DEFAULT fallback for D3D9Ex)
    struct SurfaceBuffer {
        IDirect3DTexture9* texture = nullptr;
        int width = 0;
        int height = 0;
        bool dirty = true;
        bool isDynamic = false;
    };

    void ReleaseD3DResources();
    void EnsureFonts(int viewportH);
    bool UploadDibToTexture(IDirect3DDevice9* device, SurfaceBuffer& surf, const uint32_t* bgraPremul, int w, int h);
    void RasterizeChatPanel(IDirect3DDevice9* device, int panelW, int fontPx, uint64_t nowMs);
    void RasterizeInputPanel(IDirect3DDevice9* device, int panelW, int fontPx, uint64_t nowMs);
    void DrawTexturedQuad(IDirect3DDevice9* device, IDirect3DTexture9* tex, float x, float y, float w, float h, uint8_t alpha);

    // Helper: draw crisp anti-aliased text with drop shadow using premultiplied alpha onto BGRA canvas
    void EnsureScratchSurface(int w, int h);
    void BlitTextRun(uint32_t* dst, int dstW, int dstH,
                     int x, int y, int maxW, int maxH,
                     HFONT font, const std::wstring& text,
                     COLORREF color, bool shadow,
                     int& outAdvanceX, int& outHeight);
    void MeasureTextRun(HFONT font, const std::wstring& text, int& outW, int& outH);

    mutable WinLock mutex_;
    PluginConfig cfg_;
    bool initialized_ = false;
    std::wstring resolvedFontName_;

    HWND hwnd_ = nullptr;
    bool windowed_ = true;
    int lastViewW_ = 0;
    int lastViewH_ = 0;
    int activeFontPx_ = 0;
    int regularLineH_ = 22;
    int smallLineH_ = 18;
    uint64_t lastImeCheckMs_ = 0;

    // Input box anchor in client coordinates (for native IME popup placement)
    int inputScreenX_ = 24;
    int inputScreenY_ = 500;
    int inputBarBottomY_ = 540;
    int inputCaretOffsetX_ = 72;

    // GDI resources
    HFONT fontRegular_ = nullptr;
    HFONT fontBold_ = nullptr;
    HFONT fontSmall_ = nullptr;
    HDC scratchDc_ = nullptr;
    HBITMAP scratchBmp_ = nullptr;
    uint32_t* scratchPixels_ = nullptr;
    int scratchW_ = 0;
    int scratchH_ = 0;

    // D3D9 resources (zero D3DPOOL_DEFAULT stateblocks retained across frames)
    SurfaceBuffer chatSurf_;
    SurfaceBuffer inputSurf_;

    // Chat history & decoder
    ChatWireDecoder decoder_;
    std::deque<ChatMessage> messages_;
    int scrollOffset_ = 0;
    uint64_t lastMessageMs_ = 0;
    uint64_t lastRenderBlinkBucket_ = 0;
    std::wstring lastEventRaw_;
    uint64_t lastEventMs_ = 0;

    // Input state
    bool inputOpen_ = false;
    bool inputGlobal_ = true;
    std::wstring inputText_;
    size_t caretPos_ = 0;
    std::wstring imeComp_;
    int imeCompCaret_ = 0;
    std::vector<std::wstring> imeCandidates_;
    int imeCandSelection_ = 0;
    std::vector<std::wstring> tsfCandidates_;
    int tsfCandSelection_ = 0;
    uint64_t openedAtMs_ = 0;
    bool swallowInitialChar_ = false;

    // Sent history (Up/Down recall)
    std::deque<std::wstring> sentHistory_;
    int sentHistoryIdx_ = -1;

    // Saved IME context & Fullscreen->Windowed recovery state
    HIMC savedHimc_ = nullptr;
    HIMC ownedHimc_ = nullptr;
    bool imeSwapped_ = false;
    bool inDisableIme_ = false;
    bool inUpdateImePos_ = false;
    bool everFullscreen_ = false;
    bool needsImeUiReset_ = false;
    bool pendingDisableIme_ = false;
    uint64_t imeDisableNotBeforeMs_ = 0;
    int lastImeAnchorX_ = -1;
    int lastImeAnchorY_ = -1;
    TsfCandidateTracker tsfTracker_;
};

} // namespace swat4chat
