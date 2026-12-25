// ../MTEngineSDL/src/Engine/GUI/CMTNativeMenuBar.h
#ifndef _CMT_NATIVE_MENU_BAR_H_
#define _CMT_NATIVE_MENU_BAR_H_

#include <functional>
#include <string>
#include <vector>
#include <cstdint>

class CSlrKeyboardShortcut;
class CMTMenu;
class CMTNativeMenuBar;

class CMTMenuItem
{
public:
    virtual ~CMTMenuItem() = default;
    virtual void SetLabel(const char *label) = 0;
    virtual void SetEnabled(bool enabled) = 0;
    virtual void SetChecked(bool checked) = 0;
    virtual void SetVisible(bool visible) = 0;

    bool isSeparator = false;
};

class CMTMenu
{
public:
    std::string label;

    virtual ~CMTMenu() = default;
    virtual CMTMenuItem *AddItem(const char *label,
                                  std::function<void()> action,
                                  CSlrKeyboardShortcut *shortcut = nullptr) = 0;
    virtual CMTMenuItem *AddSeparator() = 0;
    virtual CMTMenu     *AddSubMenu(const char *label) = 0;
    virtual void         RemoveItem(CMTMenuItem *item) = 0;
    virtual void         RemoveAllItems() = 0;
};

class CMTNativeMenuBar
{
public:
    virtual ~CMTNativeMenuBar() = default;
    virtual CMTMenu *AddMenu(const char *label) = 0;
    virtual void     RemoveMenu(CMTMenu *menu) = 0;
    virtual bool     IsNative() const = 0;
    virtual void     RenderFrame() {}
    virtual void     HandlePlatformEvent(void *platformEventData) {}

    // On some platforms (macOS) the OS native menu fires a menu item's key
    // equivalent directly, while SDL ALSO delivers the same keystroke as a
    // normal key event — running the bound action twice (a toggle nets to
    // nothing; an idempotent action silently runs twice). The event pump calls
    // this for each SDL key-down: return true (consuming the record) when the
    // native menu already handled this exact key as a key equivalent, so the
    // caller skips its in-app key routing. Menu bars that do not auto-dispatch
    // key equivalents (ImGui display-only, Win32 text-only accelerators) keep
    // the default and never suppress.
    virtual bool WasKeyHandledByNativeMenu(unsigned int sdlKeyCode,
                                           bool shift, bool alt,
                                           bool control, bool super) { return false; }
};

// --- Native menu tracking sessions -------------------------------------------
// Which menus are being tracked right now (macOS posts NSMenuDidBegin/
// EndTrackingNotification per menu). Only the two transitions matter: the
// first menu to open starts the session (the modal-frame timer, the display-
// only key glyphs), the last to close ends it. Duplicate or unknown
// notifications are no-ops, so a stray one can never strand the session or
// start a second one. Pure; tested by CTestMenuBarMode.
class CMTNativeMenuTrackingState
{
public:
    // True when this open starts the session.
    bool Open(uintptr_t menu)
    {
        for (uintptr_t m : open)
            if (m == menu)
                return false;
        open.push_back(menu);
        return open.size() == 1;
    }
    // True when this close ends the session.
    bool Close(uintptr_t menu)
    {
        for (size_t i = 0; i < open.size(); ++i)
            if (open[i] == menu)
            {
                open.erase(open.begin() + (long)i);
                return open.empty();
            }
        return false;
    }
    bool IsTracking() const { return !open.empty(); }
    void Reset() { open.clear(); }
private:
    std::vector<uintptr_t> open;
};

#if defined(MACOS)
// The macOS native-menu tracking machinery, exercised headless (no menu bar is
// built when headless): opens a session for a scratch menu holding one item
// bound to plain Down, runs the main run loop in NSEventTrackingRunLoopMode and
// then in the default mode, closes the session. The modal-frame tick is
// replaced by a counter for the duration. CMTNativeMenuBarMacOS.mm.
struct MTMacOSMenuTrackingProbe
{
    bool glyphAbsentBefore  = false;  // Down is not a live key equivalent while closed
    bool glyphShownDuring   = false;  // ... and is shown while a menu is open
    bool glyphClearedAfter  = false;
    int  ticksTracking      = 0;      // timer ticks in NSEventTrackingRunLoopMode
    int  ticksDefaultMode   = 0;      // must stay 0: the timer lives in tracking mode only
    int  ticksAfterClose    = 0;      // must stay 0: the timer is gone
};
MTMacOSMenuTrackingProbe MT_MacOSProbeMenuTracking(double trackingSeconds);
#endif

// --- Which menu bar the engine creates ---------------------------------------
// PLATFORM_UpdateMenus() runs before MT_PostInit() and creates the bar. An app
// that wants a different backend sets the mode in MT_PreInit(); nothing else
// may create or replace guiMain->nativeMenuBar (replacing it leaks the old bar,
// and on Windows leaves its HMENU attached to the window). See docs/menu-bar.md.
//
//   Native  macOS: native NSMenu (none when headless); Windows: Win32 HMENU;
//           Linux: ImGui. The default; existing apps are unchanged.
//   ImGui   CMTNativeMenuBarImGui on every platform, headless included.
//   None    no bar; guiMain->nativeMenuBar stays null. For apps that draw
//           ImGui::BeginMainMenuBar() themselves.
enum class EMTMenuBarMode { Native, ImGui, None };

inline EMTMenuBarMode &MT_MenuBarModeStorage()
{
	static EMTMenuBarMode mode = EMTMenuBarMode::Native;
	return mode;
}

inline void SYS_SetMenuBarMode(EMTMenuBarMode mode) { MT_MenuBarModeStorage() = mode; }
inline EMTMenuBarMode SYS_GetMenuBarMode() { return MT_MenuBarModeStorage(); }

// What a mode yields on this platform. The ONE mapping: every PLATFORM_UpdateMenus()
// switches on it, and CTestMenuBarMode checks it for every mode. Pure, no state.
enum class EMTMenuBarKind { None, ImGui, Native };

inline EMTMenuBarKind MT_MenuBarKindFor(EMTMenuBarMode mode, bool headless)
{
	switch (mode)
	{
		case EMTMenuBarMode::None:  return EMTMenuBarKind::None;
		case EMTMenuBarMode::ImGui: return EMTMenuBarKind::ImGui;
		case EMTMenuBarMode::Native:
#if defined(LINUX)
			return EMTMenuBarKind::ImGui;     // no native backend on Linux
#elif defined(MACOS)
			return headless ? EMTMenuBarKind::None : EMTMenuBarKind::Native;
#else
			return EMTMenuBarKind::Native;    // Windows: unchanged from before the mode existed
#endif
	}
	return EMTMenuBarKind::None;
}

#endif
