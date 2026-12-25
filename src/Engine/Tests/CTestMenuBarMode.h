#ifndef _CTESTMENUBARMODE_H_
#define _CTESTMENUBARMODE_H_

#include "CTest.h"

// Verifies that the menu bar the engine created matches SYS_GetMenuBarMode()
// on this platform, plus the native-menu tracking session, the modal-loop
// frame refusals and (macOS) the tracking timer and display-only key glyphs.
// Valid in any host and any mode, so every app can register it.
class CTestMenuBarMode : public CTest
{
public:
	virtual const char *GetName() override { return "MenuBarMode"; }
	virtual void Run(ITestCallback *callback) override;
	virtual void Cancel() override {}
};

#endif
