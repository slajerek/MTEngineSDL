#include "CTestFlvLane.h"
#include "CVideoSourceFlv.h"
#include "SYS_Defs.h"
#include "DBG_Log.h"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#define ASSERT_TRUE(cond, msg) do { if (!(cond)) { TestCompleted(false, (msg)); return; } } while (0)

CTestFlvLane::CTestFlvLane()  {}
CTestFlvLane::~CTestFlvLane() {}

namespace
{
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
}

void CTestFlvLane::Run(ITestCallback *callback)
{
	this->callback = callback;
	isRunning = true;

	int stepNum = 1;
	char msg[512];

	struct SCase
	{
		const char *file;
		int width, height;
		const char *audio;
		double duration;       // expected, +-0.35
		bool gop8;             // a keyframe every 8 frames, or one keyframe in all
	};
	const SCase cases[] = {
		// onMetaData with a keyframes table the lane verifies and adopts.
		{ "tests/fixtures/video/h264_aac_kfindex.flv",   64, 64, "aac", 1.0, true },
		// No onMetaData at all, odd size: SPS cropping, tail duration,
		// on-demand seek index.
		{ "tests/fixtures/video/h264_aac_nometa.flv",    62, 46, "aac", 1.0, true },
		// MP3 through the OS compressed-audio decoder.
		{ "tests/fixtures/video/h264_mp3.flv",           64, 64, "mp3", 1.0, true },
		// THE REPORTED SHAPE: Flash video under an .avi name.
		// One keyframe in the whole clip (x264's default GOP outlasts it).
		{ "tests/fixtures/video/h264_aac_flv_named.avi", 64, 64, "aac", 1.0, false },
	};

	int tested = 0;
	for (const SCase &c : cases)
	{
		const std::string path = CTest::ResolveProjectPath(c.file);
		if (!Exists(path))
		{
			// Every fixture or none: a partial set is a broken checkout, and
			// silently testing three of four would hide it.
			if (tested > 0)
			{
				snprintf(msg, sizeof(msg), "missing fixture %s (the others exist)", c.file);
				TestCompleted(false, msg);
				return;
			}
			continue;
		}
		tested++;

		ASSERT_TRUE(CVideoSourceFlv::CanProbablyOpen(path.c_str()), "the lane claims .flv and .avi");

#if !defined(__APPLE__) && !defined(_WIN32)
		// No OS decoder here: the lane must REFUSE, with a reason, so the
		// player's chain falls through to FFmpeg in a private build.
		{
			CVideoSourceFlv refuser;
			const bool openedHere = refuser.Open(path.c_str());
			snprintf(msg, sizeof(msg), "%s: refused here, as it must be: %s", c.file, refuser.GetErrorReason().c_str());
			ASSERT_TRUE(!openedHere && !refuser.GetErrorReason().empty(),
						"an FLV must be REFUSED where no OS decoder exists, not opened black");
			StepCompleted(stepNum++, true, msg);
			continue;
		}
#endif

		CVideoSourceFlv src;
		if (!src.Open(path.c_str()))
		{
			snprintf(msg, sizeof(msg), "FAIL: %s did not open: %s", c.file, src.GetErrorReason().c_str());
			TestCompleted(false, msg);
			return;
		}
		const SVideoInfo &info = src.Info();
		snprintf(msg, sizeof(msg), "%s: %s %dx%d %.2ffps %.3fs, audio '%s' %u Hz x%d",
				 c.file, info.videoCodecName.c_str(), info.width, info.height, info.fps, info.duration,
				 info.audioCodecName.c_str(), info.audioSampleRate, info.audioChannels);
		if (info.videoCodecName != "h264" || info.width != c.width || info.height != c.height ||
			info.audioCodecName != c.audio || !info.hasAudio || fabs(info.duration - c.duration) > 0.35)
		{
			TestCompleted(false, msg);
			return;
		}
		StepCompleted(stepNum++, true, msg);

		// Decode: real pictures, presentation order (B-frames reordered by
		// the decoder from the composition offsets), and audio.
		int frames = 0, audioBlocks = 0;
		u64 audioSamples = 0;
		u32 audioRate = 0;
		double firstPts = -1.0, lastPts = -1.0;
		bool monotonic = true;
		for (int i = 0; i < 400 && frames < 25; i++)
		{
			SDecodedVideoFrame vf;
			if (src.ReadVideoFrame(vf))
			{
				frames++;
				if (!FrameHasPicture(vf, c.width) || vf.height != c.height)
				{
					snprintf(msg, sizeof(msg), "%s: frame %d decoded blank or %dx%d", c.file, frames, vf.width, vf.height);
					TestCompleted(false, msg);
					return;
				}
				if (firstPts < 0.0) firstPts = vf.pts;
				if (lastPts >= 0.0 && vf.pts <= lastPts) monotonic = false;
				lastPts = vf.pts;
			}
			SDecodedAudio af;
			while (src.ReadAudio(af))
			{
				audioBlocks++;
				audioSamples += af.pcm.size();
				if (audioRate == 0) audioRate = af.sampleRate;
			}
		}
		snprintf(msg, sizeof(msg), "%s: %d frames (pts %.3f..%.3f, %s), %d audio blocks / %llu samples at %u Hz",
				 c.file, frames, firstPts, lastPts, monotonic ? "increasing" : "OUT OF ORDER",
				 audioBlocks, (unsigned long long)audioSamples, (unsigned)audioRate);
		if (frames < 20 || !monotonic || firstPts < -0.001 || firstPts > 0.05 ||
			audioBlocks == 0 || audioSamples == 0 || audioRate != 44100)
		{
			TestCompleted(false, msg);
			return;
		}
		StepCompleted(stepNum++, true, msg);

		// PRECISE seek: the next frame is AT the target, not at the keyframe
		// before it (keyframes every 8 frames = 0.267 s, so a keyframe landing
		// would report ~0.267).
		{
			ASSERT_TRUE(src.Seek(0.5), "Seek(0.5) succeeds");
			SDecodedVideoFrame vf;
			bool got = false;
			for (int i = 0; i < 100 && !got; i++) got = src.ReadVideoFrame(vf);
			snprintf(msg, sizeof(msg), "%s: precise Seek(0.5) -> first frame at %.3f", c.file, got ? vf.pts : -1.0);
			ASSERT_TRUE(got && vf.pts >= 0.48 && vf.pts <= 0.56, msg);
			StepCompleted(stepNum++, true, msg);
		}

		// FAST seek lands ON the keyframe and says where.
		{
			double landed = -1.0;
			ASSERT_TRUE(src.SeekFast(0.5, &landed), "SeekFast(0.5) succeeds");
			SDecodedVideoFrame vf;
			bool got = false;
			for (int i = 0; i < 100 && !got; i++) got = src.ReadVideoFrame(vf);
			snprintf(msg, sizeof(msg), "%s: SeekFast(0.5) landed at %.3f, first frame %.3f",
					 c.file, landed, got ? vf.pts : -1.0);
			ASSERT_TRUE(got && landed >= 0.0 && landed <= 0.5 && fabs(vf.pts - landed) < 0.04, msg);
			StepCompleted(stepNum++, true, msg);
		}

		// FORWARD keyframe seek: at or after the target -- or, in a clip with
		// one keyframe, an honest false that leaves *outLandedPts untouched
		// (IVideoSource.h), so the player falls back to a precise seek.
		{
			double landed = -1.0;
			const bool ok = src.SeekFastForward(0.3, &landed);
			snprintf(msg, sizeof(msg), "%s: SeekFastForward(0.3) %s at %.3f", c.file,
					 ok ? "landed" : "found no later keyframe, landed untouched", landed);
			if (c.gop8)
				ASSERT_TRUE(ok && landed >= 0.3 - 1e-3 && landed < 0.7, msg);
			else
				ASSERT_TRUE(!ok && landed == -1.0, msg);
			StepCompleted(stepNum++, true, msg);
		}

		// Back to the head: the first frame again.
		{
			ASSERT_TRUE(src.Seek(0.0), "Seek(0.0) succeeds");
			SDecodedVideoFrame vf;
			bool got = false;
			for (int i = 0; i < 100 && !got; i++) got = src.ReadVideoFrame(vf);
			snprintf(msg, sizeof(msg), "%s: Seek(0.0) -> %.3f", c.file, got ? vf.pts : -1.0);
			ASSERT_TRUE(got && vf.pts < 0.04, msg);
			StepCompleted(stepNum++, true, msg);
		}
	}

	if (tested == 0)
	{
		TestSkipped("this app ships no tests/fixtures/video/*.flv");
		return;
	}

	// ---- Refusals, by name ----
	{
		const std::string path = CTest::ResolveProjectPath("tests/fixtures/video/flv1_mp3.flv");
		if (Exists(path))
		{
			CVideoSourceFlv src;
			const bool opened = src.Open(path.c_str());
			snprintf(msg, sizeof(msg), "Sorenson Spark FLV refused: %s", src.GetErrorReason().c_str());
			ASSERT_TRUE(!opened, "a Sorenson Spark FLV must be refused (no OS decoder anywhere)");
#if defined(__APPLE__) || defined(_WIN32)
			ASSERT_TRUE(src.GetErrorReason().find("Sorenson") != std::string::npos,
						"the refusal names the codec, so a user is told which one it was");
#endif
			StepCompleted(stepNum++, true, msg);
		}
	}
	{
		const std::string path = CTest::ResolveProjectPath("tests/fixtures/video/mpeg4_mp3.avi");
		if (Exists(path))
		{
			CVideoSourceFlv src;
			const bool opened = src.Open(path.c_str());
			snprintf(msg, sizeof(msg), "a real AVI is declined: %s", src.GetErrorReason().c_str());
			ASSERT_TRUE(!opened && src.GetErrorReason() == "not an FLV file", msg);
			StepCompleted(stepNum++, true, msg);
		}
	}

	// ---- A truncated file: opens or refuses, never crashes or hangs ----
	{
		const std::string full = CTest::ResolveProjectPath("tests/fixtures/video/h264_aac_kfindex.flv");
		std::vector<u8> bytes;
		if (FILE *f = fopen(full.c_str(), "rb"))
		{
			u8 buf[4096];
			size_t n;
			while ((n = fread(buf, 1, sizeof(buf), f)) > 0) bytes.insert(bytes.end(), buf, buf + n);
			fclose(f);
		}
		ASSERT_TRUE(bytes.size() > 4000, "kfindex fixture readable for the truncation case");
		std::error_code ec;
		const std::filesystem::path tmp = std::filesystem::temp_directory_path(ec) / "mt_flvlane_truncated.flv";
		const std::string tmpPath = tmp.string();
		for (size_t cut : { (size_t)20, (size_t)600, bytes.size() / 2, bytes.size() - 7 })
		{
			if (FILE *f = fopen(tmpPath.c_str(), "wb"))
			{
				fwrite(bytes.data(), 1, cut, f);
				fclose(f);
			}
			CVideoSourceFlv src;
			int frames = 0;
			if (src.Open(tmpPath.c_str()))
			{
				SDecodedVideoFrame vf;
				for (int i = 0; i < 200; i++)
					if (src.ReadVideoFrame(vf)) frames++;
					else break;
				src.Seek(0.9);
				for (int i = 0; i < 50; i++)
					if (!src.ReadVideoFrame(vf)) break;
			}
			snprintf(msg, sizeof(msg), "truncated at %zu bytes: %s, %d frames",
					 cut, frames > 0 ? "plays what is there" : "refused cleanly", frames);
			StepCompleted(stepNum++, true, msg);
		}
		std::filesystem::remove(tmp, ec);
	}

	// ---- Opt-in real media: MT_FLVLANE_FILES=<path>[;<path>...] ----
	// Synthetic fixtures come from one muxer; real FLVs come from a dozen
	// (flvtool2, flvtool++, Flash Media Server, yamdi...) and disagree about
	// metadata, sequence-header placement and timestamps. Every H.264 file
	// listed must open, decode 50 frames with picture, and seek precisely;
	// a refusal is acceptable only if it NAMES a codec the OS cannot decode.
#if defined(__APPLE__) || defined(_WIN32)
	if (const char *list = getenv("MT_FLVLANE_FILES"))
	{
		std::string all(list);
		size_t start = 0;
		int real = 0;
		while (start <= all.size())
		{
			size_t end = all.find(';', start);
			if (end == std::string::npos) end = all.size();
			const std::string path = all.substr(start, end - start);
			start = end + 1;
			if (path.empty()) continue;
			real++;
			CVideoSourceFlv src;
			if (!src.Open(path.c_str()))
			{
				const std::string &why = src.GetErrorReason();
				snprintf(msg, sizeof(msg), "real #%d refused: %s", real, why.c_str());
				const bool named = why.find("no OS decoder for this FLV's video codec") != std::string::npos ||
								   why == "not an FLV file";
				ASSERT_TRUE(named, msg);
				StepCompleted(stepNum++, true, msg);
				continue;
			}
			const SVideoInfo &info = src.Info();
			int frames = 0, audioBlocks = 0;
			for (int i = 0; i < 2000 && frames < 50; i++)
			{
				SDecodedVideoFrame vf;
				if (src.ReadVideoFrame(vf))
				{
					frames++;
					if (!FrameHasPicture(vf, info.width)) { frames = -1000; break; }
				}
				else break;
				SDecodedAudio af;
				while (src.ReadAudio(af)) audioBlocks++;
			}
			const double target = info.duration * 0.6;
			bool seekOk = src.Seek(target);
			SDecodedVideoFrame vf;
			bool got = false;
			for (int i = 0; seekOk && i < 2000 && !got; i++) got = src.ReadVideoFrame(vf);
			snprintf(msg, sizeof(msg), "real #%d: %dx%d %.2ffps %.1fs audio '%s': %d frames, %d audio blocks, Seek(%.1f) -> %.3f",
					 real, info.width, info.height, info.fps, info.duration, info.audioCodecName.c_str(),
					 frames, audioBlocks, target, got ? vf.pts : -1.0);
			const double tol = 2.0 / (info.fps > 0.0 ? info.fps : 25.0);
			ASSERT_TRUE(frames >= 50 && (!info.hasAudio || audioBlocks > 0) &&
						got && fabs(vf.pts - target) <= tol, msg);
			StepCompleted(stepNum++, true, msg);
		}
	}
#endif

#if !defined(__APPLE__) && !defined(_WIN32)
	TestCompleted(true, "the FLV lane demuxes here and correctly refuses: no OS decoder on this platform");
#else
	TestCompleted(true, "the FLV lane plays H.264 with AAC and MP3, seeks precisely, and refuses by name");
#endif
}

void CTestFlvLane::Cancel() { isRunning = false; }
