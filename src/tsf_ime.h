#pragma once

#include <windows.h>
#include <string>
#include <vector>

namespace swat4chat {

// Lightweight TSF (Text Services Framework) ITfUIElementSink reader.
// Works on Windows Vista / 7 / 8 / 10 / 11 (uses standard ole32 + msctf COM).
// Activates with TF_TMAE_UIELEMENTENABLEDONLY so IMM32 WM_IME_COMPOSITION keeps working
// while Windows 10/11 Microsoft Pinyin & other TSF IMEs push live candidate lists to our D3D9 bar.
class TsfCandidateTracker {
public:
    // Returns true if the overlay should suppress the OS candidate popup and draw its own D3D9 bar
    // (used in exclusive Fullscreen AND after returning from Fullscreen to Windowed where Win11
    // TextInputHost.exe often stops showing over D3D9 windows).
    using UseInGameBarFn = bool (*)();
    using OnCandidatesFn = void (*)(const std::vector<std::wstring>& candidates, int selection);

    TsfCandidateTracker() = default;
    ~TsfCandidateTracker();

    TsfCandidateTracker(const TsfCandidateTracker&) = delete;
    TsfCandidateTracker& operator=(const TsfCandidateTracker&) = delete;

    // Must be called on the game UI thread (where WndProc runs). Safe to call repeatedly.
    bool Install(UseInGameBarFn useInGameBar, OnCandidatesFn onCandidates);
    void Uninstall();

private:
    struct Impl;
    Impl* impl_ = nullptr;
};

} // namespace swat4chat
