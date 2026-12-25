#ifndef _MT_AUDIOFRAMES_H_
#define _MT_AUDIOFRAMES_H_

#pragma once

// Where does the next MP3 / MPEG-1 Layer II / AC-3 frame end?
//
// WHY A CONTAINER NEEDS THIS. AVI does not store one audio frame per chunk. A
// single `01wb` chunk routinely holds several MP3 frames, and OS decoders
// take one packet at a time -- so something has to find the boundaries, and
// the only honest place is a frame-header parse. Guessing a constant frame
// size works on CBR files and produces drifting, gradually-desynchronised
// audio on VBR ones, which is the kind of bug nobody reports as a bug.
//
// PLATFORM-NEUTRAL AND SEPARATELY TESTED, for the same reason MT_AnnexB is:
// the Windows lane needs the identical splitting and cannot be compiled on
// the machine this was written on.

#include "SYS_Defs.h"
#include <cstddef>
#include <vector>

namespace MT_AudioFrames
{
	// Bytes in the MPEG audio frame starting at `data`, or 0 if `data` does
	// not begin with a valid frame header (or the frame does not fit).
	// Handles MPEG-1/2/2.5 Layers I, II and III -- one function, because the
	// header layout is one layout and splitting them would duplicate the
	// tables that do the work.
	size_t MpegFrameSize(const u8 *data, size_t avail);

	// Bytes in the AC-3 (or E-AC-3) syncframe starting at `data`, or 0.
	size_t Ac3FrameSize(const u8 *data, size_t avail);

	// Scan forward for the next plausible frame start, for resynchronising
	// after a chunk that begins mid-frame or carries junk. Returns the offset,
	// or `avail` when none is found.
	size_t FindMpegSync(const u8 *data, size_t avail);
	size_t FindAc3Sync(const u8 *data, size_t avail);

	// FLAC (2026-10-17). The STREAMINFO block every FLAC stream starts with,
	// parsed from the configuration a container carries: Matroska's A_FLAC
	// CodecPrivate is the "fLaC" marker plus the metadata blocks; a bare
	// metadata block (4-byte header + body) or a bare 34-byte body are
	// accepted too, because muxers disagree.
	struct SFlacStreamInfo
	{
		u8  body[34] = {};      // the STREAMINFO block body, verbatim
		u32 minBlockSize = 0;   // samples per channel
		u32 maxBlockSize = 0;
		u32 sampleRate = 0;
		int channels = 0;
		int bitsPerSample = 0;
	};
	bool ParseFlacStreamInfo(const u8 *config, size_t size, SFlacStreamInfo &out);

	// The magic cookie AudioToolbox's FLAC decoder takes: the whole ISO-BMFF
	// `dfLa` box -- size, 'dfLa', version/flags 0, then STREAMINFO as a
	// metadata block flagged last. MEASURED, not read anywhere: it is byte
	// for byte what AudioFile reports as kAudioFilePropertyMagicCookieData
	// for a .flac file (macOS 15).
	std::vector<u8> BuildFlacDfLaCookie(const SFlacStreamInfo &info);
}

#endif
//_MT_AUDIOFRAMES_H_
