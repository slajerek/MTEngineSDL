#ifndef _CTESTFLVLANE_H_
#define _CTESTFLVLANE_H_

#pragma once

#include "CTest.h"

// The FLV lane, end to end: Flash video demuxed by us, every codec decoded by
// the OS (CVideoSourceFlv).
//
// NOT GATED ON MT_ENABLE_FFMPEG, like CTestAviLane: the lane exists for the
// build that has no FFmpeg. It drives CVideoSourceFlv DIRECTLY rather than
// through CVideoPlayer, so FFmpeg -- last in the player's chain -- cannot
// quietly open a file the lane failed on and turn a lane bug into a green run.
class CTestFlvLane : public CTest
{
public:
	CTestFlvLane();
	virtual ~CTestFlvLane();
	const char *GetName() override { return "FlvLane"; }
	void Run(ITestCallback *callback) override;
	void Cancel() override;
};

#endif
//_CTESTFLVLANE_H_
