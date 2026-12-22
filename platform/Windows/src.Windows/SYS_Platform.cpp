#include "SYS_Platform.h"
#include <SDL3/SDL.h>
#include "SYS_Defs.h"
#include "DBG_Log.h"
#include "win-registry.h"
#include "MT_API.h"
#include "VID_Main.h"
#include "SYS_DefaultConfig.h"
#include "CMTNativeMenuBarWin32.h"
#include "CMTNativeMenuBarImGui.h"
#include "CGuiMain.h"
#include <timeapi.h>
#include <Windows.h>
#include <stdio.h>
#pragma comment(lib, "Winmm.lib") // timeGetDevCaps, timeBeginPeriod

HANDLE W32Timer;
int W32SchedulerPeriodMs;
INT64 W32QpcPerSecond;

void SYS_PlatformInit()
{
	timeBeginPeriod(1);

	LARGE_INTEGER qpf;
	QueryPerformanceFrequency(&qpf);
	W32QpcPerSecond = qpf.QuadPart;
}

void SYS_PlatformShutdown()
{
	timeEndPeriod(1);
	SYS_DetachWindowsConsole();
}

void SYS_PlatformSleep(unsigned long milliseconds)
{
	Sleep(milliseconds);
}


void SYS_RestartApplication()
{
	LOGM("SYS_RestartApplication");
	SYS_PlatformShutdown();

	exit(0);
}

void SYS_AttachConsole()
{
	SYS_AttachWindowsConsoleToStdOutIfNotRedirected();
}

static bool isWin32ConsoleAttached = false;

void SYS_AttachWindowsConsoleToStdOutIfNotRedirected()
{
	// check if stdout is already redirected
	bool isRedirected = false;
	HANDLE handleStdOut = GetStdHandle(STD_OUTPUT_HANDLE);
	DWORD fileTypeStdOut = GetFileType(handleStdOut);
	if (fileTypeStdOut == FILE_TYPE_DISK || fileTypeStdOut == FILE_TYPE_PIPE)
	{
		isRedirected = true;
	}

	if (isRedirected == FALSE)
	{
		if (AttachConsole(ATTACH_PARENT_PROCESS) || AllocConsole())
		{
			//printf("isRedirected=%d fileTypeStdOut=%d\n", isRedirected, fileTypeStdOut);

			isWin32ConsoleAttached = true;
			freopen("CONOUT$", "w", stdout);
			freopen("CONOUT$", "w", stderr);

			fprintf(stdout, "\n");
		}
	}

}

void SYS_DetachWindowsConsole()
{
	if (isWin32ConsoleAttached) FreeConsole();
}

void SYS_SetMainProcessPriorityBoostDisabled(bool isPriorityBoostDisabled)
{
    LOGD("SYS_SetMainProcessPriorityBoostDisabled: isPriorityBoostDisabled=%s", STRBOOL(isPriorityBoostDisabled));

    BOOL bDisablePriorityBoost = isPriorityBoostDisabled ? TRUE:FALSE;
    
    if (SetProcessPriorityBoost(GetCurrentProcess(), bDisablePriorityBoost) == 0)
    {
	LOGError("SetProcessPriorityBoost failed");
	//MessageBox(NULL, "SetProcessPriorityBoost failed", "Error", MB_OK);
    }
    else
    {
	//MessageBox(NULL, "SetProcessPriorityBoost OK", "OK", MB_OK);
    }

}

void SYS_SetMainProcessPriority(int priority)
{
    LOGD("SYS_SetMainProcessPriority: priority=%d", priority);

    DWORD dwPriorityClass = ABOVE_NORMAL_PRIORITY_CLASS;
    switch(priority)
    {
	case MT_PRIORITY_IDLE:
	    dwPriorityClass = IDLE_PRIORITY_CLASS;
	    break;
	case MT_PRIORITY_BELOW_NORMAL:
	    dwPriorityClass = BELOW_NORMAL_PRIORITY_CLASS;
	    break;
	case MT_PRIORITY_NORMAL:
	    dwPriorityClass = NORMAL_PRIORITY_CLASS;
	    break;
	case MT_PRIORITY_ABOVE_NORMAL:
	    dwPriorityClass = ABOVE_NORMAL_PRIORITY_CLASS;
	    break;
	case MT_PRIORITY_HIGH_PRIORITY:
	    dwPriorityClass = HIGH_PRIORITY_CLASS;
	    break;
    }

    if (SetPriorityClass(GetCurrentProcess(), dwPriorityClass) == 0)
    {
	LOGError("SetPriorityClass to 0x%x failed", dwPriorityClass);
	//MessageBox(NULL, "SetPriorityClass failed", "Error", MB_OK);
    }
    else
    {
	//MessageBox(NULL, "SetPriorityClass OK", "OK", MB_OK);
    }
}

void VID_StoreMainWindowPosition()
{
	//LOGD("VID_StoreMainWindowPosition");
	SDL_Window* sdlMainWindow = VID_GetMainSDLWindow();
	if (sdlMainWindow == NULL)
		return;

	int x, y, width, height;
	SDL_GetWindowSize(sdlMainWindow, &width, &height);

	bool maximized = (SDL_GetWindowFlags(sdlMainWindow) & SDL_WINDOW_MAXIMIZED);
	//LOGD("VID_StoreMainWindowPosition: maximized=%s x=%d y=%d w=%d h=%d", STRBOOL(maximized), x, y, width, height);

	if (!maximized)
	{
		// Store the Win32 outer-frame position which the user actually sees.
		// Keeping persistence entirely in that coordinate space avoids a
		// cumulative offset from SDL's client/window frame conversion.
		HWND hwnd = (HWND)SDL_GetPointerProperty(SDL_GetWindowProperties(sdlMainWindow),
												 SDL_PROP_WINDOW_WIN32_HWND_POINTER, NULL);
		RECT windowRect;
		if (hwnd == NULL || !GetWindowRect(hwnd, &windowRect))
		{
			LOGError("VID_StoreMainWindowPosition: GetWindowRect failed");
			return;
		}
		x = windowRect.left;
		y = windowRect.top;

		gApplicationDefaultConfig->SetInt("MainWindowX", &x);
		gApplicationDefaultConfig->SetInt("MainWindowY", &y);
		gApplicationDefaultConfig->SetInt("MainWindowWidth", &width);
		gApplicationDefaultConfig->SetInt("MainWindowHeight", &height);
	}
	gApplicationDefaultConfig->SetBool("MainWindowMaximized", &maximized);
}

void VID_RestoreMainWindowPosition()
{
	SDL_Window *sdlMainWindow = VID_GetMainSDLWindow();
	if (sdlMainWindow == NULL)
		return;

	// The startup position is first applied while the window is hidden. Restore
	// the saved outer-frame coordinates once the shown window has its final
	// non-client frame; do not pass them through SDL's client-area conversion
	// a second time.
	int x, y, width, height;
	bool maximized;
	VID_GetStartupMainWindowPosition(&x, &y, &width, &height, &maximized);

	HWND hwnd = (HWND)SDL_GetPointerProperty(SDL_GetWindowProperties(sdlMainWindow),
											 SDL_PROP_WINDOW_WIN32_HWND_POINTER, NULL);
	if (hwnd == NULL)
	{
		LOGError("VID_RestoreMainWindowPosition: SDL gave no HWND");
		return;
	}

	if (maximized)
	{
		// SDL_SetWindowPosition deliberately ignores maximized windows. Update
		// the normal (restored) rectangle without changing the maximized state.
		WINDOWPLACEMENT placement = {};
		placement.length = sizeof(placement);
		if (!GetWindowPlacement(hwnd, &placement))
		{
			LOGError("VID_RestoreMainWindowPosition: GetWindowPlacement failed");
			return;
		}
		LONG normalWidth = placement.rcNormalPosition.right - placement.rcNormalPosition.left;
		LONG normalHeight = placement.rcNormalPosition.bottom - placement.rcNormalPosition.top;
		placement.rcNormalPosition.left = x;
		placement.rcNormalPosition.top = y;
		placement.rcNormalPosition.right = x + normalWidth;
		placement.rcNormalPosition.bottom = y + normalHeight;
		if (!SetWindowPlacement(hwnd, &placement))
			LOGError("VID_RestoreMainWindowPosition: SetWindowPlacement failed");
	}
	else if (!SetWindowPos(hwnd, NULL, x, y, 0, 0,
						   SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE))
	{
		LOGError("VID_RestoreMainWindowPosition: SetWindowPos(%d, %d) failed", x, y);
	}
}

void VID_GetStartupMainWindowPosition(int* x, int* y, int* width, int* height, bool *maximized)
{
	if (!gApplicationDefaultConfig->E_x_i_s_t_s("MainWindowX"))
	{
		// default values
		MT_GetDefaultWindowPositionAndSize(x, y, width, height, maximized);
		return;
	}

	int defaultX, defaultY, defaultWidth, defaultHeight;
	bool defaultMaximized;
	MT_GetDefaultWindowPositionAndSize(&defaultX, &defaultY, &defaultWidth, &defaultHeight, &defaultMaximized);

	gApplicationDefaultConfig->GetBool("MainWindowMaximized", maximized, defaultMaximized);

	int storedX, storedY, storedWidth, storedHeight;
	gApplicationDefaultConfig->GetInt("MainWindowX", &storedX, defaultX);
	gApplicationDefaultConfig->GetInt("MainWindowY", &storedY, defaultY);
	gApplicationDefaultConfig->GetInt("MainWindowWidth", &storedWidth, defaultWidth);
	gApplicationDefaultConfig->GetInt("MainWindowHeight", &storedHeight, defaultHeight);

	// stored coordinates are absolute screen coordinates from SDL_GetWindowPosition,
	// validate they are within visible virtual screen bounds
	int minX = GetSystemMetrics(SM_XVIRTUALSCREEN);
	int minY = GetSystemMetrics(SM_YVIRTUALSCREEN);
	int maxX = minX + GetSystemMetrics(SM_CXVIRTUALSCREEN) - GetSystemMetrics(SM_CXICON);
	int maxY = minY + GetSystemMetrics(SM_CYVIRTUALSCREEN) - GetSystemMetrics(SM_CYICON);

	if (storedX < minX || storedX > maxX
		|| storedY < minY || storedY > maxY)
	{
		LOGError("Main window outside visible area: x=%d y=%d (bounds: %d,%d - %d,%d)", storedX, storedY, minX, minY, maxX, maxY);
		MT_GetDefaultWindowPositionAndSize(x, y, width, height, maximized);
		return;
	}

	if (storedWidth < 3)
		storedWidth = defaultWidth;
	if (storedHeight < 3)
		storedHeight = defaultHeight;

	*x = storedX;
	*y = storedY;
	*width = storedWidth;
	*height = storedHeight;

	//LOGD("VID_GetStartupMainWindowPosition: x=%d y=%d width=%d height=%d maximized=%s", *x, *y, *width, *height, STRBOOL(*maximized));
}

/* note, it seems this below gives virus false positives on windows defender
// Use discrete GPU by default.
extern "C" {
  // http://developer.download.nvidia.com/devzone/devcenter/gamegraphics/files/OptimusRenderingPolicies.pdf
  __declspec(dllexport) DWORD NvOptimusEnablement = 0x00000001;
  
  // http://developer.amd.com/community/blog/2015/10/02/amd-enduro-system-for-developers/
  __declspec(dllexport) int AmdPowerXpressRequestHighPerformance = 1;
}
*/

// fix for broken SDL_ShowCursor
static volatile bool VID_isMouseCursorVisible = true;
void VID_ShowMouseCursor()
{
        ShowCursor(TRUE);
        VID_isMouseCursorVisible = true;
}

void VID_HideMouseCursor()
{
        LOGD("VID_HideMouseCursor");

        // rule #1: don't ever trust microsoft
        //while(ShowCursor(FALSE)>=0);

        for (int i = 0; i < 1000; i++)
        {
                int result = ShowCursor(FALSE);
                LOGD("ShowCursor(FALSE): result=%d", result);
                if (result < 0)
                        break;
        }
        
        VID_isMouseCursorVisible = false;
        LOGD("VID_HideMouseCursor finished");
}

bool VID_IsMouseCursorVisible()
{
	return VID_isMouseCursorVisible;
}

/*
std::string ConvertWideToANSI(const std::wstring& wstr)
{
	int count = WideCharToMultiByte(CP_ACP, 0, wstr.c_str(), wstr.length(), NULL, 0, NULL, NULL);
	std::string str(count, 0);
	WideCharToMultiByte(CP_ACP, 0, wstr.c_str(), -1, &str[0], count, NULL, NULL);
	return str;
}

std::wstring ConvertAnsiToWide(const std::string& str)
{
	int count = MultiByteToWideChar(CP_ACP, 0, str.c_str(), str.length(), NULL, 0);
	std::wstring wstr(count, 0);
	MultiByteToWideChar(CP_ACP, 0, str.c_str(), str.length(), &wstr[0], count);
	return wstr;
}

std::string ConvertWideToUtf8(const std::wstring& wstr)
{
	int count = WideCharToMultiByte(CP_UTF8, 0, wstr.c_str(), wstr.length(), NULL, 0, NULL, NULL);
	std::string str(count, 0);
	WideCharToMultiByte(CP_UTF8, 0, wstr.c_str(), -1, &str[0], count, NULL, NULL);
	return str;
}

std::wstring ConvertUtf8ToWide(const std::string& str)
{
	int count = MultiByteToWideChar(CP_UTF8, 0, str.c_str(), str.length(), NULL, 0);
	std::wstring wstr(count, 0);
	MultiByteToWideChar(CP_UTF8, 0, str.c_str(), str.length(), &wstr[0], count);
	return wstr;
}
*/

void PLATFORM_SetThreadName(const char *name)
{
/*
	// this is not supported on windows below windows 10, removed for now
	
	WCHAR threadName[256];
	MultiByteToWideChar(0, 0, name, strlen(name), threadName, 256);
	HRESULT hr = SetThreadDescription(GetCurrentThread(), threadName);
	if (FAILED(hr))
	{
		LOGError("PLATFORM_SetThreadName: failed to set name '%s'", name);
	}
*/
}

void PLATFORM_UpdateMenus()
{
	switch (MT_MenuBarKindFor(SYS_GetMenuBarMode(), gHeadlessMode))
	{
		case EMTMenuBarKind::None:
			return;
		case EMTMenuBarKind::ImGui:
			// No CMTNativeMenuBarWin32 is constructed, so no HMENU is attached.
			guiMain->SetNativeMenuBar(new CMTNativeMenuBarImGui());
			return;
		case EMTMenuBarKind::Native:
			break;
	}

	SDL_Window *sdlWindow = VID_GetMainSDLWindow();
	if (!sdlWindow) return;

	// SDL3 removed SDL_syswm.h; the HWND comes from the window's property bag.
	// Note the failure mode changed: SDL_GetWindowWMInfo returned a bool, while
	// SDL_GetPointerProperty returns the DEFAULT we pass (NULL) when absent --
	// so the check is on the pointer now, not on a return code.
	HWND hwnd = (HWND)SDL_GetPointerProperty(SDL_GetWindowProperties(sdlWindow),
	                                         SDL_PROP_WINDOW_WIN32_HWND_POINTER, NULL);
	if (hwnd == NULL)
	{
		LOGError("PLATFORM_UpdateMenus: no SDL_PROP_WINDOW_WIN32_HWND_POINTER: %s", SDL_GetError());
		return;
	}

	CMTNativeMenuBarWin32 *menuBar = new CMTNativeMenuBarWin32(hwnd);
	guiMain->SetNativeMenuBar(menuBar);
}

