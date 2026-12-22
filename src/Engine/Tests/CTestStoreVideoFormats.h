#ifndef _CTESTSTOREVIDEOFORMATS_H_
#define _CTESTSTOREVIDEOFORMATS_H_

#pragma once

#include "CTest.h"

// The containers and codecs a store build plays WITHOUT FFmpeg (2026-10-17):
//
//   * MPEG-PS / MPEG-TS / DV through the OS lane -- AVFoundation on macOS
//     (measured), Media Foundation on Windows (by its documentation; the
//     Windows handover runs this test to measure it);
//   * Matroska with AC-3, E-AC-3, MP3, FLAC or PCM audio, and MPEG-4 Part 2
//     video, through the Matroska lane and the OS decoders; DTS must play
//     SILENT without FFmpeg, and be handed to FFmpeg where it is linked;
//   * H.264 in AVI stored as Annex-B, through the AVI lane.
//
// NOT GATED ON MT_ENABLE_FFMPEG, like CTestFlvLane: the paths exist for the
// build that has no FFmpeg. Each lane is driven DIRECTLY, so FFmpeg -- last
// in the player's chain in a private build -- cannot quietly open a file a
// lane failed on and turn a lane bug into a green run. A separate block then
// opens every fixture through CVideoPlayer::CreateAndOpenSource, which is
// what the app calls, in whatever tier this build is.
//
// Opt-in real media: MT_STOREFORMATS_FILES=<path>[;<path>...] opens each file
// through the store chain (OS lane, Matroska, AVI) and checks frames, audio
// and a precise seek.
class CTestStoreVideoFormats : public CTest
{
public:
	CTestStoreVideoFormats();
	virtual ~CTestStoreVideoFormats();
	const char *GetName() override { return "StoreVideoFormats"; }
	void Run(ITestCallback *callback) override;
	void Cancel() override;
};

#endif
//_CTESTSTOREVIDEOFORMATS_H_
