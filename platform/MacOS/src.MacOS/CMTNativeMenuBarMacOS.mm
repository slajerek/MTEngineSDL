#include "CMTNativeMenuBarMacOS.h"
#include "DBG_Log.h"
#include <SDL3/SDL.h>
#include "VID_Main.h"

// One-slot record of the last menu item fired via its key equivalent. AppKit
// dispatches the NSMenuItem action during SDL's Cocoa event pump; SDL then also
// delivers the same key as an SDL_EVENT_KEY_DOWN. CMTNativeMenuBarMacOS::
// WasKeyHandledByNativeMenu() reads this so the pump can drop that duplicate,
// preventing the bound action from firing twice. Main/UI-thread access only.
struct MTMenuKeyEquivalentRecord
{
    bool pending = false;
    int  keyCode = 0;
    bool shift = false, alt = false, control = false, super = false;
};
static MTMenuKeyEquivalentRecord sLastMenuKeyEquivalent;

// Obj-C action target — one shared instance per menu bar dispatches all clicks
@interface CMTMenuActionTarget : NSObject
- (void)menuItemFired:(NSMenuItem *)sender;
@end

@implementation CMTMenuActionTarget
- (void)menuItemFired:(NSMenuItem *)sender
{
    CMTMenuItemMacOS *item = (CMTMenuItemMacOS *)[[sender representedObject] pointerValue];
    if (!item || !item->action)
        return;

    // Record when the item was triggered by its key equivalent (a keyDown) as
    // opposed to a mouse click, so the SDL event pump skips re-dispatching that
    // same keystroke to the in-app key router. Without this the action fires
    // twice on macOS (native menu + SDL). Mouse clicks don't produce a matching
    // SDL_EVENT_KEY_DOWN, so we must not arm the record for them.
    NSEvent *cur = [NSApp currentEvent];
    if (cur && [cur type] == NSEventTypeKeyDown && item->shortcut)
    {
        sLastMenuKeyEquivalent.pending = true;
        sLastMenuKeyEquivalent.keyCode = item->shortcut->keyCode;
        sLastMenuKeyEquivalent.shift   = item->shortcut->isShift;
        sLastMenuKeyEquivalent.alt     = item->shortcut->isAlt;
        sLastMenuKeyEquivalent.control = item->shortcut->isControl;
        sLastMenuKeyEquivalent.super   = item->shortcut->isSuper;
    }

    item->action();
}
@end

// NSMenuItem.target is @property(weak), so the action target must be held
// by a strong owner independent of any C++ class member (which is __unsafe_unretained
// under ARC in C++ objects). A file-scope static is always __strong under ARC.
static CMTMenuActionTarget *sSharedActionTarget = nil;

// Navigation and editing keys -- arrows, Home/End, Page Up/Down, Return,
// keypad Enter, Tab, Escape, forward Delete -- are DISPLAY-ONLY: the item shows
// the key right-aligned like any other shortcut, but the menu never fires on
// it and the key reaches the app as a normal SDL key event.
//
// They are display-only by NOT BEING a key equivalent while the menus are
// closed. The glyph is installed when a menu starts tracking and removed when
// the last one closes (MTMenuTracking_* below), so it is there whenever the
// user can see it and absent whenever AppKit routes a keystroke. Measured on
// macOS 15, 2026-10-20, with the glyph installed permanently:
//  - routeKeyEquivalent -> -[NSMenu performKeyEquivalent:] on the MAIN menu
//    matched plain Down straight to the item (_performKeyEquivalentForItemAtIndex)
//    without asking the submenu, so a performKeyEquivalent: veto in the
//    submenu never ran;
//  - the item then fired on every auto-repeat, and AppKit throttles repeated
//    menu-item invocations by SLEEPING the main thread
//    (NSMENU_IS_THROTTLING_REPEATED_MENU_ITEM_INVOCATIONS -> usleep). Holding
//    Down rendered 0-1 frames a second until the key was released, and the
//    app saw taps instead of a held key.
// While a menu is open, Down/Up/Return/Escape drive the menu itself, so the
// glyph does not compete with the app there.
static bool NSKeyEquivalentIsDisplayOnly(unichar ch)
{
    switch (ch)
    {
        case NSUpArrowFunctionKey:   case NSDownArrowFunctionKey:
        case NSLeftArrowFunctionKey: case NSRightArrowFunctionKey:
        case NSHomeFunctionKey:      case NSEndFunctionKey:
        case NSPageUpFunctionKey:    case NSPageDownFunctionKey:
        case NSCarriageReturnCharacter: case NSEnterCharacter:
        case NSTabCharacter:         case 0x1B /* Escape */:
        case NSDeleteFunctionKey:
            return true;
        default:
            return false;
    }
}

// Every menu the bar creates is an MTKeyMenu. It differs from NSMenu in two
// ways:
//  - autoenablesItems is OFF. With AppKit's default (ON), every item whose
//    target answers its action is re-enabled on each update, so
//    CMTMenuItem::SetEnabled(false) was a silent no-op on macOS (measured:
//    setEnabled:NO reads back YES after [menu update]).
//  - performKeyEquivalent: declines the display-only keys. A backstop only:
//    the main-menu route above does not reach it, which is why those keys are
//    not key equivalents at all while the menus are closed.
@interface MTKeyMenu : NSMenu
@end

@implementation MTKeyMenu
- (instancetype)initWithTitle:(NSString *)title
{
    self = [super initWithTitle:title];
    if (self)
        [self setAutoenablesItems:NO];
    return self;
}
- (BOOL)performKeyEquivalent:(NSEvent *)event
{
    NSString *chars = [event charactersIgnoringModifiers];
    if ([chars length] == 1 && NSKeyEquivalentIsDisplayOnly([chars characterAtIndex:0]))
        return NO;
    return [super performKeyEquivalent:event];
}
@end

// --- Menu tracking -----------------------------------------------------------
// While a menu is tracked, [NSApp sendEvent:] runs AppKit's own loop and
// VID_RenderLoop() is stuck behind it, so nothing renders (video stops). One
// timer, in NSEventTrackingRunLoopMode ONLY (it must not add frames to the
// ordinary loop), renders modal frames for the session's lifetime -- see
// VID_RenderModalFrame. The session also installs the display-only glyphs.
// Main thread only.
static CMTNativeMenuTrackingState sMenuTracking;
static NSTimer *sMenuTrackingTimer = nil;
static id sMenuTrackingBeginObserver = nil;
static id sMenuTrackingEndObserver = nil;
static std::vector<CMTMenuItemMacOS *> sDisplayOnlyItems;

static void MTMenuTracking_DefaultTick() { VID_RenderModalFrame(); }
static void (*sMenuTrackingTick)() = MTMenuTracking_DefaultTick;

static void MTMenuTracking_ApplyGlyphs(bool show)
{
    for (CMTMenuItemMacOS *item : sDisplayOnlyItems)
        if (item->nsItem)
            [item->nsItem setKeyEquivalent:(show ? item->trackingKeyEquivalent : @"")];
}

static void MTMenuTracking_Stop()
{
    [sMenuTrackingTimer invalidate];
    sMenuTrackingTimer = nil;
    MTMenuTracking_ApplyGlyphs(false);
}

static void MTMenuTracking_Begin(NSMenu *menu)
{
    if (!sMenuTracking.Open((uintptr_t)(__bridge void *)menu))
        return;
    MTMenuTracking_ApplyGlyphs(true);
    double fps = VID_GetTargetFPS();
    if (!(fps >= 30.0)) fps = 30.0;
    if (fps > 120.0)    fps = 120.0;
    sMenuTrackingTimer = [NSTimer timerWithTimeInterval:1.0 / fps repeats:YES block:^(NSTimer *) {
        sMenuTrackingTick();
    }];
    [[NSRunLoop mainRunLoop] addTimer:sMenuTrackingTimer forMode:NSEventTrackingRunLoopMode];
}

static void MTMenuTracking_End(NSMenu *menu)
{
    if (sMenuTracking.Close((uintptr_t)(__bridge void *)menu))
        MTMenuTracking_Stop();
}

// Every menu, the SDL-made application menu and nested submenus included:
// the notifications are the only hook that covers all of them without taking
// over their delegates. Idempotent.
static void MTMenuTracking_Install()
{
    if (sMenuTrackingBeginObserver)
        return;
    NSNotificationCenter *nc = [NSNotificationCenter defaultCenter];
    sMenuTrackingBeginObserver = [nc addObserverForName:NSMenuDidBeginTrackingNotification object:nil
        queue:nil usingBlock:^(NSNotification *note) { MTMenuTracking_Begin((NSMenu *)[note object]); }];
    sMenuTrackingEndObserver = [nc addObserverForName:NSMenuDidEndTrackingNotification object:nil
        queue:nil usingBlock:^(NSNotification *note) { MTMenuTracking_End((NSMenu *)[note object]); }];
}

static void MTMenuTracking_Uninstall()
{
    NSNotificationCenter *nc = [NSNotificationCenter defaultCenter];
    if (sMenuTrackingBeginObserver) [nc removeObserver:sMenuTrackingBeginObserver];
    if (sMenuTrackingEndObserver)   [nc removeObserver:sMenuTrackingEndObserver];
    sMenuTrackingBeginObserver = sMenuTrackingEndObserver = nil;
    sMenuTracking.Reset();
    MTMenuTracking_Stop();
}

// Helper: convert SDL key code to NSMenuItem keyEquivalent string
static NSString *SDLKeyToNSString(i32 keyCode)
{
    // Printable ASCII — space, digits, letters, and every standard
    // punctuation key (,.'/;=-[]\`) — maps directly to its character as an
    // NSMenuItem key equivalent. SDL keycodes for these all equal their
    // ASCII value.
    if (keyCode >= 0x20 && keyCode <= 0x7E)
    {
        char ch[2] = { (char)(keyCode), 0 };
        return [NSString stringWithUTF8String:ch];
    }
    if (keyCode >= SDLK_F1 && keyCode <= SDLK_F12)
    {
        unichar fKey = NSF1FunctionKey + (keyCode - SDLK_F1);
        return [NSString stringWithCharacters:&fKey length:1];
    }
    // SDL's BACKSPACE (0x08) is the Mac keyboard's "delete" key, whose
    // NSMenuItem key-equivalent character is NSDeleteCharacter (0x7F), not
    // its own SDL keycode value.
    if (keyCode == SDLK_BACKSPACE)
    {
        unichar delKey = NSDeleteCharacter;
        return [NSString stringWithCharacters:&delKey length:1];
    }
    return @"";
}

// The glyph for a display-only key (see NSKeyEquivalentIsDisplayOnly), or nil.
// Installed only while a menu is tracked.
static NSString *SDLKeyToDisplayOnlyGlyph(i32 keyCode)
{
    unichar navKey = 0;
    switch (keyCode)
    {
        case SDLK_UP:       navKey = NSUpArrowFunctionKey;    break;
        case SDLK_DOWN:     navKey = NSDownArrowFunctionKey;  break;
        case SDLK_LEFT:     navKey = NSLeftArrowFunctionKey;  break;
        case SDLK_RIGHT:    navKey = NSRightArrowFunctionKey; break;
        case SDLK_HOME:     navKey = NSHomeFunctionKey;       break;
        case SDLK_END:      navKey = NSEndFunctionKey;        break;
        case SDLK_PAGEUP:   navKey = NSPageUpFunctionKey;     break;
        case SDLK_PAGEDOWN: navKey = NSPageDownFunctionKey;   break;
        case SDLK_RETURN:   navKey = NSCarriageReturnCharacter; break;
        case SDLK_KP_ENTER: navKey = NSEnterCharacter;        break;
        case SDLK_TAB:      navKey = NSTabCharacter;          break;
        case SDLK_ESCAPE:   navKey = 0x1B;                    break;
        case SDLK_DELETE:   navKey = NSDeleteFunctionKey;     break;
        default: break;
    }
    if (navKey != 0)
        return [NSString stringWithCharacters:&navKey length:1];
    return nil;
}

// Function keys are only recognized as a real key equivalent by AppKit when
// NSEventModifierFlagFunction is set on the item's modifier mask.
static bool SDLKeyIsFunctionKey(i32 keyCode)
{
    return keyCode >= SDLK_F1 && keyCode <= SDLK_F12;
}

// Helper: map MTEngineSDL modifier flags to NSEventModifierFlags
// In MTEngineSDL macOS: isControl = Cmd key (PLATFORM_STR_KEY_CTRL = "Cmd")
static NSEventModifierFlags ShortcutToModMask(CSlrKeyboardShortcut *sc)
{
    NSEventModifierFlags mask = 0;
    if (sc->isControl) mask |= NSEventModifierFlagCommand;
    if (sc->isShift)   mask |= NSEventModifierFlagShift;
    if (sc->isAlt)     mask |= NSEventModifierFlagOption;
    if (sc->isSuper)   mask |= NSEventModifierFlagControl;
    if (SDLKeyIsFunctionKey(sc->keyCode)) mask |= NSEventModifierFlagFunction;
    return mask;
}

// CMTMenuItemMacOS

CMTMenuItemMacOS::~CMTMenuItemMacOS()
{
    for (auto it = sDisplayOnlyItems.begin(); it != sDisplayOnlyItems.end(); ++it)
        if (*it == this)
        {
            sDisplayOnlyItems.erase(it);
            break;
        }
}

void CMTMenuItemMacOS::SetLabel(const char *lbl)
{
    label = lbl;
    if (nsItem)
        [nsItem setTitle:[NSString stringWithUTF8String:lbl]];
}

void CMTMenuItemMacOS::SetEnabled(bool v)
{
    enabled = v;
    if (nsItem)
        [nsItem setEnabled:v ? YES : NO];
}

void CMTMenuItemMacOS::SetChecked(bool v)
{
    checked = v;
    if (nsItem)
        [nsItem setState:v ? NSControlStateValueOn : NSControlStateValueOff];
}

void CMTMenuItemMacOS::SetVisible(bool v)
{
    visible = v;
    if (nsItem)
        [nsItem setHidden:v ? NO : YES];
}

// CMTMenuMacOS

CMTMenuMacOS::CMTMenuMacOS(const char *lbl, NSMenu *menu, NSMenuItem *parent,
                            CMTMenuActionTarget *target_)
{
    label = lbl;
    nsMenu = menu;
    nsParentItem = parent;
    sharedTarget = target_;
}

CMTMenuMacOS::~CMTMenuMacOS()
{
    for (auto *item : items) delete item;
    for (auto *sub : subMenus) delete sub;
}

CMTMenuItem *CMTMenuMacOS::AddItem(const char *lbl, std::function<void()> action_fn,
                                    CSlrKeyboardShortcut *sc)
{
    auto *item = new CMTMenuItemMacOS();
    item->label    = lbl;
    item->action   = action_fn;
    item->shortcut = sc;

    NSString *title  = [NSString stringWithUTF8String:lbl];
    NSString *keyEq  = sc ? SDLKeyToNSString(sc->keyCode) : @"";
    NSEventModifierFlags modMask = sc ? ShortcutToModMask(sc) : NSEventModifierFlagCommand;

    NSMenuItem *nsItem = [[NSMenuItem alloc]
        initWithTitle:title
               action:@selector(menuItemFired:)
        keyEquivalent:keyEq];
    [nsItem setKeyEquivalentModifierMask:modMask];
    [nsItem setTarget:sharedTarget];
    // Store raw C++ pointer as represented object for the action callback
    [nsItem setRepresentedObject:[NSValue valueWithPointer:item]];

    item->nsItem       = nsItem;
    item->actionTarget = sharedTarget;

    [nsMenu addItem:nsItem];
    items.push_back(item);

    if (NSString *glyph = sc ? SDLKeyToDisplayOnlyGlyph(sc->keyCode) : nil)
    {
        item->trackingKeyEquivalent = glyph;
        sDisplayOnlyItems.push_back(item);
        // Added mid-session (a rebuild while a menu is open): show it now.
        if (sMenuTracking.IsTracking())
            [nsItem setKeyEquivalent:glyph];
    }
    return item;
}

CMTMenuItem *CMTMenuMacOS::AddSeparator()
{
    auto *item = new CMTMenuItemMacOS();
    item->isSeparator = true;
    [nsMenu addItem:[NSMenuItem separatorItem]];
    items.push_back(item);
    return item;
}

CMTMenu *CMTMenuMacOS::AddSubMenu(const char *lbl)
{
    NSString   *title  = [NSString stringWithUTF8String:lbl];
    NSMenu     *subNS  = [[MTKeyMenu alloc] initWithTitle:title];
    NSMenuItem *parent = [[NSMenuItem alloc] initWithTitle:title
                                                    action:nil
                                             keyEquivalent:@""];
    [parent setSubmenu:subNS];
    [nsMenu addItem:parent];

    auto *sub = new CMTMenuMacOS(lbl, subNS, parent, sharedTarget);
    subMenus.push_back(sub);
    return sub;
}

void CMTMenuMacOS::RemoveItem(CMTMenuItem *item)
{
    for (auto it = items.begin(); it != items.end(); ++it)
    {
        if (*it == item)
        {
            CMTMenuItemMacOS *macItem = *it;
            if (!macItem->isSeparator && macItem->nsItem)
                [nsMenu removeItem:macItem->nsItem];
            delete macItem;
            items.erase(it);
            return;
        }
    }
}

void CMTMenuMacOS::RemoveAllItems()
{
    [nsMenu removeAllItems];
    for (auto *item : items) delete item;
    items.clear();
    for (auto *sub : subMenus) delete sub;
    subMenus.clear();
}

// CMTNativeMenuBarMacOS

CMTNativeMenuBarMacOS::CMTNativeMenuBarMacOS()
{
    nsMainMenu = [[NSApplication sharedApplication] mainMenu];
    if (!sSharedActionTarget)
        sSharedActionTarget = [[CMTMenuActionTarget alloc] init];
    target = sSharedActionTarget;

    // Strip SDL's auto-generated menus (keep only index 0: the Apple/app menu)
    while ([nsMainMenu numberOfItems] > 1)
        [nsMainMenu removeItemAtIndex:1];

    MTMenuTracking_Install();

    LOGD("CMTNativeMenuBarMacOS: created, mainMenu items=%d", (int)[nsMainMenu numberOfItems]);
}

CMTNativeMenuBarMacOS::~CMTNativeMenuBarMacOS()
{
    // Before the items go: no timer may outlive the bar, and the glyph
    // registry must not be walked while it is being emptied.
    MTMenuTracking_Uninstall();
    for (auto *menu : menus) delete menu;
}

CMTMenu *CMTNativeMenuBarMacOS::AddMenu(const char *lbl)
{
    NSString   *title  = [NSString stringWithUTF8String:lbl];
    NSMenu     *subNS  = [[MTKeyMenu alloc] initWithTitle:title];
    NSMenuItem *parent = [[NSMenuItem alloc] initWithTitle:title
                                                    action:nil
                                             keyEquivalent:@""];
    [parent setSubmenu:subNS];
    [nsMainMenu addItem:parent];

    auto *menu = new CMTMenuMacOS(lbl, subNS, parent, target);
    menus.push_back(menu);
    return menu;
}

bool CMTNativeMenuBarMacOS::WasKeyHandledByNativeMenu(unsigned int sdlKeyCode,
                                                      bool shift, bool alt,
                                                      bool control, bool super)
{
    if (sLastMenuKeyEquivalent.pending
        && sLastMenuKeyEquivalent.keyCode == (int)sdlKeyCode
        && sLastMenuKeyEquivalent.shift   == shift
        && sLastMenuKeyEquivalent.alt     == alt
        && sLastMenuKeyEquivalent.control == control
        && sLastMenuKeyEquivalent.super   == super)
    {
        sLastMenuKeyEquivalent.pending = false;
        return true;
    }
    return false;
}

void CMTNativeMenuBarMacOS::RemoveMenu(CMTMenu *menu)
{
    for (auto it = menus.begin(); it != menus.end(); ++it)
    {
        if (*it == menu)
        {
            CMTMenuMacOS *macMenu = *it;
            if (macMenu->nsParentItem)
                [nsMainMenu removeItem:macMenu->nsParentItem];
            delete macMenu;
            menus.erase(it);
            return;
        }
    }
}

MTMacOSMenuTrackingProbe MT_MacOSProbeMenuTracking(double trackingSeconds)
{
    MTMacOSMenuTrackingProbe r;
    if (!sSharedActionTarget)
        sSharedActionTarget = [[CMTMenuActionTarget alloc] init];
    const bool wasInstalled = (sMenuTrackingBeginObserver != nil);
    MTMenuTracking_Install();

    static int sProbeTicks = 0;
    sProbeTicks = 0;
    void (*savedTick)() = sMenuTrackingTick;
    sMenuTrackingTick = []{ sProbeTicks++; };

    NSMenu *scratch = [[MTKeyMenu alloc] initWithTitle:@"MTProbe"];
    auto *menu = new CMTMenuMacOS("MTProbe", scratch, nil, sSharedActionTarget);
    CSlrKeyboardShortcut sc(0, "MTProbeDown", SDLK_DOWN, false, false, false, false, NULL);
    auto *item = (CMTMenuItemMacOS *)menu->AddItem("Next", []{}, &sc);
    r.glyphAbsentBefore = [[item->nsItem keyEquivalent] length] == 0;

    NSNotificationCenter *nc = [NSNotificationCenter defaultCenter];
    [nc postNotificationName:NSMenuDidBeginTrackingNotification object:scratch];
    unichar down = NSDownArrowFunctionKey;
    r.glyphShownDuring = [[item->nsItem keyEquivalent] isEqualToString:[NSString stringWithCharacters:&down length:1]];

    NSDate *until = [NSDate dateWithTimeIntervalSinceNow:trackingSeconds];
    while ([until timeIntervalSinceNow] > 0)
        [[NSRunLoop mainRunLoop] runMode:NSEventTrackingRunLoopMode beforeDate:until];
    r.ticksTracking = sProbeTicks;

    sProbeTicks = 0;
    NSDate *untilDefault = [NSDate dateWithTimeIntervalSinceNow:0.1];
    while ([untilDefault timeIntervalSinceNow] > 0)
        [[NSRunLoop mainRunLoop] runMode:NSDefaultRunLoopMode beforeDate:untilDefault];
    r.ticksDefaultMode = sProbeTicks;

    [nc postNotificationName:NSMenuDidEndTrackingNotification object:scratch];
    r.glyphClearedAfter = [[item->nsItem keyEquivalent] length] == 0;
    sProbeTicks = 0;
    NSDate *untilAfter = [NSDate dateWithTimeIntervalSinceNow:0.1];
    while ([untilAfter timeIntervalSinceNow] > 0)
        [[NSRunLoop mainRunLoop] runMode:NSEventTrackingRunLoopMode beforeDate:untilAfter];
    r.ticksAfterClose = sProbeTicks;

    delete menu;
    sMenuTrackingTick = savedTick;
    if (!wasInstalled)
        MTMenuTracking_Uninstall();
    return r;
}
