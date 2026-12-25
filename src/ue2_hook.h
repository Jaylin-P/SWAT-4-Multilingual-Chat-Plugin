#pragma once

#include <windows.h>
#include <cstdint>
#include <string>

namespace swat4chat {

// Install hooks into Core.dll (UObject::ProcessInternal) and Engine.dll (UViewport::Exec).
// Safe to call multiple times; idempotent once installed.
bool InstallUe2Hooks(bool installWinDrvImeShield);

// Uninstall hooks on DLL detach.
void UninstallUe2Hooks();

// Enable/disable WinDrv.dll IMM32 IAT shield (prevents WinDrv "Creating IME context." leak loop when AutoDisableIme=1).
void SetWinDrvImeShieldEnabled(bool enabled);

// Queue outgoing chat text (may split into 1..4 chunks); flushed safely on the game thread in FlushPendingGameActions().
void QueueOutgoingChat(const std::wstring& userText, bool isGlobal);

// Request closing the active vanilla SwatChatPanel entry safely on the game thread.
void RequestCloseVanillaChatEntry();

// Must be called once per frame on the main game thread (e.g. inside IDirect3DDevice9::Present).
void FlushPendingGameActions();

// True if UE2 hooks are active and capturing game chat.
bool AreUe2HooksActive();

} // namespace swat4chat
