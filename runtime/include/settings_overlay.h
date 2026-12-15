#pragma once

#include <aurora/aurora.h>
#include <aurora/event.h>

namespace settings_overlay {
// Apply persistent controller settings once Aurora has discovered host devices.
void InitializeRuntimeSettings() noexcept;
// Draw the F10 settings bar before each Aurora present.
void HandleEvents(const AuroraEvent* events) noexcept;
void Draw() noexcept;
bool StartupScreenVisible() noexcept;
void NotifyStrapInputAccepted() noexcept;
void AdvancePresentedFrame() noexcept;
// Put host controllers back to a neutral state before the process ends.
void ReleaseControllers() noexcept;
#if defined(MKW_KAIHEN)
// Once a frame, before Aurora's events: the game's window follows the console's screen when it
// docks or undocks, and the menus scale with it.
void FollowConsoleDisplay() noexcept;
#if defined(HBX_SWITCH2)
// Leaves the game the way the port menu's Return to launcher does (kaiHEN: back to hbmenu).
[[noreturn]] void ConsoleReturnNow() noexcept;
#endif
#endif
} // namespace settings_overlay
