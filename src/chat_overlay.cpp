#include "chat_overlay.h"
#include "ue2_hook.h"

#include <imm.h>
#include <algorithm>
#include <cstring>

namespace swat4chat {

namespace {

struct OverlayVertex {
    float x, y, z, rhw;
    DWORD color;
    float u, v;
};
constexpr DWORD kOverlayFvf = D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1;

inline uint32_t PackPremulBgra(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    uint32_t pr = ((uint32_t)r * a + 127u) / 255u;
    uint32_t pg = ((uint32_t)g * a + 127u) / 255u;
    uint32_t pb = ((uint32_t)b * a + 127u) / 255u;
    return ((uint32_t)a << 24) | (pr << 16) | (pg << 8) | pb;
}

inline uint32_t BlendPremulOver(uint32_t dst, uint8_t sr, uint8_t sg, uint8_t sb, uint8_t sa) {
    if (sa == 0) return dst;
    if (sa == 255) return PackPremulBgra(sr, sg, sb, 255);
    uint32_t invA = 255u - sa;
    uint32_t da = (dst >> 24) & 0xFFu;
    uint32_t dr = (dst >> 16) & 0xFFu;
    uint32_t dg = (dst >> 8) & 0xFFu;
    uint32_t db = dst & 0xFFu;

    uint32_t pr = ((uint32_t)sr * sa + 127u) / 255u;
    uint32_t pg = ((uint32_t)sg * sa + 127u) / 255u;
    uint32_t pb = ((uint32_t)sb * sa + 127u) / 255u;

    uint32_t outA = sa + (da * invA + 127u) / 255u;
    uint32_t outR = pr + (dr * invA + 127u) / 255u;
    uint32_t outG = pg + (dg * invA + 127u) / 255u;
    uint32_t outB = pb + (db * invA + 127u) / 255u;
    if (outA > 255u) outA = 255u;
    if (outR > 255u) outR = 255u;
    if (outG > 255u) outG = 255u;
    if (outB > 255u) outB = 255u;
    return (outA << 24) | (outR << 16) | (outG << 8) | outB;
}

void FillRectPremul(uint32_t* dst, int dstW, int dstH, int x, int y, int w, int h,
                    uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    int x0 = std::max(0, x);
    int y0 = std::max(0, y);
    int x1 = std::min(dstW, x + w);
    int y1 = std::min(dstH, y + h);
    if (x0 >= x1 || y0 >= y1) return;
    for (int py = y0; py < y1; ++py) {
        uint32_t* row = dst + py * dstW;
        for (int px = x0; px < x1; ++px) {
            row[px] = BlendPremulOver(row[px], r, g, b, a);
        }
    }
}

void DrawBorderPremul(uint32_t* dst, int dstW, int dstH, int x, int y, int w, int h,
                      uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    FillRectPremul(dst, dstW, dstH, x, y, w, 1, r, g, b, a);
    FillRectPremul(dst, dstW, dstH, x, y + h - 1, w, 1, r, g, b, a);
    FillRectPremul(dst, dstW, dstH, x, y + 1, 1, h - 2, r, g, b, a);
    FillRectPremul(dst, dstW, dstH, x + w - 1, y + 1, 1, h - 2, r, g, b, a);
}

// Wrap a single string into visual lines fitting `maxPx` width using GDI font metrics.
std::vector<std::wstring> WrapTextToWidth(HDC dc, HFONT font, const std::wstring& text, int maxPx, int firstLineOffsetPx) {
    std::vector<std::wstring> lines;
    if (text.empty()) {
        lines.push_back(L"");
        return lines;
    }
    HGDIOBJ oldFont = SelectObject(dc, font);
    size_t pos = 0;
    const size_t n = text.size();
    bool first = true;

    while (pos < n) {
        int budget = first ? std::max(60, maxPx - firstLineOffsetPx) : std::max(60, maxPx);
        first = false;

        int fit = 0;
        SIZE sz{};
        if (!GetTextExtentExPointW(dc, text.data() + pos, (int)(n - pos), budget, &fit, nullptr, &sz) || fit <= 0) {
            fit = 1;
        }
        // Avoid splitting a UTF-16 surrogate pair
        if (pos + (size_t)fit < n && text[pos + (size_t)fit - 1] >= 0xD800 && text[pos + (size_t)fit - 1] <= 0xDBFF) {
            if (fit > 1) --fit;
            else ++fit;
        }
        // Soft word break on ASCII space if we're in the middle of an English word
        if (pos + (size_t)fit < n && text[pos + (size_t)fit] != L' ' && text[pos + (size_t)fit] < 0x80) {
            size_t back = (size_t)fit;
            size_t minKeep = (size_t)fit / 2;
            while (back > minKeep && text[pos + back - 1] != L' ') {
                --back;
            }
            if (back > minKeep && text[pos + back - 1] == L' ') {
                fit = (int)back;
            }
        }
        std::wstring slice = text.substr(pos, (size_t)fit);
        while (!slice.empty() && slice.back() == L' ' && pos + (size_t)fit < n) slice.pop_back();
        lines.push_back(slice);
        pos += (size_t)fit;
        while (pos < n && text[pos] == L' ') ++pos;
    }

    SelectObject(dc, oldFont);
    return lines;
}

static int CALLBACK FontExistsEnumProc(const LOGFONTW*, const TEXTMETRICW*, DWORD, LPARAM lParam) {
    *reinterpret_cast<bool*>(lParam) = true;
    return 0; // Found; stop enumeration immediately
}

static bool IsFontInstalledOnSystem(HDC dc, const wchar_t* faceName) {
    if (!dc || !faceName || !faceName[0]) return false;
    LOGFONTW lf{};
    lf.lfCharSet = DEFAULT_CHARSET;
    size_t i = 0;
    for (; i + 1 < LF_FACESIZE && faceName[i] != L'\0'; ++i) {
        lf.lfFaceName[i] = faceName[i];
    }
    lf.lfFaceName[i] = L'\0';
    bool found = false;
    EnumFontFamiliesExW(dc, &lf, &FontExistsEnumProc, reinterpret_cast<LPARAM>(&found), 0);
    return found;
}

} // namespace

std::wstring ResolveOverlayFontFace(HDC dc, const std::wstring& requested) {
    if (dc) {
        if (!requested.empty() && IsFontInstalledOnSystem(dc, requested.c_str())) {
            return requested;
        }
        static const wchar_t* const kFallbackFonts[] = {
            L"Microsoft YaHei UI", // Windows 8 / 8.1 / 10 / 11
            L"Microsoft YaHei",    // Windows Vista / 7 (微软雅黑)
            L"\u5FAE\u8F6F\u96C5\u9ED1", // Localized Win7 GDI face name (微软雅黑)
            L"SimHei",             // Windows XP / Vista / 7 / 8 / 10 / 11 (黑体)
            L"SimSun",             // Universal CJK fallback (宋体)
            L"Segoe UI",           // Non-CJK Windows 7+ fallback (GDI font-linking handles CJK)
        };
        for (const wchar_t* cand : kFallbackFonts) {
            if (IsFontInstalledOnSystem(dc, cand)) {
                return cand;
            }
        }
    }
    return requested.empty() ? L"Microsoft YaHei" : requested;
}

int ComputeAdaptivePosX(int viewW, int viewH, int basePosX, bool autoScaleWidth) {
    if (!autoScaleWidth || viewW <= 0) return std::max(0, basePosX);
    int effW = (viewH > 0) ? std::min(viewW, (viewH * 16) / 9) : viewW;
    float scale = (float)effW / 1920.0f;
    if (scale < 0.42f) scale = 0.42f;
    if (scale > 1.60f) scale = 1.60f;
    int scaled = (int)((float)basePosX * scale + 0.5f);
    return std::max(8, std::min(scaled, std::max(8, viewW / 4)));
}

int ComputeAdaptivePanelWidth(int viewW, int viewH, int baseWidth, int posX, bool autoScaleWidth) {
    int effPosX = ComputeAdaptivePosX(viewW, viewH, posX, autoScaleWidth);
    int availW = std::max(220, viewW - effPosX - 16);
    if (!autoScaleWidth) {
        return std::min(baseWidth, availW);
    }
    // Scale smoothly from 1920px reference width; cap ultrawide aspect scaling to 16:9 equivalent
    int effW = (viewH > 0) ? std::min(viewW, (viewH * 16) / 9) : viewW;
    float scale = (float)effW / 1920.0f;
    float curvedScale = (scale < 1.0f) ? (0.20f + 0.80f * scale) : std::min(scale, 1.85f);
    int targetW = (int)((float)baseWidth * curvedScale + 0.5f);

    // Prevent default-width panels from taking over the center crosshair on low-res / small windows
    int maxPropW = std::max(240, (int)((float)viewW * 0.42f + 0.5f));
    if (baseWidth <= 650 && targetW > maxPropW) {
        targetW = maxPropW;
    }
    return std::max(220, std::min(targetW, availW));
}

ChatOverlay& ChatOverlay::Instance() {
    static ChatOverlay inst;
    return inst;
}

void ChatOverlay::Initialize(const PluginConfig& cfg) {
    WinLockGuard lk(mutex_);
    cfg_ = cfg;
    resolvedFontName_.clear();
    activeFontPx_ = 0;
    initialized_ = true;
}

static bool QueryUseInGameCandidateBar() {
    return ChatOverlay::Instance().ShouldUseInGameCandidateBar();
}

static void OnOverlayTsfCandidates(const std::vector<std::wstring>& candidates, int selection) {
    ChatOverlay::Instance().OnTsfCandidatesUpdated(candidates, selection);
}

void ChatOverlay::Shutdown() {
    WinLockGuard lk(mutex_);
    tsfTracker_.Uninstall();
    if (hwnd_) {
        RestoreImeOnShutdown(hwnd_);
    }
    if (ownedHimc_) {
        ImmDestroyContext(ownedHimc_);
        ownedHimc_ = nullptr;
    }
    ReleaseD3DResources();
    if (fontRegular_) { DeleteObject(fontRegular_); fontRegular_ = nullptr; }
    if (fontBold_) { DeleteObject(fontBold_); fontBold_ = nullptr; }
    if (fontSmall_) { DeleteObject(fontSmall_); fontSmall_ = nullptr; }
    if (scratchBmp_) { DeleteObject(scratchBmp_); scratchBmp_ = nullptr; }
    if (scratchDc_) { DeleteDC(scratchDc_); scratchDc_ = nullptr; }
    scratchPixels_ = nullptr;
    scratchW_ = scratchH_ = 0;
    resolvedFontName_.clear();
    activeFontPx_ = 0;
    tsfCandidates_.clear();
    tsfCandSelection_ = 0;
    initialized_ = false;
}

bool ChatOverlay::IsWindowed() const {
    WinLockGuard lk(mutex_);
    return windowed_;
}

bool ChatOverlay::ShouldUseInGameCandidateBar() const {
    WinLockGuard lk(mutex_);
    // Only intercept TSF candidate UI while chat input is actively open, in Fullscreen or
    // after returning from Fullscreen->Windowed (never interfere with Sogou/OS IME during Alt+Tab!).
    return inputOpen_ && (!windowed_ || everFullscreen_);
}

void ChatOverlay::ScheduleDeferredDisableIme(uint64_t delayMs) {
    pendingDisableIme_ = true;
    const uint64_t target = GetTickCount64() + delayMs;
    if (target > imeDisableNotBeforeMs_) {
        imeDisableNotBeforeMs_ = target;
    }
}

void ChatOverlay::OnTsfCandidatesUpdated(const std::vector<std::wstring>& candidates, int selection) {
    WinLockGuard lk(mutex_);
    tsfCandidates_ = candidates;
    tsfCandSelection_ = selection;
    inputSurf_.dirty = true;
}

void ChatOverlay::EnsureNotTopmostIfWindowed(HWND hwnd) {
    if (!windowed_ || !hwnd || !IsWindow(hwnd)) return;
    LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if (exStyle & WS_EX_TOPMOST) {
        SetWindowPos(hwnd, HWND_NOTOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        DebugLog("Cleared stale WS_EX_TOPMOST on windowed hwnd=%p", hwnd);
    }
}

void ChatOverlay::ReleaseD3DResources() {
    if (chatSurf_.texture) { chatSurf_.texture->Release(); chatSurf_.texture = nullptr; }
    chatSurf_.width = chatSurf_.height = 0;
    chatSurf_.isDynamic = false;
    chatSurf_.dirty = true;
    if (inputSurf_.texture) { inputSurf_.texture->Release(); inputSurf_.texture = nullptr; }
    inputSurf_.width = inputSurf_.height = 0;
    inputSurf_.isDynamic = false;
    inputSurf_.dirty = true;
}

void ChatOverlay::OnDeviceCreated(IDirect3DDevice9* /*device*/, HWND hwnd, bool windowed) {
    WinLockGuard lk(mutex_);
    hwnd_ = hwnd;
    if (!windowed) {
        everFullscreen_ = true;
        needsImeUiReset_ = true;
    } else if (everFullscreen_) {
        needsImeUiReset_ = true;
    }
    windowed_ = windowed;
    ReleaseD3DResources();
    chatSurf_.dirty = true;
    inputSurf_.dirty = true;
    EnsureNotTopmostIfWindowed(hwnd_);
    // NEVER call ImmAssociateContextEx or TSF ActivateEx synchronously inside Present() during
    // Fullscreen device creation/Alt+Tab recovery (can stall Win10 D3D9 flip with Sogou IME!).
    // Defer IME detachment cleanly to Tick() after the first frames present smoothly.
    if (hwnd_ && cfg_.autoDisableIme && !inputOpen_) {
        ScheduleDeferredDisableIme(windowed_ ? 50ULL : 300ULL);
    }
}

void ChatOverlay::OnLostDevice() {
    WinLockGuard lk(mutex_);
    if (inputOpen_) {
        CloseInputInternal(true, false, true);
    }
    ReleaseD3DResources();
}

void ChatOverlay::ReleaseD3DResourcesOnly() {
    WinLockGuard lk(mutex_);
    ReleaseD3DResources();
}

int ChatOverlay::ActiveTextureCount() const {
    WinLockGuard lk(mutex_);
    return (chatSurf_.texture ? 1 : 0) + (inputSurf_.texture ? 1 : 0);
}

void ChatOverlay::OnResetDevice(IDirect3DDevice9* /*device*/, HWND hwnd, bool windowed) {
    WinLockGuard lk(mutex_);
    if (hwnd) hwnd_ = hwnd;
    if (!windowed) {
        everFullscreen_ = true;
        needsImeUiReset_ = true;
    } else if (everFullscreen_) {
        needsImeUiReset_ = true;
    }
    windowed_ = windowed;
    ReleaseD3DResources();
    chatSurf_.dirty = true;
    inputSurf_.dirty = true;
    EnsureNotTopmostIfWindowed(hwnd_);
    if (hwnd_ && cfg_.autoDisableIme && !inputOpen_) {
        ScheduleDeferredDisableIme(windowed_ ? 50ULL : 300ULL);
    }
}

bool ChatOverlay::NeedsRender() const {
    WinLockGuard lk(mutex_);
    if (!initialized_ || !cfg_.enabled) return false;
    if (inputOpen_) return true;
    if (messages_.empty()) return false;
    if (cfg_.fadeSeconds > 0) {
        const uint64_t nowMs = GetTickCount64();
        const uint64_t elapsed = (nowMs >= lastMessageMs_) ? (nowMs - lastMessageMs_) : 0;
        const uint64_t totalMs = (uint64_t)cfg_.fadeSeconds * 1000ULL + 1800ULL;
        if (elapsed >= totalMs) return false;
    }
    return true;
}

void ChatOverlay::EnsureFonts(int viewportH) {
    int targetPx = cfg_.fontSize;
    if (cfg_.autoScaleFont && viewportH > 0) {
        float scale = (float)viewportH / 900.0f;
        if (scale < 0.80f) scale = 0.80f;
        if (scale > 1.55f) scale = 1.55f;
        targetPx = std::max(13, std::min(36, (int)(cfg_.fontSize * scale + 0.5f)));
    }
    if (targetPx == activeFontPx_ && fontRegular_ && fontBold_ && fontSmall_) return;

    EnsureScratchSurface(128, 64);
    if (resolvedFontName_.empty()) {
        resolvedFontName_ = ResolveOverlayFontFace(scratchDc_, cfg_.fontName);
        DebugLog("Resolved overlay font: requested='%ls' -> actual='%ls'",
                 cfg_.fontName.c_str(), resolvedFontName_.c_str());
    }

    if (fontRegular_) DeleteObject(fontRegular_);
    if (fontBold_) DeleteObject(fontBold_);
    if (fontSmall_) DeleteObject(fontSmall_);

    const wchar_t* face = resolvedFontName_.empty() ? L"Microsoft YaHei" : resolvedFontName_.c_str();
    fontRegular_ = CreateFontW(-targetPx, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                               DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
                               ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, face);
    fontBold_ = CreateFontW(-targetPx, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
                            DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
                            ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, face);
    int smallPx = std::max(12, targetPx - 3);
    fontSmall_ = CreateFontW(-smallPx, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                             DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
                             ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, face);
    activeFontPx_ = targetPx;

    // Measure actual GDI glyph cell height (ascent + descent + leading) so text is never clipped vertically
    regularLineH_ = targetPx + 6;
    smallLineH_ = smallPx + 5;
    if (scratchDc_) {
        TEXTMETRICW tm{};
        HGDIOBJ old = SelectObject(scratchDc_, fontRegular_);
        if (GetTextMetricsW(scratchDc_, &tm) && tm.tmHeight > 0) {
            regularLineH_ = std::max(targetPx + 4, (int)tm.tmHeight + 2);
        }
        SelectObject(scratchDc_, fontSmall_);
        if (GetTextMetricsW(scratchDc_, &tm) && tm.tmHeight > 0) {
            smallLineH_ = std::max(smallPx + 3, (int)tm.tmHeight + 2);
        }
        SelectObject(scratchDc_, old);
    }

    chatSurf_.dirty = true;
    inputSurf_.dirty = true;
}

void ChatOverlay::EnsureScratchSurface(int w, int h) {
    if (w < 64) w = 64;
    if (h < 32) h = 32;
    if (scratchDc_ && scratchBmp_ && w <= scratchW_ && h <= scratchH_) return;

    int newW = std::max(w, scratchW_);
    int newH = std::max(h, scratchH_);
    if (!scratchDc_) {
        scratchDc_ = CreateCompatibleDC(nullptr);
    }
    if (scratchBmp_) {
        DeleteObject(scratchBmp_);
        scratchBmp_ = nullptr;
    }
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = newW;
    bmi.bmiHeader.biHeight = -newH; // top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    scratchBmp_ = CreateDIBSection(scratchDc_, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (scratchBmp_ && bits) {
        SelectObject(scratchDc_, scratchBmp_);
        scratchPixels_ = static_cast<uint32_t*>(bits);
        scratchW_ = newW;
        scratchH_ = newH;
    } else {
        scratchPixels_ = nullptr;
        scratchW_ = scratchH_ = 0;
    }
}

void ChatOverlay::MeasureTextRun(HFONT font, const std::wstring& text, int& outW, int& outH) {
    outW = 0;
    outH = activeFontPx_ > 0 ? activeFontPx_ : 18;
    if (text.empty()) return;
    EnsureScratchSurface(256, 64);
    if (!scratchDc_) return;
    HGDIOBJ oldFont = SelectObject(scratchDc_, font);
    SIZE sz{};
    if (GetTextExtentPoint32W(scratchDc_, text.data(), (int)text.size(), &sz)) {
        outW = sz.cx;
        outH = sz.cy;
    }
    SelectObject(scratchDc_, oldFont);
}

void ChatOverlay::BlitTextRun(uint32_t* dst, int dstW, int dstH,
                              int x, int y, int maxW, int maxH,
                              HFONT font, const std::wstring& text,
                              COLORREF color, bool shadow,
                              int& outAdvanceX, int& outHeight) {
    outAdvanceX = 0;
    outHeight = activeFontPx_ > 0 ? activeFontPx_ : 18;
    if (text.empty() || maxW <= 0 || maxH <= 0) return;

    int tw = 0, th = 0;
    MeasureTextRun(font, text, tw, th);
    outAdvanceX = tw;
    outHeight = th;
    int drawW = std::min(maxW, tw + 4);
    int drawH = std::min(maxH, th + 4);
    if (drawW <= 0 || drawH <= 0) return;

    EnsureScratchSurface(drawW, drawH);
    if (!scratchDc_ || !scratchPixels_) return;

    // Clear only the needed scratch rectangle to black (0x00000000)
    for (int sy = 0; sy < drawH; ++sy) {
        std::memset(scratchPixels_ + sy * scratchW_, 0, (size_t)drawW * sizeof(uint32_t));
    }

    HGDIOBJ oldFont = SelectObject(scratchDc_, font);
    SetBkMode(scratchDc_, TRANSPARENT);
    SetTextColor(scratchDc_, RGB(255, 255, 255));
    RECT rc{ 0, 0, drawW, drawH };
    DrawTextW(scratchDc_, text.data(), (int)text.size(), &rc, DT_LEFT | DT_TOP | DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(scratchDc_, oldFont);
    GdiFlush();

    const uint8_t cr = GetRValue(color);
    const uint8_t cg = GetGValue(color);
    const uint8_t cb = GetBValue(color);

    // Pass 1: Crisp 1px drop shadow for high contrast over bright flashbangs/sky
    if (shadow) {
        for (int sy = 0; sy < drawH; ++sy) {
            int dy = y + sy + 1;
            if (dy < 0 || dy >= dstH) continue;
            const uint32_t* srow = scratchPixels_ + sy * scratchW_;
            uint32_t* drow = dst + dy * dstW;
            for (int sx = 0; sx < drawW; ++sx) {
                int dx = x + sx + 1;
                if (dx < 0 || dx >= dstW) continue;
                uint32_t sp = srow[sx];
                uint8_t cov = (uint8_t)std::max({ (sp >> 16) & 0xFFu, (sp >> 8) & 0xFFu, sp & 0xFFu });
                if (cov > 4) {
                    uint8_t sa = (uint8_t)(((uint32_t)cov * 215u) / 255u);
                    drow[dx] = BlendPremulOver(drow[dx], 0, 0, 0, sa);
                }
            }
        }
    }

    // Pass 2: Smooth anti-aliased colored text
    for (int sy = 0; sy < drawH; ++sy) {
        int dy = y + sy;
        if (dy < 0 || dy >= dstH) continue;
        const uint32_t* srow = scratchPixels_ + sy * scratchW_;
        uint32_t* drow = dst + dy * dstW;
        for (int sx = 0; sx < drawW; ++sx) {
            int dx = x + sx;
            if (dx < 0 || dx >= dstW) continue;
            uint32_t sp = srow[sx];
            uint8_t cov = (uint8_t)std::max({ (sp >> 16) & 0xFFu, (sp >> 8) & 0xFFu, sp & 0xFFu });
            if (cov > 2) {
                drow[dx] = BlendPremulOver(drow[dx], cr, cg, cb, cov);
            }
        }
    }
}

bool ChatOverlay::UploadDibToTexture(IDirect3DDevice9* device, SurfaceBuffer& surf, const uint32_t* bgraPremul, int w, int h) {
    if (!device || !bgraPremul || w <= 0 || h <= 0) return false;
    if (!surf.texture || surf.width != w || surf.height != h) {
        if (surf.texture) { surf.texture->Release(); surf.texture = nullptr; }
        // Prefer D3DPOOL_MANAGED: survives Alt+Tab DEVICELOST and never blocks IDirect3DDevice9::Reset().
        // Fall back to D3DUSAGE_DYNAMIC + D3DPOOL_DEFAULT only if running over a D3D9Ex wrapper.
        HRESULT hr = device->CreateTexture((UINT)w, (UINT)h, 1, 0,
                                           D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &surf.texture, nullptr);
        if (SUCCEEDED(hr) && surf.texture) {
            surf.isDynamic = false;
        } else {
            hr = device->CreateTexture((UINT)w, (UINT)h, 1, D3DUSAGE_DYNAMIC,
                                       D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &surf.texture, nullptr);
            if (FAILED(hr) || !surf.texture) return false;
            surf.isDynamic = true;
        }
        surf.width = w;
        surf.height = h;
    }
    D3DLOCKED_RECT lr{};
    const DWORD lockFlags = surf.isDynamic ? D3DLOCK_DISCARD : 0u;
    if (FAILED(surf.texture->LockRect(0, &lr, nullptr, lockFlags))) {
        return false;
    }
    uint8_t* dstBytes = static_cast<uint8_t*>(lr.pBits);
    const size_t rowBytes = (size_t)w * sizeof(uint32_t);
    for (int y = 0; y < h; ++y) {
        std::memcpy(dstBytes + y * lr.Pitch, bgraPremul + y * w, rowBytes);
    }
    surf.texture->UnlockRect(0);
    surf.dirty = false;
    return true;
}

inline COLORREF Rgb24ToColorRef(uint32_t rgb) {
    return RGB((rgb >> 16) & 0xFFu, (rgb >> 8) & 0xFFu, rgb & 0xFFu);
}

// Wrap a sequence of colored/bold RichTextSpans into visual lines fitting `maxPx` width.
static std::vector<std::vector<RichTextSpan>> WrapRichSpansToWidth(
    HDC dc, HFONT fontRegular, HFONT fontBold,
    const std::vector<RichTextSpan>& spans, int maxPx) {
    std::vector<std::vector<RichTextSpan>> lines;
    if (spans.empty() || maxPx <= 0) return lines;

    std::vector<RichTextSpan> curLine;
    int curW = 0;

    auto flushLine = [&]() {
        if (!curLine.empty()) {
            lines.push_back(std::move(curLine));
            curLine.clear();
            curW = 0;
        }
    };

    for (const auto& sp : spans) {
        if (sp.text.empty()) continue;
        HFONT f = sp.bold ? fontBold : fontRegular;
        HGDIOBJ oldFont = SelectObject(dc, f);

        size_t pos = 0;
        const size_t n = sp.text.size();
        while (pos < n) {
            if (curLine.empty()) {
                while (pos < n && sp.text[pos] == L' ') ++pos;
                if (pos >= n) break;
            }
            int budget = maxPx - curW;
            if (budget < 24 && !curLine.empty()) {
                flushLine();
                continue;
            }
            if (budget < 24) budget = 24;

            int fit = 0;
            SIZE sz{};
            if (!GetTextExtentExPointW(dc, sp.text.data() + pos, (int)(n - pos), budget, &fit, nullptr, &sz)) {
                fit = 1;
            }
            if (fit <= 0) {
                if (!curLine.empty()) {
                    flushLine();
                    continue;
                }
                fit = 1;
            }
            // Avoid splitting a UTF-16 surrogate pair
            if (pos + (size_t)fit < n &&
                sp.text[pos + (size_t)fit - 1] >= 0xD800 && sp.text[pos + (size_t)fit - 1] <= 0xDBFF) {
                if (fit > 1) --fit;
                else ++fit;
            }
            // Soft word break on ASCII space when breaking mid-word
            if (pos + (size_t)fit < n && sp.text[pos + (size_t)fit] != L' ' && sp.text[pos + (size_t)fit] < 0x80) {
                size_t back = (size_t)fit;
                size_t minKeep = curLine.empty() ? ((size_t)fit / 2) : 0;
                while (back > minKeep && sp.text[pos + back - 1] != L' ') {
                    --back;
                }
                if (back > minKeep && sp.text[pos + back - 1] == L' ') {
                    fit = (int)back;
                } else if (!curLine.empty() && back == 0) {
                    // Move whole word cleanly to the next visual line
                    flushLine();
                    continue;
                }
            }

            std::wstring slice = sp.text.substr(pos, (size_t)fit);
            bool wrappedAfter = (pos + (size_t)fit < n);
            if (wrappedAfter) {
                while (!slice.empty() && slice.back() == L' ') slice.pop_back();
            }
            if (!slice.empty()) {
                SIZE sliceSz{};
                GetTextExtentPoint32W(dc, slice.data(), (int)slice.size(), &sliceSz);
                curLine.push_back({ std::move(slice), sp.colorRgb, sp.bold });
                curW += sliceSz.cx;
            }
            pos += (size_t)fit;
            if (wrappedAfter) {
                flushLine();
                while (pos < n && sp.text[pos] == L' ') ++pos;
            }
        }
        SelectObject(dc, oldFont);
    }
    flushLine();
    return lines;
}

void ChatOverlay::RasterizeChatPanel(IDirect3DDevice9* device, int panelW, int fontPx, uint64_t /*nowMs*/) {
    if (messages_.empty()) {
        if (chatSurf_.texture) { chatSurf_.texture->Release(); chatSurf_.texture = nullptr; }
        chatSurf_.width = chatSurf_.height = 0;
        chatSurf_.dirty = false;
        return;
    }

    EnsureScratchSurface(panelW, 64);
    if (!scratchDc_) return;

    const int padX = 10;
    const int padY = 8;
    const int lineGap = 3;
    const int lineH = std::max(fontPx + 6, regularLineH_) + lineGap;
    const int innerW = panelW - padX * 2;

    // Unified visual rows: every row is a sequence of colored/bold spans (covers both chat & UE2 events!)
    std::vector<std::vector<RichTextSpan>> allRows;
    allRows.reserve(messages_.size() * 2);

    for (const auto& m : messages_) {
        if (!m.richSpans.empty()) {
            auto wrapped = WrapRichSpansToWidth(scratchDc_, fontRegular_, fontBold_, m.richSpans, innerW);
            for (auto& row : wrapped) {
                allRows.push_back(std::move(row));
            }
            continue;
        }

        std::wstring tag;
        uint32_t tagRgb = 0x4CE86Bu;
        uint32_t sndRgb = 0x78F591u;
        uint32_t txtRgb = 0xF4F6FAu;

        if (m.channel == ChatChannel::Team) {
            tag = cfg_.uiEnglish ? L"[Team] " : L"[队伍] ";
            tagRgb = 0x46D6FFu;
            sndRgb = 0x7DE4FFu;
            txtRgb = 0xE0F5FFu;
        } else if (m.channel == ChatChannel::Web) {
            tag = cfg_.uiEnglish ? L"[Web] " : L"[网页] ";
            tagRgb = 0x35D6FFu;
            sndRgb = 0x60E2FFu;
            txtRgb = 0xFFFFFFu;
        } else if (m.channel == ChatChannel::Admin) {
            tag = cfg_.uiEnglish ? L"[Admin] " : L"[管理] ";
            tagRgb = 0xFFE048u;
            sndRgb = 0xFFE86Eu;
            txtRgb = 0xFFF8D7u;
        }

        std::wstring senderLabel = m.sender;
        if (!m.location.empty()) {
            senderLabel += L" (" + m.location + L")";
        }
        if (!senderLabel.empty()) {
            senderLabel += L": ";
        }

        int wTag = 0, hTag = 0, wSnd = 0, hSnd = 0;
        if (!tag.empty()) MeasureTextRun(fontBold_, tag, wTag, hTag);
        if (!senderLabel.empty()) MeasureTextRun(fontBold_, senderLabel, wSnd, hSnd);

        int firstOffset = wTag + wSnd;
        if (firstOffset > innerW * 2 / 3) firstOffset = innerW / 2;

        auto wrapped = WrapTextToWidth(scratchDc_, fontRegular_, m.text, innerW, firstOffset);
        for (size_t i = 0; i < wrapped.size(); ++i) {
            std::vector<RichTextSpan> row;
            if (i == 0) {
                if (!tag.empty()) row.push_back({ tag, tagRgb, true });
                if (!senderLabel.empty()) row.push_back({ senderLabel, sndRgb, true });
            }
            if (!wrapped[i].empty()) {
                row.push_back({ wrapped[i], txtRgb, false });
            }
            if (!row.empty()) {
                allRows.push_back(std::move(row));
            }
        }
    }

    int totalRows = (int)allRows.size();
    int maxVis = std::max(3, cfg_.maxVisibleLines);
    int maxScroll = std::max(0, totalRows - maxVis);
    if (scrollOffset_ > maxScroll) scrollOffset_ = maxScroll;
    if (scrollOffset_ < 0) scrollOffset_ = 0;

    int endIdx = totalRows - scrollOffset_;
    int startIdx = std::max(0, endIdx - maxVis);
    int visCount = endIdx - startIdx;
    if (visCount <= 0) return;

    const int scrollIndH = smallLineH_ + 6;
    int panelH = padY * 2 + visCount * lineH;
    if (scrollOffset_ > 0) panelH += scrollIndH;

    std::vector<uint32_t> canvas((size_t)panelW * (size_t)panelH, 0u);

    // Subtle dark tactical backdrop (higher opacity while typing, lighter during gameplay)
    uint8_t bgA = inputOpen_ ? (uint8_t)cfg_.bgOpacity : (uint8_t)std::min(cfg_.bgOpacity, 115);
    if (bgA > 0) {
        FillRectPremul(canvas.data(), panelW, panelH, 0, 0, panelW, panelH, 10, 14, 20, bgA);
        // Thin tactical border & left accent bar
        uint8_t bdrA = inputOpen_ ? 140 : 75;
        DrawBorderPremul(canvas.data(), panelW, panelH, 0, 0, panelW, panelH, 70, 95, 120, bdrA);
        FillRectPremul(canvas.data(), panelW, panelH, 0, 0, 3, panelH, 255, 232, 0, inputOpen_ ? 230 : 150);
    }

    int curY = padY;
    for (int idx = startIdx; idx < endIdx; ++idx) {
        const auto& row = allRows[(size_t)idx];
        int curX = padX;
        for (const auto& sp : row) {
            if (sp.text.empty() || curX >= panelW - padX) break;
            int adv = 0, h = 0;
            BlitTextRun(canvas.data(), panelW, panelH, curX, curY, panelW - curX - padX, lineH,
                        sp.bold ? fontBold_ : fontRegular_, sp.text, Rgb24ToColorRef(sp.colorRgb), true, adv, h);
            curX += adv;
        }
        curY += lineH;
    }

    if (scrollOffset_ > 0) {
        std::wstring ind = cfg_.uiEnglish
            ? L"▲ Scrolled up (PageDown for latest)"
            : L"▲ 已向上翻页（PageDown 返回最新）";
        int adv = 0, h = 0;
        BlitTextRun(canvas.data(), panelW, panelH, padX, curY + 2, innerW, scrollIndH,
                    fontSmall_, ind, RGB(255, 224, 96), true, adv, h);
    }

    UploadDibToTexture(device, chatSurf_, canvas.data(), panelW, panelH);
}

void ChatOverlay::RasterizeInputPanel(IDirect3DDevice9* device, int panelW, int fontPx, uint64_t nowMs) {
    if (!inputOpen_) {
        if (inputSurf_.texture) { inputSurf_.texture->Release(); inputSurf_.texture = nullptr; }
        inputSurf_.width = inputSurf_.height = 0;
        inputSurf_.dirty = false;
        return;
    }

    const int textH = std::max(fontPx + 6, regularLineH_);
    const int hintTextH = std::max(14, smallLineH_);
    const auto& activeCands = !tsfCandidates_.empty() ? tsfCandidates_ : imeCandidates_;
    const int activeSel = !tsfCandidates_.empty() ? tsfCandSelection_ : imeCandSelection_;
    const bool hasCands = !activeCands.empty() && (!windowed_ || !imeComp_.empty() || !tsfCandidates_.empty());
    const int candBarH = hasCands ? (textH + 10) : 0;
    const int inputBarH = textH + 14;
    const int hintBarH = hintTextH + 8;
    const int totalH = candBarH + (hasCands ? 4 : 0) + inputBarH + hintBarH;

    std::vector<uint32_t> canvas((size_t)panelW * (size_t)totalH, 0u);

    int yBase = 0;
    // 1) D3D9 IME candidate bar (works in exclusive Fullscreen & as live TSF/IMM32 fallback in Windowed)
    if (hasCands) {
        FillRectPremul(canvas.data(), panelW, totalH, 0, 0, panelW, candBarH, 16, 22, 32, 232);
        DrawBorderPremul(canvas.data(), panelW, totalH, 0, 0, panelW, candBarH, 90, 170, 230, 185);
        int cx = 10;
        for (size_t i = 0; i < activeCands.size() && i < 9; ++i) {
            std::wstring item;
            item.push_back((wchar_t)(L'1' + i));
            item += L".";
            item += activeCands[i];
            item += L"  ";
            int adv = 0, h = 0;
            bool sel = ((int)i == activeSel);
            if (sel) {
                int tw = 0, th = 0;
                MeasureTextRun(fontBold_, item, tw, th);
                FillRectPremul(canvas.data(), panelW, totalH, cx - 3, 2, tw + 2, candBarH - 4, 53, 180, 255, 110);
            }
            BlitTextRun(canvas.data(), panelW, totalH, cx, 5, panelW - cx - 8, textH + 2,
                        sel ? fontBold_ : fontRegular_, item,
                        sel ? RGB(255, 240, 120) : RGB(230, 238, 246), true, adv, h);
            cx += adv;
            if (cx >= panelW - 20) break;
        }
        yBase = candBarH + 4;
    }

    // 2) Main input bar (respects BgOpacity=0 for a clean fully transparent backdrop with crisp border + shadowed text)
    if (cfg_.bgOpacity > 0) {
        uint8_t bgA = (uint8_t)std::min(255, cfg_.bgOpacity);
        FillRectPremul(canvas.data(), panelW, totalH, 0, yBase, panelW, inputBarH, 12, 17, 25, bgA);
    }
    if (inputGlobal_) {
        DrawBorderPremul(canvas.data(), panelW, totalH, 0, yBase, panelW, inputBarH, 76, 232, 107, 210);
        FillRectPremul(canvas.data(), panelW, totalH, 0, yBase, 4, inputBarH, 76, 232, 107, 255);
    } else {
        DrawBorderPremul(canvas.data(), panelW, totalH, 0, yBase, panelW, inputBarH, 53, 214, 255, 210);
        FillRectPremul(canvas.data(), panelW, totalH, 0, yBase, 4, inputBarH, 53, 214, 255, 255);
    }

    int curX = 10;
    const int textY = yBase + 7;
    std::wstring badge = cfg_.uiEnglish
        ? (inputGlobal_ ? L"[Global] " : L"[Team] ")
        : (inputGlobal_ ? L"[全局] " : L"[队伍] ");
    COLORREF badgeCol = inputGlobal_ ? RGB(92, 240, 124) : RGB(76, 220, 255);
    int adv = 0, h = 0;
    BlitTextRun(canvas.data(), panelW, totalH, curX, textY, panelW - curX - 10, textH + 2,
                fontBold_, badge, badgeCol, true, adv, h);
    curX += adv;

    const int textFieldStart = curX;
    const int textFieldW = std::max(80, panelW - curX - 12);

    // Build visible text before caret + live IME composition + text after caret
    size_t safeCaret = std::min(caretPos_, inputText_.size());
    std::wstring before = inputText_.substr(0, safeCaret);
    std::wstring after = inputText_.substr(safeCaret);

    int wBefore = 0, hTmp = 0, wComp = 0;
    MeasureTextRun(fontRegular_, before, wBefore, hTmp);
    if (!imeComp_.empty()) MeasureTextRun(fontRegular_, imeComp_, wComp, hTmp);

    // Horizontally pan left if text exceeds input box width
    int totalToCaret = wBefore + wComp;
    int panX = 0;
    if (totalToCaret > textFieldW - 14) {
        panX = totalToCaret - (textFieldW - 14);
    }

    // Clip/trim leading chars smoothly when panned
    std::wstring visBefore = before;
    if (panX > 0 && !visBefore.empty()) {
        while (!visBefore.empty()) {
            int wb = 0, hb = 0;
            MeasureTextRun(fontRegular_, visBefore, wb, hb);
            if (wb + wComp <= textFieldW - 14) break;
            visBefore.erase(visBefore.begin());
        }
    }

    int drawX = textFieldStart;
    if (!visBefore.empty()) {
        BlitTextRun(canvas.data(), panelW, totalH, drawX, textY, textFieldW, textH + 2,
                    fontRegular_, visBefore, RGB(248, 250, 255), true, adv, h);
        drawX += adv;
    }

    // Live IME composition string with yellow highlight & underline
    if (!imeComp_.empty()) {
        int compStartX = drawX;
        BlitTextRun(canvas.data(), panelW, totalH, drawX, textY, panelW - drawX - 10, textH + 2,
                    fontRegular_, imeComp_, RGB(255, 236, 102), true, adv, h);
        FillRectPremul(canvas.data(), panelW, totalH, compStartX, textY + textH - 2,
                       std::min(adv, panelW - compStartX - 10), 2, 255, 230, 80, 235);
        drawX += adv;
    }

    // Record caret X for native OS IME candidate positioning
    inputCaretOffsetX_ = std::min(drawX, panelW - 12);

    // Blinking caret (500ms period)
    if (((nowMs / 500) % 2) == 0 && drawX < panelW - 8) {
        FillRectPremul(canvas.data(), panelW, totalH, drawX, textY + 1, 2, std::max(fontPx, textH - 3), 255, 240, 96, 245);
    }

    if (!after.empty() && drawX + 3 < panelW - 10) {
        BlitTextRun(canvas.data(), panelW, totalH, drawX + 3, textY, panelW - (drawX + 3) - 10, textH + 2,
                    fontRegular_, after, RGB(248, 250, 255), true, adv, h);
    }

    // 3) Clean footer hint bar (auto-selects text that fits within panelW so it never clips)
    int hintY = yBase + inputBarH;
    if (cfg_.bgOpacity > 0) {
        uint8_t hintBgA = (uint8_t)std::min(cfg_.bgOpacity, 195);
        FillRectPremul(canvas.data(), panelW, totalH, 0, hintY, panelW, hintBarH, 8, 12, 18, hintBgA);
        DrawBorderPremul(canvas.data(), panelW, totalH, 0, hintY, panelW, hintBarH, 48, 66, 86, 130);
    }
    const int hintMaxW = std::max(80, panelW - 20);
    static const wchar_t* const kHintZh[] = {
        L"Enter 发送 · Esc 取消 · Ctrl+V 粘贴 · PgUp/Dn 翻页 · 关框自动屏蔽输入法",
        L"Enter 发送 · Esc 取消 · Ctrl+V 粘贴 · PgUp/Dn 翻页",
        L"Enter 发送 · Esc 取消 · Ctrl+V 粘贴",
        L"Enter 发送 · Esc 取消",
    };
    static const wchar_t* const kHintEn[] = {
        L"Enter Send · Esc Cancel · Ctrl+V Paste · PgUp/Dn Scroll · Auto-IME",
        L"Enter Send · Esc Cancel · Ctrl+V Paste · PgUp/Dn Scroll",
        L"Enter Send · Esc Cancel · Ctrl+V Paste",
        L"Enter Send · Esc Cancel",
    };
    const wchar_t* const* hintList = cfg_.uiEnglish ? kHintEn : kHintZh;
    std::wstring hint = hintList[3];
    for (int hi = 0; hi < 4; ++hi) {
        int hw = 0, hh = 0;
        MeasureTextRun(fontSmall_, hintList[hi], hw, hh);
        if (hw <= hintMaxW) {
            hint = hintList[hi];
            break;
        }
    }
    BlitTextRun(canvas.data(), panelW, totalH, 10, hintY + 3, hintMaxW, hintTextH + 2,
                fontSmall_, hint, cfg_.bgOpacity > 0 ? RGB(168, 188, 210) : RGB(204, 218, 236),
                cfg_.bgOpacity == 0, adv, h);

    UploadDibToTexture(device, inputSurf_, canvas.data(), panelW, totalH);
}

void ChatOverlay::DrawTexturedQuad(IDirect3DDevice9* device, IDirect3DTexture9* tex,
                                   float x, float y, float w, float h, uint8_t alpha) {
    if (!device || !tex || w <= 0.0f || h <= 0.0f || alpha == 0) return;

    // Premultiplied alpha vertex color: scale RGB and A identically by alpha/255
    DWORD col = D3DCOLOR_ARGB(alpha, alpha, alpha, alpha);
    float x0 = x - 0.5f;
    float y0 = y - 0.5f;
    float x1 = x0 + w;
    float y1 = y0 + h;

    OverlayVertex verts[4] = {
        { x0, y0, 0.0f, 1.0f, col, 0.0f, 0.0f },
        { x1, y0, 0.0f, 1.0f, col, 1.0f, 0.0f },
        { x0, y1, 0.0f, 1.0f, col, 0.0f, 1.0f },
        { x1, y1, 0.0f, 1.0f, col, 1.0f, 1.0f },
    };

    device->SetTexture(0, tex);
    device->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, verts, sizeof(OverlayVertex));
}

void ChatOverlay::Render(IDirect3DDevice9* device) {
    if (!device || !cfg_.enabled) return;

    WinLockGuard lk(mutex_);
    if (!initialized_) return;

    const uint64_t nowMs = GetTickCount64();

    // Calculate idle chat fade alpha
    uint8_t chatAlpha = 255;
    if (!inputOpen_ && cfg_.fadeSeconds > 0 && !messages_.empty()) {
        uint64_t elapsed = (nowMs >= lastMessageMs_) ? (nowMs - lastMessageMs_) : 0;
        uint64_t fadeStartMs = (uint64_t)cfg_.fadeSeconds * 1000ULL;
        constexpr uint64_t kFadeDurMs = 1800ULL;
        if (elapsed >= fadeStartMs + kFadeDurMs) {
            chatAlpha = 0;
        } else if (elapsed > fadeStartMs) {
            float t = 1.0f - (float)(elapsed - fadeStartMs) / (float)kFadeDurMs;
            chatAlpha = (uint8_t)std::max(0, std::min(255, (int)(t * 255.0f + 0.5f)));
        }
    }

    if (!inputOpen_ && (messages_.empty() || chatAlpha == 0)) return;

    int viewW = 0;
    int viewH = 0;
    IDirect3DSurface9* backBuf = nullptr;
    if (SUCCEEDED(device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &backBuf)) && backBuf) {
        D3DSURFACE_DESC desc{};
        if (SUCCEEDED(backBuf->GetDesc(&desc))) {
            viewW = (int)desc.Width;
            viewH = (int)desc.Height;
        }
        backBuf->Release();
    }
    if (viewW < 320 || viewH < 240) {
        D3DVIEWPORT9 vp{};
        if (FAILED(device->GetViewport(&vp)) || vp.Width < 320 || vp.Height < 240) return;
        viewW = (int)vp.Width;
        viewH = (int)vp.Height;
    }

    if (viewW != lastViewW_ || viewH != lastViewH_) {
        lastViewW_ = viewW;
        lastViewH_ = viewH;
        chatSurf_.dirty = true;
        inputSurf_.dirty = true;
    }

    EnsureFonts(viewH);

    const int effectivePosX = ComputeAdaptivePosX(viewW, viewH, cfg_.posX, cfg_.autoScaleWidth);
    const int panelW = ComputeAdaptivePanelWidth(viewW, viewH, cfg_.width, cfg_.posX, cfg_.autoScaleWidth);
    if (inputOpen_) {
        uint64_t blinkBucket = nowMs / 500;
        if (blinkBucket != lastRenderBlinkBucket_) {
            lastRenderBlinkBucket_ = blinkBucket;
            inputSurf_.dirty = true;
        }
    }

    if (chatSurf_.dirty && !messages_.empty() && chatAlpha > 0) {
        RasterizeChatPanel(device, panelW, activeFontPx_, nowMs);
    }
    if (inputSurf_.dirty && inputOpen_) {
        RasterizeInputPanel(device, panelW, activeFontPx_, nowMs);
    }

    if (!chatSurf_.texture && !inputSurf_.texture) return;

    // Save ONLY the exact D3D9 pipeline states we modify on the stack and release every COM ref
    // immediately after drawing — ZERO D3DPOOL_DEFAULT stateblock and ZERO retained SWAT4 refs!
    D3DVIEWPORT9 prevVp{};
    const bool hasPrevVp = SUCCEEDED(device->GetViewport(&prevVp));

    IDirect3DVertexShader9* prevVs = nullptr;
    device->GetVertexShader(&prevVs);
    IDirect3DPixelShader9* prevPs = nullptr;
    device->GetPixelShader(&prevPs);
    DWORD prevFvf = 0;
    const bool hasPrevFvf = SUCCEEDED(device->GetFVF(&prevFvf));
    IDirect3DVertexDeclaration9* prevDecl = nullptr;
    device->GetVertexDeclaration(&prevDecl);
    IDirect3DVertexBuffer9* prevVb0 = nullptr;
    UINT prevVb0Off = 0, prevVb0Stride = 0;
    device->GetStreamSource(0, &prevVb0, &prevVb0Off, &prevVb0Stride);
    IDirect3DBaseTexture9* prevTex0 = nullptr;
    device->GetTexture(0, &prevTex0);

    static constexpr D3DRENDERSTATETYPE kSavedRS[] = {
        D3DRS_ZENABLE, D3DRS_ZWRITEENABLE, D3DRS_CULLMODE, D3DRS_LIGHTING,
        D3DRS_FOGENABLE, D3DRS_SCISSORTESTENABLE, D3DRS_STENCILENABLE,
        D3DRS_ALPHATESTENABLE, D3DRS_ALPHABLENDENABLE, D3DRS_SRCBLEND, D3DRS_DESTBLEND,
        D3DRS_SEPARATEALPHABLENDENABLE, D3DRS_SRGBWRITEENABLE, D3DRS_COLORWRITEENABLE,
    };
    DWORD savedRS[sizeof(kSavedRS) / sizeof(kSavedRS[0])] = {};
    for (size_t i = 0; i < sizeof(kSavedRS) / sizeof(kSavedRS[0]); ++i) {
        device->GetRenderState(kSavedRS[i], &savedRS[i]);
    }

    static constexpr struct { DWORD stage; D3DTEXTURESTAGESTATETYPE type; } kSavedTSS[] = {
        { 0, D3DTSS_COLOROP }, { 0, D3DTSS_COLORARG1 }, { 0, D3DTSS_COLORARG2 },
        { 0, D3DTSS_ALPHAOP }, { 0, D3DTSS_ALPHAARG1 }, { 0, D3DTSS_ALPHAARG2 },
        { 1, D3DTSS_COLOROP }, { 1, D3DTSS_ALPHAOP },
    };
    DWORD savedTSS[sizeof(kSavedTSS) / sizeof(kSavedTSS[0])] = {};
    for (size_t i = 0; i < sizeof(kSavedTSS) / sizeof(kSavedTSS[0]); ++i) {
        device->GetTextureStageState(kSavedTSS[i].stage, kSavedTSS[i].type, &savedTSS[i]);
    }

    static constexpr D3DSAMPLERSTATETYPE kSavedSamp[] = {
        D3DSAMP_MINFILTER, D3DSAMP_MAGFILTER, D3DSAMP_MIPFILTER,
        D3DSAMP_ADDRESSU, D3DSAMP_ADDRESSV,
    };
    DWORD savedSamp[sizeof(kSavedSamp) / sizeof(kSavedSamp[0])] = {};
    for (size_t i = 0; i < sizeof(kSavedSamp) / sizeof(kSavedSamp[0]); ++i) {
        device->GetSamplerState(0, kSavedSamp[i], &savedSamp[i]);
    }

    // Ensure full-screen viewport so Optiwand / helmet-cam sub-viewports cannot clip the chat overlay
    D3DVIEWPORT9 fullVp{};
    fullVp.X = 0;
    fullVp.Y = 0;
    fullVp.Width = (DWORD)viewW;
    fullVp.Height = (DWORD)viewH;
    fullVp.MinZ = 0.0f;
    fullVp.MaxZ = 1.0f;
    device->SetViewport(&fullVp);

    // Configure clean 2D premultiplied-alpha D3D9 render pipeline
    device->SetVertexShader(nullptr);
    device->SetPixelShader(nullptr);
    device->SetFVF(kOverlayFvf);
    device->SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
    device->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    device->SetRenderState(D3DRS_LIGHTING, FALSE);
    device->SetRenderState(D3DRS_FOGENABLE, FALSE);
    device->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    device->SetRenderState(D3DRS_STENCILENABLE, FALSE);
    device->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    device->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
    device->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ONE);
    device->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
    device->SetRenderState(D3DRS_SEPARATEALPHABLENDENABLE, FALSE);
    device->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
    device->SetRenderState(D3DRS_COLORWRITEENABLE, 0x0Fu);

    device->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
    device->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    device->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
    device->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_MODULATE);
    device->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
    device->SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
    device->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    device->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
    device->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
    device->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
    device->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
    device->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
    device->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);

    const float anchorBottom = (float)(int)((float)viewH * cfg_.posYRatio + 0.5f);
    const float x = (float)effectivePosX;

    float inputH = inputSurf_.texture ? (float)inputSurf_.height : 0.0f;
    float chatH = chatSurf_.texture ? (float)chatSurf_.height : 0.0f;
    float gap = (inputOpen_ && chatSurf_.texture) ? 6.0f : 0.0f;

    float inputY = std::min((float)viewH - inputH - 12.0f, anchorBottom);
    float chatY = inputOpen_ ? (inputY - gap - chatH) : (anchorBottom - chatH);
    if (chatY < 10.0f) chatY = 10.0f;

    inputScreenX_ = (int)x;
    inputScreenY_ = (int)inputY;
    inputBarBottomY_ = (int)inputY + (inputSurf_.height > 0 ? inputSurf_.height : (regularLineH_ + 22));

    if (chatSurf_.texture && chatAlpha > 0) {
        DrawTexturedQuad(device, chatSurf_.texture, x, chatY, (float)chatSurf_.width, chatH, chatAlpha);
    }
    if (inputSurf_.texture && inputOpen_) {
        DrawTexturedQuad(device, inputSurf_.texture, x, inputY, (float)inputSurf_.width, inputH, 255);
    }

    // Restore exact previous D3D9 states and release all temporary COM references immediately
    for (size_t i = 0; i < sizeof(kSavedSamp) / sizeof(kSavedSamp[0]); ++i) {
        device->SetSamplerState(0, kSavedSamp[i], savedSamp[i]);
    }
    for (size_t i = 0; i < sizeof(kSavedTSS) / sizeof(kSavedTSS[0]); ++i) {
        device->SetTextureStageState(kSavedTSS[i].stage, kSavedTSS[i].type, savedTSS[i]);
    }
    for (size_t i = 0; i < sizeof(kSavedRS) / sizeof(kSavedRS[0]); ++i) {
        device->SetRenderState(kSavedRS[i], savedRS[i]);
    }
    device->SetTexture(0, prevTex0);
    if (prevTex0) prevTex0->Release();
    device->SetStreamSource(0, prevVb0, prevVb0Off, prevVb0Stride);
    if (prevVb0) prevVb0->Release();
    if (hasPrevFvf && prevFvf != 0) {
        device->SetFVF(prevFvf);
    } else if (prevDecl) {
        device->SetVertexDeclaration(prevDecl);
    }
    if (prevDecl) prevDecl->Release();
    device->SetPixelShader(prevPs);
    if (prevPs) prevPs->Release();
    device->SetVertexShader(prevVs);
    if (prevVs) prevVs->Release();
    if (hasPrevVp) {
        device->SetViewport(&prevVp);
    }
}

void ChatOverlay::Tick(uint64_t nowMs) {
    WinLockGuard lk(mutex_);
    // Deferred IME detachment & periodic safety net (runs cleanly outside WM_ACTIVATE / WM_SETFOCUS / Present
    // so Win10 D3D9 Exclusive Fullscreen + Sogou IME focus transitions are never interrupted!).
    if (cfg_.autoDisableIme && !inputOpen_ && hwnd_ && nowMs >= imeDisableNotBeforeMs_ &&
        (pendingDisableIme_ || (nowMs - lastImeCheckMs_) >= 500)) {
        pendingDisableIme_ = false;
        lastImeCheckMs_ = nowMs;
        HIMC cur = ImmGetContext(hwnd_);
        if (cur) {
            ImmReleaseContext(hwnd_, cur);
            DisableImeForWindow(hwnd_);
        }
    }
    auto flushed = decoder_.FlushExpired(nowMs, 5000);
    for (const auto& f : flushed) {
        ChatMessage m;
        m.channel = (ChatChannel)f.channel;
        m.sender = f.sender;
        m.text = f.text;
        m.timestampMs = nowMs;
        messages_.push_back(std::move(m));
        while (messages_.size() > 200) messages_.pop_front();
        lastMessageMs_ = nowMs;
        chatSurf_.dirty = true;
    }
}

void ChatOverlay::PushMessage(ChatChannel ch, const std::wstring& sender, const std::wstring& location, const std::wstring& text) {
    WinLockGuard lk(mutex_);
    const uint64_t nowMs = GetTickCount64();
    ChatMessage m;
    m.channel = ch;
    m.sender = sender;
    m.location = location;
    m.text = text;
    m.timestampMs = nowMs;
    messages_.push_back(std::move(m));
    while (messages_.size() > 200) messages_.pop_front();
    lastMessageMs_ = nowMs;
    if (scrollOffset_ > 0) ++scrollOffset_;
    chatSurf_.dirty = true;
}

bool ChatOverlay::OnIncomingGameMessage(const wchar_t* typeName, const std::wstring& rawMsg) {
    if (!cfg_.enabled || !typeName) return false;

    ChatChannel ch = ChatChannel::Global;
    std::wstring sender;
    std::wstring location;
    std::wstring body;
    bool isChatType = false;
    bool isWebCaption = false;

    if (wcscmp(typeName, L"Say") == 0) {
        isChatType = true;
        ch = ChatChannel::Global;
        size_t tab = rawMsg.find(L'\t');
        if (tab != std::wstring::npos) {
            sender = StripUeMarkup(rawMsg.substr(0, tab));
            body = StripUeMarkup(rawMsg.substr(tab + 1));
        } else {
            body = StripUeMarkup(rawMsg);
        }
    } else if (wcscmp(typeName, L"TeamSay") == 0) {
        isChatType = true;
        ch = ChatChannel::Team;
        size_t tab = rawMsg.find(L'\t');
        if (tab != std::wstring::npos) {
            sender = StripUeMarkup(rawMsg.substr(0, tab));
            body = StripUeMarkup(rawMsg.substr(tab + 1));
        } else {
            body = StripUeMarkup(rawMsg);
        }
    } else if (wcscmp(typeName, L"SayLocalized") == 0 || wcscmp(typeName, L"TeamSayLocalized") == 0) {
        isChatType = true;
        ch = (typeName[0] == L'T') ? ChatChannel::Team : ChatChannel::Global;
        size_t t1 = rawMsg.find(L'\t');
        size_t t2 = (t1 != std::wstring::npos) ? rawMsg.find(L'\t', t1 + 1) : std::wstring::npos;
        if (t1 != std::wstring::npos && t2 != std::wstring::npos) {
            sender = StripUeMarkup(rawMsg.substr(0, t1));
            location = StripUeMarkup(rawMsg.substr(t1 + 1, t2 - t1 - 1));
            body = StripUeMarkup(rawMsg.substr(t2 + 1));
        } else if (t1 != std::wstring::npos) {
            sender = StripUeMarkup(rawMsg.substr(0, t1));
            body = StripUeMarkup(rawMsg.substr(t1 + 1));
        } else {
            body = StripUeMarkup(rawMsg);
        }
    } else if (wcscmp(typeName, L"WebAdminChat") == 0) {
        isChatType = true;
        ch = ChatChannel::Admin;
        size_t tab = rawMsg.find(L'\t');
        if (tab != std::wstring::npos) {
            sender = StripUeMarkup(rawMsg.substr(0, tab));
            body = StripUeMarkup(rawMsg.substr(tab + 1));
        } else {
            sender = L"Admin";
            body = StripUeMarkup(rawMsg);
        }
    } else if (wcscmp(typeName, L"Caption") == 0) {
        // Check Swat4CnLive's [Web] User: Msg broadcast
        if (ParseWebChatCaption(rawMsg, sender, body)) {
            isChatType = true;
            isWebCaption = true;
            ch = ChatChannel::Web;
        } else {
            // Leave non-chat Captions (AMMod idle warnings, server tips, etc.) completely untouched in vanilla UI
            return false;
        }
    } else {
        return false;
    }

    if (!isChatType || body.empty()) return false;

    WinLockGuard lk(mutex_);
    const uint64_t nowMs = GetTickCount64();
    DecodeResult dec = decoder_.Feed(sender, (int)ch, body, nowMs);

    if (dec.wasEncoded) {
        if (dec.readyToDisplay && !dec.text.empty()) {
            ChatMessage m;
            m.channel = ch;
            m.sender = sender;
            m.location = location;
            m.text = dec.text;
            m.timestampMs = nowMs;
            messages_.push_back(std::move(m));
            while (messages_.size() > 200) messages_.pop_front();
            lastMessageMs_ = nowMs;
            chatSurf_.dirty = true;
        }
        // ALWAYS suppress raw ~c:... encoded packets from vanilla SwatChatPanel
        return true;
    }

        // Non-encoded (plain English / vanilla chat)
    if (cfg_.unifiedChat || isWebCaption) {
        ChatMessage m;
        m.channel = ch;
        m.sender = sender;
        m.location = location;
        m.text = body;
        m.timestampMs = nowMs;
        messages_.push_back(std::move(m));
        while (messages_.size() > 200) messages_.pop_front();
        lastMessageMs_ = nowMs;
        chatSurf_.dirty = true;
        return cfg_.suppressVanillaChat;
    }

    return false;
}

bool ChatOverlay::OnGameAddChat(const std::wstring& rawFormattedText, bool isChat, bool alreadyCapturedInBroadcast) {
    WinLockGuard lk(mutex_);
    if (!cfg_.enabled || !cfg_.showGameEvents) return false;
    // Respect UnifiedChat=0: let vanilla SwatChatPanel display plain English player chat
    if (isChat && !cfg_.unifiedChat) return false;

    const uint64_t nowMs = GetTickCount64();
    if (!alreadyCapturedInBroadcast) {
        // Deduplicate direct AddChat calls delivered to multiple SwatChatPanel instances in the same tick
        const bool isNearDup = (rawFormattedText == lastEventRaw_) &&
                               (nowMs >= lastEventMs_) && ((nowMs - lastEventMs_) < 150);
        if (!isNearDup) {
            auto spans = ParseUeRichText(rawFormattedText, 0xE8EEF5u);
            if (!spans.empty()) {
                ChatMessage m;
                m.channel = ChatChannel::Event;
                m.richSpans = std::move(spans);
                m.timestampMs = nowMs;
                messages_.push_back(std::move(m));
                while (messages_.size() > 200) messages_.pop_front();
                lastMessageMs_ = nowMs;
                if (scrollOffset_ > 0) ++scrollOffset_;
                chatSurf_.dirty = true;
                lastEventRaw_ = rawFormattedText;
                lastEventMs_ = nowMs;
                DebugLog("Game event captured via AddChat (isChat=%d, spans=%u, rawLen=%u)",
                         isChat ? 1 : 0, (unsigned)messages_.back().richSpans.size(), (unsigned)rawFormattedText.size());
            }
        }
    }
    return cfg_.suppressVanillaChat;
}

void ChatOverlay::EnableImeForWindow(HWND hwnd) {
    if (!hwnd) return;
    EnsureNotTopmostIfWindowed(hwnd);

    // Re-attach the default system IME/TSF context ONLY while chat input is open (~0.05ms).
    // (WinDrv.dll's IMM32 IAT is shielded so WinDrv never fights us or leaks HIMCs.)
    if (windowed_ && needsImeUiReset_) {
        needsImeUiReset_ = false;
        ImmAssociateContextEx(hwnd, nullptr, 0);
        DebugLog("Reset IME/TSF UI context after Fullscreen->Windowed transition (hwnd=%p)", hwnd);
    }

    ImmAssociateContextEx(hwnd, nullptr, IACE_DEFAULT);
    HIMC cur = ImmGetContext(hwnd);
    if (cur) {
        ImmReleaseContext(hwnd, cur);
        imeSwapped_ = false;
    } else {
        if (!ownedHimc_) {
            ownedHimc_ = ImmCreateContext();
        }
        if (ownedHimc_) {
            savedHimc_ = ImmAssociateContext(hwnd, ownedHimc_);
            imeSwapped_ = true;
        }
    }
    UpdateImeCompositionPosition(hwnd, true);
}

void ChatOverlay::DisableImeForWindow(HWND hwnd) {
    if (!hwnd || inDisableIme_) return;
    inDisableIme_ = true;
    HIMC himc = ImmGetContext(hwnd);
    if (himc) {
        ImmNotifyIME(himc, NI_COMPOSITIONSTR, CPS_CANCEL, 0);
        ImmReleaseContext(hwnd, himc);
        // True OS-level IME disable: prevents Windows 10/11 Microsoft Pinyin TSF from swallowing
        // WASD/T/Y into VK_PROCESSKEY during gameplay, while WinDrv.dll IAT shield prevents leaks!
        ImmAssociateContextEx(hwnd, nullptr, 0);
    }
    inDisableIme_ = false;
}

void ChatOverlay::RestoreImeOnShutdown(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return;
    if (imeSwapped_) {
        ImmAssociateContext(hwnd, savedHimc_);
        savedHimc_ = nullptr;
        imeSwapped_ = false;
    } else if (cfg_.autoDisableIme) {
        ImmAssociateContextEx(hwnd, nullptr, IACE_DEFAULT);
    }
}

void ChatOverlay::UpdateImeCompositionPosition(HWND hwnd, bool force) {
    if (!hwnd || inUpdateImePos_) return;
    const int anchorX = inputScreenX_ + inputCaretOffsetX_;
    const int anchorY = std::max(inputBarBottomY_, inputScreenY_ + regularLineH_ + 16);
    if (!force && anchorX == lastImeAnchorX_ && anchorY == lastImeAnchorY_) return;

    HIMC himc = ImmGetContext(hwnd);
    if (!himc) return;

    inUpdateImePos_ = true;
    lastImeAnchorX_ = anchorX;
    lastImeAnchorY_ = anchorY;

    COMPOSITIONFORM cf{};
    cf.dwStyle = CFS_POINT;
    cf.ptCurrentPos.x = anchorX;
    cf.ptCurrentPos.y = anchorY;
    ImmSetCompositionWindow(himc, &cf);

    CANDIDATEFORM cand{};
    cand.dwIndex = 0;
    cand.dwStyle = CFS_CANDIDATEPOS;
    cand.ptCurrentPos.x = anchorX;
    cand.ptCurrentPos.y = anchorY + 2;
    ImmSetCandidateWindow(himc, &cand);

    ImmReleaseContext(hwnd, himc);
    inUpdateImePos_ = false;
}

void ChatOverlay::RefreshImeCandidates(HIMC himc) {
    imeCandidates_.clear();
    imeCandSelection_ = 0;
    if (!himc) return;
    DWORD bytes = ImmGetCandidateListW(himc, 0, nullptr, 0);
    if (bytes < sizeof(CANDIDATELIST) || bytes > 65536) return;

    std::vector<uint8_t> buf(bytes);
    if (ImmGetCandidateListW(himc, 0, reinterpret_cast<LPCANDIDATELIST>(buf.data()), bytes) == 0) return;

    const CANDIDATELIST* cl = reinterpret_cast<const CANDIDATELIST*>(buf.data());
    DWORD start = cl->dwPageStart;
    DWORD pageSize = cl->dwPageSize ? cl->dwPageSize : 9;
    DWORD end = std::min(cl->dwCount, start + std::min<DWORD>(pageSize, 9));
    for (DWORD i = start; i < end; ++i) {
        DWORD off = cl->dwOffset[i];
        if (off < bytes) {
            const wchar_t* str = reinterpret_cast<const wchar_t*>(buf.data() + off);
            imeCandidates_.emplace_back(str);
        }
    }
    if (cl->dwSelection >= start && cl->dwSelection < end) {
        imeCandSelection_ = (int)(cl->dwSelection - start);
    }
}

void ChatOverlay::OpenInput(bool isGlobal) {
    WinLockGuard lk(mutex_);
    if (!cfg_.enabled) return;
    inputOpen_ = true;
    inputGlobal_ = isGlobal;
    inputText_.clear();
    caretPos_ = 0;
    imeComp_.clear();
    imeCompCaret_ = 0;
    imeCandidates_.clear();
    imeCandSelection_ = 0;
    tsfCandidates_.clear();
    tsfCandSelection_ = 0;
    sentHistoryIdx_ = -1;
    openedAtMs_ = GetTickCount64();
    swallowInitialChar_ = true;
    scrollOffset_ = 0;
    pendingDisableIme_ = false;
    chatSurf_.dirty = true;
    inputSurf_.dirty = true;
    if (hwnd_) {
        // Lazy-install TSF candidate sink only when the player actually opens chat input
        // (avoids activating TSF on the game thread before needed or during Alt+Tab).
        tsfTracker_.Install(&QueryUseInGameCandidateBar, &OnOverlayTsfCandidates);
        EnableImeForWindow(hwnd_);
        // Cancel any stray IME composition triggered by the T/Y chat open key itself
        HIMC himc = ImmGetContext(hwnd_);
        if (himc) {
            ImmNotifyIME(himc, NI_COMPOSITIONSTR, CPS_CANCEL, 0);
            ImmReleaseContext(hwnd_, himc);
        }
    }
    DebugLog("ChatOverlay::OpenInput completed cleanly (global=%d, hwnd=%p)", isGlobal ? 1 : 0, hwnd_);
}

void ChatOverlay::CloseInputFromGame() {
    WinLockGuard lk(mutex_);
    if (!inputOpen_) return;
    CloseInputInternal(false, false, false);
}

bool ChatOverlay::IsInputOpen() const {
    WinLockGuard lk(mutex_);
    return inputOpen_;
}

void ChatOverlay::CloseInputInternal(bool closeVanilla, bool submitText, bool deferImeDisable) {
    std::wstring toSend;
    bool sendGlobal = inputGlobal_;
    if (submitText) {
        toSend = SanitizeInputText(inputText_);
        if (!toSend.empty()) {
            if (sentHistory_.empty() || sentHistory_.front() != toSend) {
                sentHistory_.push_front(toSend);
                while (sentHistory_.size() > 30) sentHistory_.pop_back();
            }
        }
    }

    inputOpen_ = false;
    inputText_.clear();
    caretPos_ = 0;
    imeComp_.clear();
    imeCompCaret_ = 0;
    imeCandidates_.clear();
    imeCandSelection_ = 0;
    tsfCandidates_.clear();
    tsfCandSelection_ = 0;
    sentHistoryIdx_ = -1;
    scrollOffset_ = 0;
    chatSurf_.dirty = true;
    inputSurf_.dirty = true;

    if (hwnd_) {
        if (cfg_.autoDisableIme) {
            if (deferImeDisable) {
                // During WM_KILLFOCUS / WM_ACTIVATE(WA_INACTIVE) / OnLostDevice, NEVER invoke
                // ImmAssociateContextEx synchronously (breaks Win10 Fullscreen Alt+Tab with Sogou IME).
                HIMC himc = ImmGetContext(hwnd_);
                if (himc) {
                    ImmNotifyIME(himc, NI_COMPOSITIONSTR, CPS_CANCEL, 0);
                    ImmReleaseContext(hwnd_, himc);
                }
                ScheduleDeferredDisableIme(windowed_ ? 50ULL : 300ULL);
            } else {
                DisableImeForWindow(hwnd_);
            }
        } else {
            HIMC himc = ImmGetContext(hwnd_);
            if (himc) {
                ImmNotifyIME(himc, NI_COMPOSITIONSTR, CPS_CANCEL, 0);
                ImmReleaseContext(hwnd_, himc);
            }
        }
    }
    if (closeVanilla) {
        RequestCloseVanillaChatEntry();
    }
    if (!toSend.empty()) {
        QueueOutgoingChat(toSend, sendGlobal);
    }
}

void ChatOverlay::InsertTextAtCaret(const std::wstring& s) {
    if (s.empty()) return;
    std::wstring filtered;
    filtered.reserve(s.size());
    for (wchar_t ch : s) {
        if (ch == L'\r' || ch == L'\n' || ch == L'\t') ch = L' ';
        else if (ch < 0x20 || ch == 0x7F) continue;
        filtered.push_back(ch);
    }
    if (filtered.empty()) return;

    // Limit to 110 wide chars (~330 UTF-8 bytes, fits cleanly in 4 wire chunks)
    constexpr size_t kMaxInputChars = 110;
    if (inputText_.size() >= kMaxInputChars) return;
    size_t room = kMaxInputChars - inputText_.size();
    if (filtered.size() > room) filtered.resize(room);

    size_t pos = std::min(caretPos_, inputText_.size());
    inputText_.insert(pos, filtered);
    caretPos_ = pos + filtered.size();
    inputSurf_.dirty = true;
}

void ChatOverlay::PasteClipboard() {
    if (!OpenClipboard(hwnd_)) return;
    HANDLE hData = GetClipboardData(CF_UNICODETEXT);
    if (hData) {
        const wchar_t* txt = static_cast<const wchar_t*>(GlobalLock(hData));
        if (txt) {
            InsertTextAtCaret(txt);
            GlobalUnlock(hData);
        }
    }
    CloseClipboard();
}

void ChatOverlay::CopyAllToClipboard() {
    if (inputText_.empty() || !OpenClipboard(hwnd_)) return;
    EmptyClipboard();
    size_t bytes = (inputText_.size() + 1) * sizeof(wchar_t);
    HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (hg) {
        void* dst = GlobalLock(hg);
        if (dst) {
            std::memcpy(dst, inputText_.c_str(), bytes);
            GlobalUnlock(hg);
            SetClipboardData(CF_UNICODETEXT, hg);
        } else {
            GlobalFree(hg);
        }
    }
    CloseClipboard();
}

bool ChatOverlay::HandleWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, LRESULT& outResult) {
    WinLockGuard lk(mutex_);
    if (!cfg_.enabled) return false;

    if (msg == WM_KILLFOCUS || (msg == WM_ACTIVATE && LOWORD(wParam) == WA_INACTIVE)) {
        if (inputOpen_) {
            CloseInputInternal(true, false, true);
        }
        return false;
    }

    if (!inputOpen_) {
        // While not typing in chat, NEVER call ImmAssociateContextEx synchronously inside
        // WM_ACTIVATE / WM_SETFOCUS / WM_IME_SETCONTEXT / WM_IME_NOTIFY! Doing so before
        // d3d9!FocusWndProc restores exclusive fullscreen triggers Sogou IME UI popups and
        // stalls Win10 D3D9 fullscreen presentation after Alt+Tab. Instead, let Win32/d3d9/IME
        // finish the focus transition untouched and detach any re-attached HIMC cleanly in Tick().
        if (cfg_.autoDisableIme) {
            if (msg == WM_SETFOCUS || (msg == WM_ACTIVATE && LOWORD(wParam) != WA_INACTIVE)) {
                ScheduleDeferredDisableIme(windowed_ ? 50ULL : 300ULL);
            } else if (msg == WM_IME_SETCONTEXT) {
                if (wParam != 0) {
                    ScheduleDeferredDisableIme(windowed_ ? 50ULL : 300ULL);
                }
                return false;
            } else if (msg == WM_IME_STARTCOMPOSITION || msg == WM_IME_COMPOSITION) {
                ScheduleDeferredDisableIme(0ULL);
                outResult = 0;
                return true;
            }
        }
        return false;
    }

    switch (msg) {
        case WM_IME_SETCONTEXT: {
            UpdateImeCompositionPosition(hwnd);
            if (!wParam) {
                outResult = DefWindowProcW(hwnd, msg, wParam, 0);
                return true;
            }
            // NEVER strip ISC_SHOWUIALLCANDIDATEWINDOW even in Fullscreen (clearing it wedges Default IME
            // when switching Fullscreen -> Windowed!). Hide only the legacy white GDI composition tooltip;
            // TSF BeginUIElement cleanly handles per-element OS popup suppression when our D3D9 bar renders.
            lParam = (lParam & ~(LPARAM)ISC_SHOWUICOMPOSITIONWINDOW) | (LPARAM)ISC_SHOWUIALLCANDIDATEWINDOW;
            outResult = DefWindowProcW(hwnd, msg, wParam, lParam);
            return true;
        }

        case WM_IME_STARTCOMPOSITION: {
            UpdateImeCompositionPosition(hwnd);
            imeComp_.clear();
            imeCompCaret_ = 0;
            inputSurf_.dirty = true;
            outResult = 0;
            return true;
        }

        case WM_IME_COMPOSITION: {
            HIMC himc = ImmGetContext(hwnd);
            if (himc) {
                if (lParam & GCS_RESULTSTR) {
                    LONG bytes = ImmGetCompositionStringW(himc, GCS_RESULTSTR, nullptr, 0);
                    if (bytes > 0 && bytes < 8192) {
                        std::wstring committed((size_t)bytes / sizeof(wchar_t), L'\0');
                        ImmGetCompositionStringW(himc, GCS_RESULTSTR, &committed[0], (DWORD)bytes);
                        InsertTextAtCaret(committed);
                    }
                    imeComp_.clear();
                    imeCompCaret_ = 0;
                    imeCandidates_.clear();
                    tsfCandidates_.clear();
                }
                if (lParam & GCS_COMPSTR) {
                    LONG bytes = ImmGetCompositionStringW(himc, GCS_COMPSTR, nullptr, 0);
                    if (bytes > 0 && bytes < 4096) {
                        imeComp_.assign((size_t)bytes / sizeof(wchar_t), L'\0');
                        ImmGetCompositionStringW(himc, GCS_COMPSTR, &imeComp_[0], (DWORD)bytes);
                    } else {
                        imeComp_.clear();
                    }
                }
                if (lParam & GCS_CURSORPOS) {
                    imeCompCaret_ = (int)ImmGetCompositionStringW(himc, GCS_CURSORPOS, nullptr, 0);
                }
                RefreshImeCandidates(himc);
                ImmReleaseContext(hwnd, himc);
            }
            UpdateImeCompositionPosition(hwnd);
            inputSurf_.dirty = true;
            // Return 0 (we render inline composition ourselves; suppresses duplicate legacy white GDI box)
            outResult = 0;
            return true;
        }

        case WM_IME_ENDCOMPOSITION: {
            imeComp_.clear();
            imeCompCaret_ = 0;
            imeCandidates_.clear();
            tsfCandidates_.clear();
            inputSurf_.dirty = true;
            outResult = 0;
            return true;
        }

        case WM_IME_NOTIFY: {
            if (wParam == IMN_OPENCANDIDATE || wParam == IMN_CHANGECANDIDATE) {
                HIMC himc = ImmGetContext(hwnd);
                if (himc) {
                    RefreshImeCandidates(himc);
                    ImmReleaseContext(hwnd, himc);
                }
                UpdateImeCompositionPosition(hwnd);
                inputSurf_.dirty = true;
            } else if (wParam == IMN_CLOSECANDIDATE) {
                imeCandidates_.clear();
                inputSurf_.dirty = true;
            }
            // Always forward WM_IME_NOTIFY (including IMN_PRIVATE / IMN_CLOSECANDIDATE / IMN_SETOPENSTATUS)
            // to DefWindowProcW in BOTH Fullscreen and Windowed so Default IME / CUAS never wedges!
            outResult = DefWindowProcW(hwnd, msg, wParam, lParam);
            return true;
        }

        case WM_IME_CHAR: {
            // Already handled via GCS_RESULTSTR in WM_IME_COMPOSITION; swallow to avoid double-insert
            outResult = 0;
            return true;
        }

        case WM_UNICHAR: {
            if (wParam == UNICODE_NOCHAR) {
                outResult = TRUE;
                return true;
            }
            uint32_t cp = (uint32_t)wParam;
            if (cp >= 0x20 && cp <= 0x10FFFF) {
                std::wstring s;
                if (cp <= 0xFFFF) {
                    s.push_back((wchar_t)cp);
                } else {
                    cp -= 0x10000;
                    s.push_back((wchar_t)(0xD800 + (cp >> 10)));
                    s.push_back((wchar_t)(0xDC00 + (cp & 0x3FF)));
                }
                InsertTextAtCaret(s);
            }
            outResult = 0;
            return true;
        }

        case WM_CHAR: {
            if (swallowInitialChar_) {
                swallowInitialChar_ = false;
                if ((GetTickCount64() - openedAtMs_) < 120) {
                    outResult = 0;
                    return true;
                }
            }
            wchar_t ch = (wchar_t)wParam;
            if (ch >= 0x20 && ch != 0x7F) {
                std::wstring s(1, ch);
                InsertTextAtCaret(s);
            }
            outResult = 0;
            return true;
        }

        case WM_KEYDOWN:
        case WM_SYSKEYDOWN: {
            const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            if (swallowInitialChar_ && (GetTickCount64() - openedAtMs_) >= 120) {
                swallowInitialChar_ = false;
            }

            // While IME composition or candidate list is actively open, let IME process editing/selection keys cleanly
            if ((!imeComp_.empty() || !tsfCandidates_.empty() || !imeCandidates_.empty()) && wParam != VK_ESCAPE) {
                outResult = DefWindowProcW(hwnd, msg, wParam, lParam);
                return true;
            }

            if (wParam == VK_RETURN) {
                CloseInputInternal(true, true);
                outResult = 0;
                return true;
            }
            if (wParam == VK_ESCAPE) {
                CloseInputInternal(true, false);
                outResult = 0;
                return true;
            }
            if (wParam == VK_BACK) {
                if (caretPos_ > 0 && caretPos_ <= inputText_.size()) {
                    inputText_.erase(caretPos_ - 1, 1);
                    --caretPos_;
                    inputSurf_.dirty = true;
                }
                outResult = 0;
                return true;
            }
            if (wParam == VK_DELETE) {
                if (caretPos_ < inputText_.size()) {
                    inputText_.erase(caretPos_, 1);
                    inputSurf_.dirty = true;
                }
                outResult = 0;
                return true;
            }
            if (wParam == VK_LEFT) {
                if (caretPos_ > 0) { --caretPos_; inputSurf_.dirty = true; }
                outResult = 0;
                return true;
            }
            if (wParam == VK_RIGHT) {
                if (caretPos_ < inputText_.size()) { ++caretPos_; inputSurf_.dirty = true; }
                outResult = 0;
                return true;
            }
            if (wParam == VK_HOME) {
                caretPos_ = 0;
                inputSurf_.dirty = true;
                outResult = 0;
                return true;
            }
            if (wParam == VK_END) {
                caretPos_ = inputText_.size();
                inputSurf_.dirty = true;
                outResult = 0;
                return true;
            }
            if (wParam == VK_UP) {
                if (!sentHistory_.empty()) {
                    sentHistoryIdx_ = std::min((int)sentHistory_.size() - 1, sentHistoryIdx_ + 1);
                    inputText_ = sentHistory_[(size_t)sentHistoryIdx_];
                    caretPos_ = inputText_.size();
                    inputSurf_.dirty = true;
                }
                outResult = 0;
                return true;
            }
            if (wParam == VK_DOWN) {
                if (sentHistoryIdx_ > 0) {
                    --sentHistoryIdx_;
                    inputText_ = sentHistory_[(size_t)sentHistoryIdx_];
                } else {
                    sentHistoryIdx_ = -1;
                    inputText_.clear();
                }
                caretPos_ = inputText_.size();
                inputSurf_.dirty = true;
                outResult = 0;
                return true;
            }
            if (wParam == VK_PRIOR) { // PageUp
                scrollOffset_ += 3;
                chatSurf_.dirty = true;
                outResult = 0;
                return true;
            }
            if (wParam == VK_NEXT) { // PageDown
                scrollOffset_ = std::max(0, scrollOffset_ - 3);
                chatSurf_.dirty = true;
                outResult = 0;
                return true;
            }
            if (ctrl && (wParam == 'V' || wParam == 'v')) {
                PasteClipboard();
                outResult = 0;
                return true;
            }
            if (ctrl && (wParam == 'C' || wParam == 'c')) {
                CopyAllToClipboard();
                outResult = 0;
                return true;
            }
            if (ctrl && (wParam == 'X' || wParam == 'x')) {
                CopyAllToClipboard();
                inputText_.clear();
                caretPos_ = 0;
                inputSurf_.dirty = true;
                outResult = 0;
                return true;
            }
            if (ctrl && (wParam == 'A' || wParam == 'a')) {
                caretPos_ = inputText_.size();
                inputSurf_.dirty = true;
                outResult = 0;
                return true;
            }
            // Let Windows TranslateMessage convert printable keys to WM_CHAR/IME, but block WinDrv from seeing WM_KEYDOWN!
            outResult = DefWindowProcW(hwnd, msg, wParam, lParam);
            return true;
        }

        case WM_KEYUP:
        case WM_SYSKEYUP: {
            outResult = 0;
            return true;
        }

        case WM_MOUSEWHEEL: {
            int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            if (delta > 0) scrollOffset_ += 2;
            else scrollOffset_ = std::max(0, scrollOffset_ - 2);
            chatSurf_.dirty = true;
            outResult = 0;
            return true;
        }

        default:
            return false;
    }
}

} // namespace swat4chat
