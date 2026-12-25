#ifndef _CVIDEOSOURCEFLV_H_
#define _CVIDEOSOURCEFLV_H_

#pragma once

// THE FLV LANE. Flash Video demuxed here; every codec decoded by the OS.
//
// Same argument as the AVI lane: what a store build was missing for Flash
// video was never a decoder -- H.264, AAC and MP3 are exactly what
// VideoToolbox, AudioToolbox and Media Foundation decode -- it was a DEMUXER,
// and a container is a file format. Adobe published the FLV format (Video File
// Format Specification v10) for anyone to implement.
//
//   video: H.264 (codec id 7, avcC in the sequence-header tag) -> IVideoPacketDecoder
//   audio: AAC (10) -> CAudioDecoderAACNative; MP3 (2, 14) -> CAudioDecoderCompressedNative;
//          PCM s16/u8 (0, 3) -> straight through
//
// WHAT IT DELIBERATELY DOES NOT DO, refusing BY NAME so a private build falls
// through to FFmpeg and a store build says which codec it was:
//   * Sorenson Spark (2), On2 VP6 (4, 5), Screen video (3, 6): no OS decoder.
//   * Enhanced-RTMP FourCC video (HEVC/AV1/VP9 behind the 0x80 header bit).
//   * Encrypted tags.
// Audio it cannot decode (Nellymoser, Speex, ADPCM, G.711) is dropped and the
// video plays silent -- silent video beats no video.
//
// FLV SAVED AS .avi IS THE CASE THAT STARTED THIS: the probe accepts .avi and
// .divx as well as .flv, and Open() refuses anything without the three-byte
// "FLV" signature, so the cost is one tiny read on a file the AVI lane -- tried
// first -- has already declined.

#include "IVideoSource.h"
#include "MT_MediaPacket.h"
#include "CAudioDecoderAACNative.h"
#include "CAudioDecoderCompressedNative.h"
#include <cstdio>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <vector>

class IVideoPacketDecoder;

class CVideoSourceFlv : public IVideoSource
{
public:
	CVideoSourceFlv();
	virtual ~CVideoSourceFlv();

	// Extension-based, like every probe in the chain.
	static bool CanProbablyOpen(const char *filePath);

	bool Open(const char *filePath) override;
	const SVideoInfo &Info() const override { return info; }
	bool ReadVideoFrame(SDecodedVideoFrame &out) override;
	bool ReadAudio(SDecodedAudio &out) override;
	bool Seek(double seconds) override;
	bool SeekFast(double seconds, double *outLandedPts = nullptr) override;
	bool SeekFastForward(double seconds, double *outLandedPts) override;
	const std::string &GetErrorReason() const override { return errorReason; }
	void Close() override;

	void SetAbortPredicate(std::function<bool()> pred) override;
	void WakeAbort() override;

private:
	// One FLV tag header: 11 bytes, then dataSize bytes, then a 4-byte
	// PreviousTagSize.
	struct STag
	{
		long pos = 0;          // file offset of the tag header
		u8 type = 0;           // 8 audio, 9 video, 18 script data
		bool encrypted = false;
		u32 dataSize = 0;
		u32 timestampMs = 0;   // the DTS: 24 bits plus the 8-bit extension
		long DataPos() const { return pos + 11; }
		long NextPos() const { return pos + 11 + (long)dataSize + 4; }
	};

	// A video keyframe the decoder can start from.
	struct SKeyframe
	{
		long tagPos = 0;
		double time = 0.0;     // clip-relative seconds
	};

	bool FailOpen(std::string reason);
	bool ReadTag(long pos, STag &tag);
	bool ReadTagData(const STag &tag, std::vector<u8> &out);
	bool ScanHeaders();
	void ParseMetadata(const u8 *data, size_t size);
	bool AdoptMetadataKeyframes();
	void SettleDuration();
	bool InitVideoDecoder();
	bool InitAudioDecoder();

	// Walks tag headers forward from where the index stopped, until a keyframe
	// later than `untilSeconds` has been seen or the file ends. Cached: every
	// call resumes, nothing is read twice.
	void ExtendIndex(double untilSeconds);
	bool KeyframeAt(const STag &tag, double &outTime);
	const SKeyframe *KeyframeAtOrBefore(double seconds);
	bool LandOn(const SKeyframe &k);

	// The next H.264 access unit (NAL payload), its clip-relative pts, and
	// whether it is a keyframe. Audio tags met on the way are decoded and
	// queued. Returns false at end of file or on a read error.
	bool ReadNextVideoPacket(std::vector<u8> &out, double &pts, bool &keyframe);
	void DecodeAudioTag(const u8 *data, size_t size, u32 timestampMs);
	void EmitAudio(std::vector<s16> &pcm, int channels, u32 rate);

	bool Aborted() const { return abortPredicate && abortPredicate(); }

	FILE *file = nullptr;
	long fileSize = 0;
	SVideoInfo info;
	std::string errorReason;

	long firstTagPos = 0;
	long readPos = 0;
	double startTime = 0.0;          // container seconds of the first video frame

	// --- video ---
	int videoCodecId = -1;           // FLV codec id of the first video tag
	std::vector<u8> avcConfig;       // the avcC record
	double frameDuration = 0.0;
	std::unique_ptr<IVideoPacketDecoder> packetDecoder;
	std::vector<u8> annexBParameterSets;
	std::vector<u8> annexBScratch;
	int nalLengthSize = 4;
	bool wantsAnnexB = false;
	double skipUntilPts = -1.0;      // precise Seek(): frames before this are decoded and dropped

	// --- audio ---
	int audioFormat = -1;            // FLV SoundFormat of the first audio tag
	std::vector<u8> aacConfig;       // AudioSpecificConfig
	int pcmBits = 16;
	bool audioUsable = false;
#ifdef MT_HAVE_NATIVE_AAC
	std::unique_ptr<CAudioDecoderAACNative> aacDecoder;
#endif
#ifdef MT_HAVE_NATIVE_COMPRESSED_AUDIO
	std::unique_ptr<CAudioDecoderCompressedNative> mp3Decoder;
#endif
	std::deque<SDecodedAudio> pendingAudio;
	double audioPtsBase = -1.0;      // clip-relative pts of the first audio after open/seek
	u64 audioFramesEmitted = 0;

	// --- seek index ---
	std::vector<SKeyframe> keyframes;
	long indexScanPos = 0;
	bool indexComplete = false;
	u32 lastTagTimestampMs = 0;     // the latest a/v tag the index walk has seen
	std::vector<double> metaKeyframePositions;

	std::function<bool()> abortPredicate;
	std::vector<u8> tagScratch;
};

#endif
//_CVIDEOSOURCEFLV_H_
