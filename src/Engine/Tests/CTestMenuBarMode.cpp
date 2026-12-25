#include "CTestMenuBarMode.h"
#include "CMTNativeMenuBar.h"
#include "CGuiMain.h"
#include "VID_Main.h"
#include "DBG_Log.h"

void CTestMenuBarMode::Run(ITestCallback *callback)
{
	this->callback = callback;
	isRunning = true;

	using M = EMTMenuBarMode;
	using K = EMTMenuBarKind;

	// Step 1: the mapping PLATFORM_UpdateMenus() follows, for EVERY mode and both
	// headless states -- None and ImGui are covered although no shipped host runs None.
#if defined(LINUX)
	const K nativeGui = K::ImGui, nativeHeadless = K::ImGui;
#elif defined(MACOS)
	const K nativeGui = K::Native, nativeHeadless = K::None;
#else
	const K nativeGui = K::Native, nativeHeadless = K::Native;
#endif
	const bool table =
		MT_MenuBarKindFor(M::None,   false) == K::None  && MT_MenuBarKindFor(M::None,   true) == K::None  &&
		MT_MenuBarKindFor(M::ImGui,  false) == K::ImGui && MT_MenuBarKindFor(M::ImGui,  true) == K::ImGui &&
		MT_MenuBarKindFor(M::Native, false) == nativeGui && MT_MenuBarKindFor(M::Native, true) == nativeHeadless;
	StepCompleted(1, table, "mode -> backend mapping for None, ImGui and Native");

	// Step 2: the bar this host actually got matches the mapping for its mode.
	const K kind = MT_MenuBarKindFor(SYS_GetMenuBarMode(), gHeadlessMode);
	CMTNativeMenuBar *bar = guiMain->nativeMenuBar;
	const bool created = (kind == K::None) ? (bar == nullptr)
	                                       : (bar != nullptr && bar->IsNative() == (kind == K::Native));
	LOGM("CTestMenuBarMode: mode=%d kind=%d bar=%p native=%d -> %s", (int)SYS_GetMenuBarMode(), (int)kind,
	     bar, bar ? (int)bar->IsNative() : -1, created ? "ok" : "MISMATCH");
	StepCompleted(2, created, "created bar matches the mode");

	// Step 3: a tracking session starts on the first open and ends on the last
	// close; duplicates and unknown closes change nothing.
	CMTNativeMenuTrackingState st;
	const bool session =
		st.Open(1) && st.IsTracking() && !st.Open(1) && !st.Open(2) &&
		!st.Close(3) && !st.Close(1) && st.IsTracking() && !st.Close(1) &&
		st.Close(2) && !st.IsTracking() && !st.Close(2) &&
		st.Open(5) && (st.Reset(), !st.IsTracking()) && st.Open(5);
	StepCompleted(3, session, "menu tracking session: first open starts, last close ends");

	// Step 4: when a modal-loop frame may render. Every refusal, in priority
	// order, and the live call -- CTestSuite runs before VID_RenderLoop(), so a
	// modal frame must be refused here and must not count.
	using R = EVIDModalFrameRefusal;
	const u64 modalBefore = VID_GetModalFrameCount();
	const bool refusals =
		VID_ModalFrameRefusalFor(true,  true,  false, false, false) == R::None &&
		VID_ModalFrameRefusalFor(false, true,  false, false, false) == R::NotRenderThread &&
		VID_ModalFrameRefusalFor(false, false, true,  true,  true)  == R::NotRenderThread &&
		VID_ModalFrameRefusalFor(true,  false, false, false, false) == R::LoopNotRunning &&
		VID_ModalFrameRefusalFor(true,  true,  true,  false, false) == R::Quitting &&
		VID_ModalFrameRefusalFor(true,  true,  false, true,  false) == R::FullScreenTransition &&
		VID_ModalFrameRefusalFor(true,  true,  false, false, true)  == R::FrameInProgress &&
		VID_RenderModalFrame() == false && VID_GetModalFrameCount() == modalBefore && !VID_IsModalFrame();
	StepCompleted(4, refusals, "modal-loop frame refusals");

	bool tracking = true;
#if defined(MACOS)
	// Step 5: the real tracking timer and glyph switch, in the real run-loop modes.
	const MTMacOSMenuTrackingProbe p = MT_MacOSProbeMenuTracking(0.25);
	LOGM("CTestMenuBarMode: probe glyph before=%d during=%d after=%d ticks tracking=%d default=%d afterClose=%d",
	     (int)p.glyphAbsentBefore, (int)p.glyphShownDuring, (int)p.glyphClearedAfter,
	     p.ticksTracking, p.ticksDefaultMode, p.ticksAfterClose);
	tracking = p.glyphAbsentBefore && p.glyphShownDuring && p.glyphClearedAfter &&
	           p.ticksTracking >= 5 && p.ticksDefaultMode == 0 && p.ticksAfterClose == 0;
	StepCompleted(5, tracking, "macOS menu tracking: timer in tracking mode only, Down glyph only while open");
#endif

	const bool ok = table && created && session && refusals && tracking;
	TestCompleted(ok, ok ? "menu bar matches the mode; tracking and modal frames behave"
	                     : (!table ? "mode -> backend mapping is wrong"
	                     : !created ? "created bar does not match the mode"
	                     : !session ? "tracking session transitions are wrong"
	                     : !refusals ? "modal-frame refusals are wrong"
	                     : "macOS menu tracking probe failed"));
}
