# Menu bar backends

The engine owns `guiMain->nativeMenuBar`. `PLATFORM_UpdateMenus()` creates it
during startup, after `GUI_Init()` and before `MT_PostInit()`. An app chooses
the backend in `MT_PreInit()`:

    SYS_SetMenuBarMode(EMTMenuBarMode::ImGui);

| Mode | macOS | Windows | Linux |
|---|---|---|---|
| `Native` (default) | `CMTNativeMenuBarMacOS`; none when headless | `CMTNativeMenuBarWin32` | `CMTNativeMenuBarImGui` |
| `ImGui` | `CMTNativeMenuBarImGui` (SDL's app menu stays) | `CMTNativeMenuBarImGui`, no HMENU | `CMTNativeMenuBarImGui` |
| `None` | no bar | no bar | no bar |

Rules:

- Never call `guiMain->SetNativeMenuBar()` from an app. Replacing the bar leaks
  the old one, and on Windows its HMENU stays attached to the window.
- `Native` on headless macOS leaves `nativeMenuBar` null. Check before use.
- Only the native macOS bar dispatches shortcuts. The ImGui and Win32 backends
  only display the shortcut text, so register shortcuts in the keyboard-shortcut
  system. Even on macOS the navigation and editing keys are display-only: the
  arrows, Home/End, Page Up/Down, Return, keypad Enter, Tab, Escape and forward
  Delete. Their glyph is installed only while a menu is being tracked (open on
  screen) and removed when the last menu closes, so while the menus are closed
  AppKit has nothing to match and the key arrives as a normal key event
  (auto-repeat included) and text fields keep it. A permanent key equivalent
  is not an option: AppKit's main-menu route matches it without asking the
  submenu (`MTKeyMenu`'s veto never runs), fires it on every auto-repeat and
  throttles those repeats by sleeping the main thread -- holding Down rendered
  0-1 frames a second (measured 2026-10-20).
- While any native menu is tracked (macOS) or Windows runs its menu/move/size
  modal loop, the engine keeps rendering through `VID_RenderModalFrame()`
  (see `VID_Main.h`): `VID_Render()` only, no event pump, no
  `GUI_PostRenderEndFrame()`, so `MT_PostRenderEndFrame()` -- where menus are
  mutated -- waits until the loop ends. `MT_Render()` runs; check
  `VID_IsModalFrame()` there to skip work that needs an ordinary frame.
- On macOS, `SetEnabled` is honoured: menus are created with
  `autoenablesItems` off. A disabled item does not fire its key equivalent, so
  that key reaches the app.
- Mutate menus from `MT_PostRenderEndFrame()`, never from `MT_Render()`.
- `MT_MenuBarKindFor(mode, headless)` is the mapping in the table above; every
  platform's `PLATFORM_UpdateMenus()` switches on it.
- `CTestMenuBarMode` checks the mapping for every mode, then checks that the
  created bar matches the host's mode, the tracking-session transitions, the
  modal-frame refusals and (macOS, headless) the tracking timer and glyph
  switch in the real run-loop modes. Every host can register it.
