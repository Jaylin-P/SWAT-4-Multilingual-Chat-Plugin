#pragma once

#include <string>

namespace swat4chat {

struct PluginConfig {
    bool enabled = true;
#ifdef SWAT4CHAT_LANG_EN
    bool uiEnglish = true;
    std::wstring fontName = L"Segoe UI";
#else
    bool uiEnglish = false;
    std::wstring fontName = L"Microsoft YaHei UI";
#endif
    int fontSize = 18;            // Base height in pixels (auto-scaled lightly at very low/high res if AutoScaleFont=1)
    bool autoScaleFont = true;
    bool unifiedChat = true;      // 1 = render all player chat (EN + CJK + Web) in unified overlay; 0 = only encoded/multilingual
    bool showGameEvents = true;   // 1 = also display in-game event broadcasts (kills/arrests/joins/votes/notices) in overlay
    bool suppressVanillaChat = true; // 1 = hide intercepted chat/event lines from vanilla SwatChatPanel (prevents duplicate lines)
    int posX = 24;                // Left margin in pixels (at 1920px reference width)
    float posYRatio = 0.72f;      // Bottom anchor of chat panel as ratio of viewport height (0.15..0.92)
    int width = 560;              // Base panel width in pixels at 1920px reference width
    bool autoScaleWidth = true;   // 1 = automatically adapt panel width & left margin to game resolution; 0 = fixed pixels
    int maxVisibleLines = 9;      // Visible wrapped rows at once
    int fadeSeconds = 8;          // Seconds before idle chat fades out (0 = never fade)
    int bgOpacity = 0;            // Input & active panel background alpha (0..255; 0 = fully transparent backdrop)
    bool autoDisableIme = true;   // 1 = disable OS IME during gameplay and only enable while chat input is open
    std::wstring chainD3D9;       // Optional DLL to chain-load (legacy)
    bool debugLog = false;        // 1 = write Swat4CnChat.log next to dinput8.dll
};

// Module directory (folder containing our dinput8.dll)
std::wstring GetPluginDir();

// Load Swat4CnChat.ini from plugin dir (creates default INI if absent).
PluginConfig LoadPluginConfig();

// Debug logger (no-op unless debugLog=true).
void SetDebugLogEnabled(bool enabled);
void DebugLog(const char* fmt, ...);

} // namespace swat4chat
