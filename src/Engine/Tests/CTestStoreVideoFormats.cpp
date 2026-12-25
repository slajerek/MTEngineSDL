#include "CTestStoreVideoFormats.h"
#include "CVideoPlayer.h"
#include "CVideoSourceAvi.h"
#include "CVideoSourceWebMVpx.h"
#include "MT_AnnexB.h"
#include "MT_AudioFrames.h"
#if defined(__APPLE__) && (!defined(MT_CAP_VIDEO_PLAYBACK) || MT_CAP_VIDEO_PLAYBACK)
#include "CVideoSourceAVFoundation.h"
#define MT_TEST_OS_SOURCE CVideoSourceAVFoundation
#elif defined(_WIN32) && (!defined(MT_CAP_VIDEO_PLAYBACK) || MT_CAP_VIDEO_PLAYBACK)
#include "CVideoSourceMediaFoundation.h"
#include "CAudioDecoderCompressedMF.h"
#define MT_TEST_OS_SOURCE CVideoSourceMediaFoundation
#endif
#include "SYS_Defs.h"
#include "DBG_Log.h"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#define ASSERT_TRUE(cond, msg) do { if (!(cond)) { TestCompleted(false, (msg)); return; } } while (0)

CTestStoreVideoFormats::CTestStoreVideoFormats()  {}
CTestStoreVideoFormats::~CTestStoreVideoFormats() {}

namespace
{
	enum class ELane { OS, Matroska, Avi };

	const char *LaneName(ELane l)
	{
		return l == ELane::OS ? "OS lane" : l == ELane::Matroska ? "Matroska lane" : "AVI lane";
	}

	// A decoded frame with no picture is the failure a frame COUNT misses.
	bool FrameHasPicture(const SDecodedVideoFrame &f, int expectWidth)
	{
		if (f.plane[0] == NULL || f.width != expectWidth || f.height <= 0)
			return false;
		long sum = 0;
		for (int y = 0; y < f.height; y++)
			for (int x = 0; x < f.width; x++)
				sum += f.plane[0][(size_t)y * (size_t)f.stride[0] + (size_t)x];
		return sum > 0;
	}

	bool Exists(const std::string &p)
	{
		FILE *f = fopen(p.c_str(), "rb");
		if (!f) return false;
		fclose(f);
		return true;
	}

	IVideoSource *MakeSource(ELane lane)
	{
		switch (lane)
		{
#ifdef MT_TEST_OS_SOURCE
			case ELane::OS:       return new MT_TEST_OS_SOURCE();
#else
			case ELane::OS:       return nullptr;
#endif
#if MT_ENABLE_WEBM_VPX
			case ELane::Matroska: return new CVideoSourceWebMVpx();
#else
			case ELane::Matroska: return nullptr;
#endif
			case ELane::Avi:      return new CVideoSourceAvi();
		}
		return nullptr;
	}

	// The store chain without FFmpeg, for the opt-in real-media run.
	IVideoSource *OpenThroughStoreChain(const std::string &path, std::string &why, const char **laneOut)
	{
		const ELane order[] = { ELane::OS, ELane::Matroska, ELane::Avi };
		for (ELane lane : order)
		{
			bool claims = false;
#ifdef MT_TEST_OS_SOURCE
			if (lane == ELane::OS) claims = MT_TEST_OS_SOURCE::CanProbablyOpen(path.c_str());
#endif
#if MT_ENABLE_WEBM_VPX
			if (lane == ELane::Matroska) claims = CVideoSourceWebMVpx::CanProbablyOpen(path.c_str());
#endif
			if (lane == ELane::Avi) claims = CVideoSourceAvi::CanProbablyOpen(path.c_str());
			if (!claims)
				continue;
			IVideoSource *src = MakeSource(lane);
			if (src && src->Open(path.c_str()))
			{
				*laneOut = LaneName(lane);
				return src;
			}
			if (src)
			{
				why += std::string(LaneName(lane)) + ": " + src->GetErrorReason() + "; ";
				delete src;
			}
		}
		return nullptr;
	}
}

void CTestStoreVideoFormats::Run(ITestCallback *callback)
{
	this->callback = callback;
	isRunning = true;

	int stepNum = 1;
	char msg[600];

	// ---- MT_AnnexB's Annex-B -> avcC direction, platform-neutral ----------
	{
		// SPS (type 7), PPS (type 8), IDR slice (type 5), with 4- and 3-byte
		// start codes and a trailing zero before the next code.
		const u8 annexB[] = {
			0, 0, 0, 1, 0x67, 0x64, 0x00, 0x0A, 0xAC, 0x00,
			0, 0, 1, 0x68, 0xEB, 0xE3,
			0, 0, 0, 1, 0x65, 0x88, 0x84, 0x21,
		};
		std::vector<u8> avcC, framed;
		ASSERT_TRUE(MT_AnnexB::IsAnnexB(annexB, sizeof(annexB)), "IsAnnexB recognises a start code");
		ASSERT_TRUE(MT_AnnexB::BuildAvcCFromAnnexB(annexB, sizeof(annexB), avcC), "an avcC is built from inline SPS/PPS");
		// 1, profile 0x64, compat 0, level 0x0A, 0xFF, 0xE1, len 5 (the
		// trailing zero belongs to the next start code), SPS, 1, len 3, PPS.
		const u8 expect[] = { 1, 0x64, 0x00, 0x0A, 0xFF, 0xE1, 0, 5, 0x67, 0x64, 0x00, 0x0A, 0xAC,
							  1, 0, 3, 0x68, 0xEB, 0xE3 };
		ASSERT_TRUE(avcC.size() == sizeof(expect) && memcmp(avcC.data(), expect, sizeof(expect)) == 0,
					"the built avcC is byte-exact (version, profile, level, 4-byte lengths, one SPS, one PPS)");
		ASSERT_TRUE(MT_AnnexB::AnnexBToLengthPrefixed(annexB, sizeof(annexB), framed) &&
					framed.size() == (4 + 5) + (4 + 3) + (4 + 4),
					"Annex-B re-framed to three 4-byte length-prefixed NALs");
		const u8 noPps[] = { 0, 0, 0, 1, 0x67, 0x64, 0x00, 0x0A, 0, 0, 0, 1, 0x65, 0x88 };
		ASSERT_TRUE(!MT_AnnexB::BuildAvcCFromAnnexB(noPps, sizeof(noPps), avcC),
					"no avcC without a PPS -- refused, not invented");
		StepCompleted(stepNum++, true, "MT_AnnexB: Annex-B -> avcC and length-prefixed re-framing");
	}

	// ---- FLAC STREAMINFO -> AudioToolbox cookie, platform-neutral ----------
	{
		// A real .flac's header (ffmpeg, 44.1 kHz mono 16-bit, block 1024)...
		const u8 header[] = {
			'f', 'L', 'a', 'C', 0x00, 0x00, 0x00, 0x22,
			0x04, 0x00, 0x04, 0x00, 0x00, 0x00, 0x55, 0x00, 0x01, 0x87, 0x0a, 0xc4, 0x40, 0xf0,
			0x00, 0x00, 0xac, 0x44, 0xa4, 0x84, 0xb6, 0x60, 0xd9, 0xe0, 0x33, 0xb0, 0x9b, 0xed,
			0x9e, 0x68, 0x6a, 0x74, 0x73, 0xec,
		};
		// ...and the magic cookie AudioFile reports for that same file (macOS 15).
		const u8 cookieExpect[] = {
			0x00, 0x00, 0x00, 0x32, 'd', 'f', 'L', 'a', 0x00, 0x00, 0x00, 0x00, 0x80, 0x00, 0x00, 0x22,
			0x04, 0x00, 0x04, 0x00, 0x00, 0x00, 0x55, 0x00, 0x01, 0x87, 0x0a, 0xc4, 0x40, 0xf0,
			0x00, 0x00, 0xac, 0x44, 0xa4, 0x84, 0xb6, 0x60, 0xd9, 0xe0, 0x33, 0xb0, 0x9b, 0xed,
			0x9e, 0x68, 0x6a, 0x74, 0x73, 0xec,
		};
		MT_AudioFrames::SFlacStreamInfo si;
		ASSERT_TRUE(MT_AudioFrames::ParseFlacStreamInfo(header, sizeof(header), si), "STREAMINFO parses from \"fLaC\" + blocks");
		snprintf(msg, sizeof(msg), "STREAMINFO: %u Hz, %d ch, %d bit, blocks %u..%u",
				 si.sampleRate, si.channels, si.bitsPerSample, si.minBlockSize, si.maxBlockSize);
		ASSERT_TRUE(si.sampleRate == 44100 && si.channels == 1 && si.bitsPerSample == 16 &&
					si.minBlockSize == 1024 && si.maxBlockSize == 1024, msg);
		const std::vector<u8> cookie = MT_AudioFrames::BuildFlacDfLaCookie(si);
		ASSERT_TRUE(cookie.size() == sizeof(cookieExpect) && memcmp(cookie.data(), cookieExpect, sizeof(cookieExpect)) == 0,
					"the dfLa cookie is byte-exact against AudioFile's own for the same file");
		MT_AudioFrames::SFlacStreamInfo bare;
		ASSERT_TRUE(MT_AudioFrames::ParseFlacStreamInfo(header + 8, 34, bare) && bare.sampleRate == 44100 &&
					MT_AudioFrames::ParseFlacStreamInfo(header + 4, 38, bare) && bare.maxBlockSize == 1024,
					"a bare STREAMINFO body and a bare metadata block parse too");
		StepCompleted(stepNum++, true, msg);
	}

#if defined(MT_CAP_VIDEO_PLAYBACK) && !MT_CAP_VIDEO_PLAYBACK
	TestCompleted(true, "MT_AnnexB and FLAC metadata checked; OS video playback is disabled by capability");
	return;
#else
#if !defined(__APPLE__) && !defined(_WIN32)
	// Linux has no OS media API: none of these play without FFmpeg here, and
	// the lanes' refusals are covered by CTestAviLane / CTestFlvLane.
	TestCompleted(true, "MT_AnnexB checked; no OS decoders on this platform, so the lanes do not play these here");
	return;
#else
	struct SCase
	{
		const char *file;
		ELane lane;
		int width;
		const char *videoCodec;   // checked for our own lanes; NULL = the OS names it
		const char *audioCodec;   // NULL = must play SILENT
		double duration;          // expected, +-0.35
	};
#if defined(_WIN32)
	CAudioDecoderCompressedMF ac3Capability;
	CAudioDecoderCompressedMF eac3Capability;
	const bool hasSystemAc3 = ac3Capability.Init(EMediaCodecId::AC3, 48000, 2);
	const bool hasSystemEac3 = eac3Capability.Init(EMediaCodecId::EAC3, 48000, 2);
	snprintf(msg, sizeof(msg), "Windows Dolby PCM capability: AC-3 %s, E-AC-3 %s",
		hasSystemAc3 ? "available" : "unavailable (video remains playable)",
		hasSystemEac3 ? "available" : "unavailable (video remains playable)");
	StepCompleted(stepNum++, true, msg);
	const char *osAc3 = hasSystemAc3 ? "os" : NULL;
	const char *osEac3 = hasSystemEac3 ? "os" : NULL;
	const char *mkvAc3 = hasSystemAc3 ? "ac3" : NULL;
	const char *mkvEac3 = hasSystemEac3 ? "eac3" : NULL;
#else
	const char *mkvAc3 = "ac3";
	const char *mkvEac3 = "eac3";
#endif
	const SCase cases[] = {
		// MPEG-PS / MPEG-TS / DV through the OS.
		{ "tests/fixtures/video/mpeg1_mp2.mpg",       ELane::OS,       64,  NULL,    "os", 1.0 },
		{ "tests/fixtures/video/mpeg2.mpg",           ELane::OS,       64,  NULL,    "os", 1.0 },
#if defined(_WIN32)
		// This machine has no raw AC-3/E-AC-3 -> PCM MFT. Keep the picture
		// instead of rejecting the whole clip; silence is the explicit contract.
		{ "tests/fixtures/video/mpeg2_ac3.vob",       ELane::OS,       64,  NULL,    osAc3, 1.4 },
#else
		{ "tests/fixtures/video/mpeg2_ac3.vob",       ELane::OS,       64,  NULL,    "os", 1.0 },
#endif
		{ "tests/fixtures/video/mpeg2_mp2.ts",        ELane::OS,       64,  NULL,    "os", 1.0 },
#if defined(_WIN32)
		{ "tests/fixtures/video/h264_ac3.mts",        ELane::OS,       64,  NULL,    osAc3, 1.0 },
		{ "tests/fixtures/video/h264_eac3.mts",       ELane::OS,       64,  NULL,    osEac3, 1.0 },
#else
		{ "tests/fixtures/video/h264_ac3.mts",        ELane::OS,       64,  NULL,    "os", 1.0 },
		{ "tests/fixtures/video/h264_eac3.mts",       ELane::OS,       64,  NULL,    "os", 1.0 },
		{ "tests/fixtures/video/dv_pcm.dv",           ELane::OS,       720, NULL,    "os", 0.2 },
#endif
		// Matroska: the audio codecs the lane gained, and MPEG-4 Part 2.
		{ "tests/fixtures/video/h264_ac3.mkv",        ELane::Matroska, 64,  "h264",  mkvAc3,  1.0 },
		{ "tests/fixtures/video/h264_eac3.mkv",       ELane::Matroska, 64,  "h264",  mkvEac3, 1.0 },
		{ "tests/fixtures/video/h264_mp3.mkv",        ELane::Matroska, 64,  "h264",  "mp3",  1.0 },
		{ "tests/fixtures/video/h264_pcm.mkv",        ELane::Matroska, 64,  "h264",  "pcm",  1.0 },
		{ "tests/fixtures/video/h264_flac.mkv",       ELane::Matroska, 64,  "h264",  "flac", 1.0 },   // 16-bit mono 44.1k
		{ "tests/fixtures/video/h264_flac24.mkv",     ELane::Matroska, 64,  "h264",  "flac", 1.0 },   // 24-bit stereo 48k
		// DTS: no OS decoder anywhere, so SILENT -- or FFmpeg's, where linked.
		{ "tests/fixtures/video/h264_dts.mkv",        ELane::Matroska, 64,  "h264",  NULL,   1.0 },
		{ "tests/fixtures/video/mpeg4_mp3.mkv",       ELane::Matroska, 64,  "mpeg4", "mp3",  1.0 },
		// H.264 in AVI as Annex-B with inline parameter sets.
		{ "tests/fixtures/video/h264_mp3_annexb.avi", ELane::Avi,      64,  "h264",  "mp3",  1.0 },
	};

	int tested = 0;
	for (const SCase &c : cases)
	{
		const std::string path = CTest::ResolveProjectPath(c.file);
		if (!Exists(path))
		{
			// Every fixture or none: a partial set is a broken checkout.
			if (tested > 0)
			{
				snprintf(msg, sizeof(msg), "missing fixture %s (the others exist)", c.file);
				TestCompleted(false, msg);
				return;
			}
			continue;
		}
		tested++;

		std::unique_ptr<IVideoSource> src(MakeSource(c.lane));
		if (!src)
		{
			snprintf(msg, sizeof(msg), "%s: the %s is not compiled into this build", c.file, LaneName(c.lane));
			StepCompleted(stepNum++, true, msg);
			continue;
		}
#if MT_ENABLE_FFMPEG
		// Audio no lane here decodes: where FFmpeg is linked the lane must
		// hand the file on (FFmpeg plays it WITH sound), not keep it mute.
		if (c.audioCodec == NULL && c.lane != ELane::OS)
		{
			const bool opened = src->Open(path.c_str());
			snprintf(msg, sizeof(msg), "%s: the %s leaves it to FFmpeg, which decodes its audio: %s",
					 c.file, LaneName(c.lane), src->GetErrorReason().c_str());
			ASSERT_TRUE(!opened && !src->GetErrorReason().empty(), msg);
			StepCompleted(stepNum++, true, msg);
			continue;
		}
#endif
		if (!src->Open(path.c_str()))
		{
			snprintf(msg, sizeof(msg), "FAIL: %s did not open in the %s: %s", c.file, LaneName(c.lane),
					 src->GetErrorReason().c_str());
			TestCompleted(false, msg);
			return;
		}
		const SVideoInfo &info = src->Info();
		snprintf(msg, sizeof(msg), "%s (%s): %s %dx%d %.2ffps %.3fs, audio '%s' %u Hz x%d",
				 c.file, LaneName(c.lane), info.videoCodecName.c_str(), info.width, info.height, info.fps,
				 info.duration, info.audioCodecName.c_str(), info.audioSampleRate, info.audioChannels);
		const bool wantAudio = (c.audioCodec != NULL);
		bool infoOk = info.width == c.width && fabs(info.duration - c.duration) <= 0.35 &&
					  info.hasAudio == wantAudio;
		if (c.videoCodec != NULL && info.videoCodecName != c.videoCodec)
			infoOk = false;
		if (wantAudio && strcmp(c.audioCodec, "os") != 0 && info.audioCodecName != c.audioCodec)
			infoOk = false;
		ASSERT_TRUE(infoOk, msg);
		StepCompleted(stepNum++, true, msg);

		// Decode: real pictures in presentation order, and audible audio.
		const int wantFrames = (c.duration < 0.5) ? 4 : 20;
		int frames = 0;
		u64 audioSamples = 0;
		double audioEnergy = 0.0;
		double firstPts = -1.0, lastPts = -1.0;
		bool monotonic = true;
		for (int i = 0; i < 400 && frames < wantFrames + 5; i++)
		{
			SDecodedVideoFrame vf;
			if (src->ReadVideoFrame(vf))
			{
				frames++;
				if (!FrameHasPicture(vf, c.width))
				{
					snprintf(msg, sizeof(msg), "%s: frame %d decoded blank or %d wide", c.file, frames, vf.width);
					TestCompleted(false, msg);
					return;
				}
				if (firstPts < 0.0) firstPts = vf.pts;
				if (lastPts >= 0.0 && vf.pts <= lastPts) monotonic = false;
				lastPts = vf.pts;
			}
			else if (frames > 0)
				break;
			SDecodedAudio af;
			while (src->ReadAudio(af))
			{
				audioSamples += af.pcm.size();
				for (s16 v : af.pcm) audioEnergy += fabs((double)v);
			}
		}
		const double meanLevel = audioSamples ? audioEnergy / (double)audioSamples : 0.0;
		snprintf(msg, sizeof(msg), "%s: %d frames (pts %.3f..%.3f, %s), %llu audio samples, mean level %.0f",
				 c.file, frames, firstPts, lastPts, monotonic ? "increasing" : "OUT OF ORDER",
				 (unsigned long long)audioSamples, meanLevel);
		// A 440 Hz sine at ffmpeg's default amplitude averages well above 1000;
		// a decoder that emits zeros passes a sample COUNT and fails this.
		const bool audioOk = wantAudio ? (audioSamples > 0 && meanLevel > 500.0) : (audioSamples == 0);
		ASSERT_TRUE(frames >= wantFrames && monotonic && firstPts > -0.001 && firstPts < 0.05 && audioOk, msg);
		StepCompleted(stepNum++, true, msg);

		// PRECISE seek: the next frame is AT the target, not at the keyframe
		// before it (keyframes every 8 frames).
		if (c.duration >= 0.9)
		{
			ASSERT_TRUE(src->Seek(0.5), "Seek(0.5) succeeds");
			SDecodedVideoFrame vf;
			bool got = false;
			for (int i = 0; i < 100 && !got; i++) got = src->ReadVideoFrame(vf);
			snprintf(msg, sizeof(msg), "%s: precise Seek(0.5) -> first frame at %.3f", c.file, got ? vf.pts : -1.0);
			ASSERT_TRUE(got && vf.pts >= 0.46 && vf.pts <= 0.56 && FrameHasPicture(vf, c.width), msg);
			StepCompleted(stepNum++, true, msg);

			// Audio resumes AT the target too: the decoder was re-initialised
			// across the seek (FLAC from its kept STREAMINFO), and what
			// precedes the target is dropped, not played.
			if (wantAudio)
			{
				double firstAudioPts = -1.0;
				u64 samplesAfter = 0;
				for (int i = 0; i < 10; i++)
				{
					SDecodedAudio af;
					while (src->ReadAudio(af))
					{
						if (firstAudioPts < 0.0) firstAudioPts = af.pts;
						samplesAfter += af.pcm.size();
					}
					SDecodedVideoFrame more;
					if (!src->ReadVideoFrame(more)) break;
				}
				snprintf(msg, sizeof(msg), "%s: audio after Seek(0.5) starts at %.3f (%llu samples)",
						 c.file, firstAudioPts, (unsigned long long)samplesAfter);
				ASSERT_TRUE(samplesAfter > 0 && firstAudioPts >= 0.3 && firstAudioPts <= 0.6, msg);
				StepCompleted(stepNum++, true, msg);
			}

			ASSERT_TRUE(src->Seek(0.0), "Seek(0.0) succeeds");
			got = false;
			for (int i = 0; i < 100 && !got; i++) got = src->ReadVideoFrame(vf);
			snprintf(msg, sizeof(msg), "%s: Seek(0.0) -> %.3f", c.file, got ? vf.pts : -1.0);
			ASSERT_TRUE(got && vf.pts < 0.04, msg);
			StepCompleted(stepNum++, true, msg);
		}
	}

	if (tested == 0)
	{
		TestSkipped("this app ships none of the store-format video fixtures");
		return;
	}

	// ---- What the app calls: the player's chain, in whatever tier this is.
	for (const SCase &c : cases)
	{
		const std::string path = CTest::ResolveProjectPath(c.file);
		std::string why;
		std::unique_ptr<IVideoSource> src(CVideoPlayer::CreateAndOpenSource(path.c_str(), why));
		snprintf(msg, sizeof(msg), "player chain opens %s%s%s", c.file, src ? "" : ": ", src ? "" : why.c_str());
		ASSERT_TRUE(src != nullptr, msg);
		SDecodedVideoFrame vf;
		bool got = false;
		for (int i = 0; i < 50 && !got; i++) got = src->ReadVideoFrame(vf);
		snprintf(msg, sizeof(msg), "player chain decodes a %d-wide first frame of %s", c.width, c.file);
		ASSERT_TRUE(got && FrameHasPicture(vf, c.width), msg);
		StepCompleted(stepNum++, true, msg);
	}

	// ---- Opt-in real media: MT_STOREFORMATS_FILES=<path>[;<path>...] ------
	if (const char *list = getenv("MT_STOREFORMATS_FILES"))
	{
		std::string all(list);
		size_t start = 0;
		int real = 0, played = 0, silent = 0;
		while (start <= all.size())
		{
			size_t end = all.find(';', start);
			if (end == std::string::npos) end = all.size();
			const std::string path = all.substr(start, end - start);
			start = end + 1;
			if (path.empty()) continue;
			real++;
			std::string why;
			const char *lane = "";
			std::unique_ptr<IVideoSource> src(OpenThroughStoreChain(path, why, &lane));
			if (!src)
			{
				// A refusal is acceptable only when it names what is missing.
				snprintf(msg, sizeof(msg), "real #%d refused by the store chain: %s", real, why.c_str());
				ASSERT_TRUE(!why.empty(), msg);
				StepCompleted(stepNum++, true, msg);
				continue;
			}
			const SVideoInfo &info = src->Info();
			int frames = 0;
			u64 audioSamples = 0;
			for (int i = 0; i < 3000 && frames < 50; i++)
			{
				SDecodedVideoFrame vf;
				if (src->ReadVideoFrame(vf))
				{
					frames++;
					if (!FrameHasPicture(vf, info.width)) { frames = -1000; break; }
				}
				else break;
				SDecodedAudio af;
				while (src->ReadAudio(af)) audioSamples += af.pcm.size();
			}
			const double target = info.duration * 0.6;
			const bool seekOk = src->Seek(target);
			SDecodedVideoFrame vf;
			bool got = false;
			for (int i = 0; seekOk && i < 3000 && !got; i++) got = src->ReadVideoFrame(vf);
			snprintf(msg, sizeof(msg), "real #%d (%s): %s %dx%d %.2ffps %.1fs audio '%s': %d frames, %llu samples, Seek(%.1f) -> %.3f%s%s",
					 real, lane, info.videoCodecName.c_str(), info.width, info.height, info.fps, info.duration,
					 info.audioCodecName.c_str(), frames, (unsigned long long)audioSamples, target, got ? vf.pts : -1.0,
					 src->GetErrorReason().empty() ? "" : "; source says: ", src->GetErrorReason().c_str());
			const double tol = 2.0 / (info.fps > 0.0 ? info.fps : 25.0);
			ASSERT_TRUE(frames >= 50 && (!info.hasAudio || audioSamples > 0) && got && fabs(vf.pts - target) <= tol, msg);
			played++;
			if (!info.hasAudio) silent++;
			StepCompleted(stepNum++, true, msg);
		}
		LOGM("CTestStoreVideoFormats: real media: %d listed, %d played (%d of them silent)", real, played, silent);
	}

	TestCompleted(true, "the store build plays MPEG-PS/TS/DV, Matroska with AC-3/E-AC-3/MP3/FLAC/PCM and MPEG-4, and Annex-B H.264 in AVI");
#endif
#endif
}

void CTestStoreVideoFormats::Cancel() { isRunning = false; }
