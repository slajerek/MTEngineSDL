#include "GUI_Main.h"
#include "CGuiMain.h"
#include "MT_API.h"
#include "CConfigStorage.h"

CGuiMain *guiMain = NULL;

void GUI_Init()
{
	MT_GuiPreInit();
	guiMain = new CGuiMain();
}

void GUI_Render()
{
	//	LOGD("GUI_Render");
	// A modal-loop frame (VID_RenderModalFrame) draws and updates, but leaves
	// layout changes and layout persistence to the next ordinary frame -- see
	// VID_Main.h. The ImGui menu bar is still drawn: it is immediate-mode
	// drawing, and skipping it would blank the bar during a window drag.
	const bool modalFrame = VID_IsModalFrame();

	guiMain->RenderDockSpacesOverViewports();
	if (!modalFrame)
		guiMain->RunAutoLayoutIfRequested();
	guiMain->RenderNativeMenuBarFrame();
	guiMain->RenderImGui();

	MT_Render();

	if (!modalFrame)
		guiMain->UpdateLayouts();
}

void GUI_PostRenderEndFrame()
{
	guiMain->PostRenderEndFrame();
	MT_PostRenderEndFrame();
}

// TODO me:

void GUI_ShowVirtualKeyboard() {}
void GUI_HideVirtualKeyboard() {}

void GUI_SetPressConsumed(bool isConsumed) {}

void GUI_LockMutex()
{
	VID_LockRenderMutex();
}

void GUI_UnlockMutex()
{
	VID_UnlockRenderMutex();
}
