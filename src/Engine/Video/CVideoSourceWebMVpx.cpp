#include "CVideoSourceWebMVpx.h"
// The whole TU is capability-gated (unification plan Phase 2, 2026-08-31):
// at MT_ENABLE_WEBM_VPX=0 the video-codecs archive is a stub with no vpx/opus
// symbols, and the nestegg/vpx include dirs may not exist at all.
#if MT_ENABLE_WEBM_VPX
#include "DBG_Log.h"

#include <cstring>
#include <string>

// nestegg (WebM demuxer)
extern "C" {
#include <nestegg/nestegg.h>
}

// libvpx (VP9 decoder)
#include <vpx/vpx_codec.h>
#include <vpx/vpx_decoder.h>
#include <vpx/vpx_image.h>
#include <vpx/vp8dx.h>

// Opus audio decoder
#include <opus/opus.h>

// Vorbis audio decoder -- the SAME vendored Tremor that CSlrMusicFileOgg uses
// for .ogg files, driven through its low-level synthesis API because WebM
// delivers the three setup headers as codec_data rather than as Ogg pages.
extern "C" {
#include "tremor-ivorbiscodec.h"
}

// The packet-decoder path. Both headers compile to nothing off their platform,
// and the members they back are guarded the same way.
#include "IVideoPacketDecoder.h"
#include "MT_AnnexB.h"
#if defined(__APPLE__)
#include "CVideoDecoderHEVCVT.h"
#include "CAudioDecoderAACApple.h"
#include "CAudioDecoderCompressedApple.h"
#elif defined(_WIN32)
#include "CVideoDecoderHEVCMF.h"
#include "CAudioDecoderAACMF.h"
#include "CAudioDecoderCompressedMF.h"
#endif

// ============================================================================
// Platform-compatible 64-bit file I/O
// ============================================================================
#ifdef _WIN32
  #define ne_fseek(fp, offset, whence) _fseeki64(fp, offset, whence)
  #define ne_ftell(fp) _ftelli64(fp)
#else
  #define ne_fseek(fp, offset, whence) fseeko(fp, offset, whence)
  #define ne_ftell(fp) ftello(fp)
#endif

// ============================================================================
// nestegg I/O callbacks
// ============================================================================
static int nestegg_io_read(void *buffer, size_t length, void *userdata)
{
	FILE *fp = static_cast<FILE *>(userdata);
	size_t bytesRead = fread(buffer, 1, length, fp);
	if (bytesRead == length)
		return 1;
	if (feof(fp))
		return 0;
	return -1;
}

static int nestegg_io_seek(int64_t offset, int whence, void *userdata)
{
	FILE *fp = static_cast<FILE *>(userdata);
	int result = ne_fseek(fp, offset, whence);
	return (result == 0) ? 0 : -1;
}

static int64_t nestegg_io_tell(void *userdata)
{
	FILE *fp = static_cast<FILE *>(userdata);
	return static_cast<int64_t>(ne_ftell(fp));
}

// Clamp float to [-1.0, 1.0] range and convert to S16 (mirrors CVideoAudioChannel's
// own FloatToS16 helper -- kept local here since SDecodedAudio hands out s16 PCM).
static inline s16 FloatToS16(float sample)
{
	float clamped = sample;
	if (clamped > 1.0f) clamped = 1.0f;
	if (clamped < -1.0f) clamped = -1.0f;
	return (s16)(clamped * 32767.0f);
}

// ============================================================================
// Constructor / Destructor
// ============================================================================
CVideoSourceWebMVpx::CVideoSourceWebMVpx()
{
}

CVideoSourceWebMVpx::~CVideoSourceWebMVpx()
{
	Close();
}

// ============================================================================
// Open
// ============================================================================
bool CVideoSourceWebMVpx::CanProbablyOpen(const char *filePath)
{
	if (filePath == NULL || filePath[0] == '\0')
		return false;
	std::string p(filePath);
	size_t dot = p.find_last_of('.');
	if (dot == std::string::npos)
		return false;
	std::string ext = p.substr(dot);
	for (char &c : ext)
		c = (char)tolower((unsigned char)c);
	// .mkv IS claimed now (tracker 3.10). It was deliberately absent while this
	// source wired up only VP9 and Opus, because claiming it would have routed
	// a perfectly good H.264-in-Matroska file to a lane that could not decode
	// it. The lane is wider than that now -- see the class comment -- so the
	// claim is honest. Open() still refuses a file whose codecs it cannot
	// decode, and refusing is what lets CVideoPlayer's chain fall through to
	// FFmpeg in a private build.
	return ext == ".webm" || ext == ".mkv" || ext == ".mka";
}

bool CVideoSourceWebMVpx::Open(const char *filePath)
{
	LOGD("CVideoSourceWebMVpx::Open: %s", filePath);

	Close();

	// Open file
	fileHandle = fopen(filePath, "rb");
	if (!fileHandle)
	{
		LOGError("CVideoSourceWebMVpx::Open: failed to open file '%s'", filePath);
		errorReason = "failed to open file";
		return false;
	}

	// Setup nestegg I/O
	nestegg_io io;
	io.read = nestegg_io_read;
	io.seek = nestegg_io_seek;
	io.tell = nestegg_io_tell;
	io.userdata = fileHandle;

	// Initialize nestegg demuxer
	int ret = nestegg_init(&demuxCtx, io, nullptr, -1);
	if (ret != 0)
	{
		LOGError("CVideoSourceWebMVpx::Open: nestegg_init failed for '%s'", filePath);
		fclose(fileHandle);
		fileHandle = nullptr;
		errorReason = "nestegg_init failed";
		return false;
	}

	// Get duration (in nanoseconds)
	uint64_t durationNs = 0;
	if (nestegg_duration(demuxCtx, &durationNs) == 0)
	{
		info.duration = static_cast<double>(durationNs) / 1000000000.0;
	}
	else
	{
		info.duration = 0.0;
		LOGWarning("CVideoSourceWebMVpx::Open: could not determine duration");
	}

	// Enumerate tracks
	unsigned int numTracks = 0;
	nestegg_track_count(demuxCtx, &numTracks);

	LOGD("CVideoSourceWebMVpx::Open: found %u tracks, duration=%.2f sec", numTracks, info.duration);

	videoTrack = -1;
	audioTrack = -1;
	bool sawAudioTrack = false;

	for (unsigned int i = 0; i < numTracks; i++)
	{
		int trackType = nestegg_track_type(demuxCtx, i);
		if (trackType == NESTEGG_TRACK_AUDIO)
			sawAudioTrack = true;
		int trackCodecId = nestegg_track_codec_id(demuxCtx, i);

		if (trackType == NESTEGG_TRACK_VIDEO && videoTrack < 0)
		{
			// H.264 / HEVC in Matroska: demuxed here, decoded by the OS. The
			// CodecPrivate for these track types IS the avcC/hvcC
			// configuration record -- the exact bytes VideoToolbox and Media
			// Foundation want -- which is why this needs no bitstream surgery.
			const bool isPacketCodec = (trackCodecId == NESTEGG_CODEC_AVC ||
										trackCodecId == NESTEGG_CODEC_HEVC);
			if (isPacketCodec)
			{
				nestegg_video_params videoParams;
				memset(&videoParams, 0, sizeof(videoParams));
				nestegg_track_video_params(demuxCtx, i, &videoParams);

				unsigned char *cp = nullptr;
				size_t cpLen = 0;
				if (nestegg_track_codec_data(demuxCtx, i, 0, &cp, &cpLen) != 0 ||
					cp == nullptr || cpLen == 0)
				{
					// Annex-B-in-Matroska exists but is rare and neither OS
					// decoder takes it without a configuration record. Refuse
					// the TRACK, not silently the picture.
					LOGWarning("CVideoSourceWebMVpx::Open: video track %u has no CodecPrivate "
							   "(raw Annex-B in Matroska is not supported)", i);
				}
				else
				{
					videoTrack = static_cast<int>(i);
					videoCodec = (trackCodecId == NESTEGG_CODEC_AVC)
							   ? EMediaCodecId::H264 : EMediaCodecId::HEVC;
					videoCodecPrivate.assign(cp, cp + cpLen);

					info.width = static_cast<int>(videoParams.width);
					info.height = static_cast<int>(videoParams.height);
					uint64_t defaultDuration = 0;
					if (nestegg_track_default_duration(demuxCtx, i, &defaultDuration) == 0 &&
						defaultDuration > 0)
					{
						info.fps = 1000000000.0 / static_cast<double>(defaultDuration);
					}
					info.videoCodecName = (videoCodec == EMediaCodecId::H264) ? "h264" : "hevc";

					// The bitstream carries the real colour description and
					// neither OS decoder reports it back here, so this is the
					// same resolution heuristic the vpx path falls back to
					// when the stream says UNKNOWN -- least-wrong, and stated
					// rather than pretended.
					info.colorSpace = (info.height >= 720 || info.width >= 1280) ? 2 : 1;
					info.fullRange = false;

					LOGD("CVideoSourceWebMVpx::Open: video track %d: %s %dx%d, fps=%.2f, "
						 "%zu bytes of %s", videoTrack, info.videoCodecName.c_str(),
						 info.width, info.height, info.fps, cpLen,
						 (videoCodec == EMediaCodecId::H264) ? "avcC" : "hvcC");
				}
			}
			else if (trackCodecId == NESTEGG_CODEC_VP9 || trackCodecId == NESTEGG_CODEC_VP8)
			{
				// VP8 IS ACCEPTED NOW, and it is free. The lane refused it for
				// years because libvpx was configured `--disable-vp8-decoder`
				// -- a licensing decision applied to the wrong library. libvpx
				// is BSD-3 and VP8 carries Google's irrevocable royalty-free
				// grant, so it is store-safe by exactly the standard that
				// admits the VP9 beside it. (Tracker 2.11.)
				vpxIsVP8 = (trackCodecId == NESTEGG_CODEC_VP8);
				videoTrack = static_cast<int>(i);

				nestegg_video_params videoParams;
				nestegg_track_video_params(demuxCtx, i, &videoParams);
				info.width = static_cast<int>(videoParams.width);
				info.height = static_cast<int>(videoParams.height);

				// Check for alpha mode in video params
				if (videoParams.alpha_mode != 0)
				{
					info.hasAlpha = true;
				}

				// Estimate FPS from default duration
				uint64_t defaultDuration = 0;
				if (nestegg_track_default_duration(demuxCtx, i, &defaultDuration) == 0 && defaultDuration > 0)
				{
					info.fps = 1000000000.0 / static_cast<double>(defaultDuration);
				}

				info.videoCodecName = vpxIsVP8 ? "vp8" : "vp9";

				LOGD("CVideoSourceWebMVpx::Open: video track %d: %s %dx%d, fps=%.2f, alpha=%d",
					 videoTrack, info.videoCodecName.c_str(), info.width, info.height,
					 info.fps, info.hasAlpha ? 1 : 0);
			}
			else
			{
				// MPEG-4 Part 2 (DivX/XviD) in Matroska: V_MPEG4/ISO/ASP (or SP,
				// AP). CodecPrivate is the VOS/VOL header -- the same bytes the
				// AVI lane takes from its first chunk -- and the same OS
				// decoders read it (2026-10-17).
				char *idString = nullptr;
				nestegg_track_codec_string(demuxCtx, i, &idString);
				const bool isMpeg4Part2 = idString != nullptr &&
					strncmp(idString, "V_MPEG4/ISO/", 12) == 0 &&
					strcmp(idString, "V_MPEG4/ISO/AVC") != 0;
				unsigned char *cp = nullptr;
				size_t cpLen = 0;
				if (isMpeg4Part2 &&
					nestegg_track_codec_private(demuxCtx, i, &cp, &cpLen) == 0 && cp && cpLen > 0)
				{
					nestegg_video_params videoParams;
					memset(&videoParams, 0, sizeof(videoParams));
					nestegg_track_video_params(demuxCtx, i, &videoParams);
					videoTrack = static_cast<int>(i);
					videoCodec = EMediaCodecId::MPEG4Part2;
					videoCodecPrivate.assign(cp, cp + cpLen);
					info.width = static_cast<int>(videoParams.width);
					info.height = static_cast<int>(videoParams.height);
					uint64_t defaultDuration = 0;
					if (nestegg_track_default_duration(demuxCtx, i, &defaultDuration) == 0 &&
						defaultDuration > 0)
					{
						info.fps = 1000000000.0 / static_cast<double>(defaultDuration);
					}
					info.videoCodecName = "mpeg4";
					info.colorSpace = 1;   // SD-era codec: BT.601
					info.fullRange = false;
				}
				else
				{
					LOGWarning("CVideoSourceWebMVpx::Open: video track %u has codec '%s' "
							   "(this lane decodes VP8, VP9, H.264, HEVC and MPEG-4 Part 2)",
							   i, idString ? idString : "?");
				}
			}
		}
		else if (trackType == NESTEGG_TRACK_AUDIO && audioTrack < 0)
		{
			if (trackCodecId == NESTEGG_CODEC_OPUS)
			{
				audioTrack = static_cast<int>(i);
				info.hasAudio = true;

				nestegg_audio_params audioParams;
				nestegg_track_audio_params(demuxCtx, i, &audioParams);
				audioChannelCount = static_cast<int>(audioParams.channels);
				info.audioChannels = audioChannelCount;
				info.audioSampleRate = static_cast<u32>(audioParams.rate);
				info.audioCodecName = "opus";

				LOGD("CVideoSourceWebMVpx::Open: audio track %d: %d channels, rate=%u",
					 audioTrack, audioChannelCount, info.audioSampleRate);
			}
			else if (trackCodecId == NESTEGG_CODEC_VORBIS)
			{
				// Vorbis is free and Tremor is already vendored AND already
				// linked -- CSlrMusicFileOgg plays .ogg with it. Refusing it
				// here meant a VP8+Vorbis WebM, the most permissively licensed
				// video file that exists, needed FFmpeg to play. (Tracker 2.11.)
				nestegg_audio_params audioParams;
				memset(&audioParams, 0, sizeof(audioParams));
				nestegg_track_audio_params(demuxCtx, i, &audioParams);
				audioChannelCount = static_cast<int>(audioParams.channels);

				if (InitVorbisAudioDecoder(i))
				{
					audioTrack = static_cast<int>(i);
					info.hasAudio = true;
					info.audioChannels = audioChannelCount;
					info.audioSampleRate = static_cast<u32>(audioParams.rate);
					info.audioCodecName = "vorbis";
					LOGD("CVideoSourceWebMVpx::Open: audio track %d: Vorbis, %d channels, rate=%u",
						 audioTrack, audioChannelCount, info.audioSampleRate);
				}
				else
				{
					audioChannelCount = 0;
					LOGWarning("CVideoSourceWebMVpx::Open: Vorbis track %u has unusable setup "
							   "headers; continuing without audio", i);
				}
			}
			else if (trackCodecId == NESTEGG_CODEC_AAC)
			{
				// A_AAC's CodecPrivate IS the AudioSpecificConfig, which is
				// exactly what CAudioDecoderAACNative::Init wants. This is the
				// case that has no ADTS header to hand-parse and no esds box
				// to walk -- the reason tracker 4.6's ASC synthesis was never
				// needed here.
				unsigned char *cp = nullptr;
				size_t cpLen = 0;
				nestegg_audio_params audioParams;
				memset(&audioParams, 0, sizeof(audioParams));
				nestegg_track_audio_params(demuxCtx, i, &audioParams);

				if (nestegg_track_codec_data(demuxCtx, i, 0, &cp, &cpLen) == 0 &&
					cp != nullptr && cpLen > 0 && InitAacAudioDecoder(cp, cpLen))
				{
					audioTrack = static_cast<int>(i);
					info.hasAudio = true;
					audioChannelCount = static_cast<int>(audioParams.channels);
					info.audioChannels = audioChannelCount;
					info.audioSampleRate = static_cast<u32>(audioParams.rate);
					info.audioCodecName = "aac";
					LOGD("CVideoSourceWebMVpx::Open: audio track %d: AAC, %d channels, rate=%u",
						 audioTrack, audioChannelCount, info.audioSampleRate);
				}
				else
				{
					// Silent video beats no video: the picture is the point,
					// and a machine with no OS AAC decoder (Windows N) should
					// still see it.
					LOGWarning("CVideoSourceWebMVpx::Open: AAC track %u has no usable "
							   "AudioSpecificConfig or no OS decoder; continuing without audio", i);
				}
			}
			else if (!TryOpenExtraAudioTrack(i))
			{
				char *idString = nullptr;
				nestegg_track_codec_string(demuxCtx, i, &idString);
				LOGWarning("CVideoSourceWebMVpx::Open: audio track %u has codec '%s', which no "
						   "decoder here reads (Opus, Vorbis, AAC, MP3, MP2, AC-3, E-AC-3, FLAC, PCM); "
						   "continuing without audio", i, idString ? idString : "?");
			}
		}
	}

	// Header stripping (see the header): undone per packet; any other
	// ContentCompression cannot be, so the track is refused rather than fed
	// to a decoder as garbage.
	if (videoTrack >= 0 && !ReadStripPrefix(videoTrack, videoStripPrefix))
	{
		LOGError("CVideoSourceWebMVpx::Open: video track %d is zlib/bzlib/lzo-compressed, "
				 "which this lane does not decompress", videoTrack);
		videoTrack = -1;
	}
	if (audioTrack >= 0 && !ReadStripPrefix(audioTrack, audioStripPrefix))
	{
		LOGWarning("CVideoSourceWebMVpx::Open: audio track %d is zlib/bzlib/lzo-compressed; "
				   "continuing without audio", audioTrack);
		audioTrack = -1;
		info.hasAudio = false;
	}

	if (videoTrack < 0)
	{
		LOGError("CVideoSourceWebMVpx::Open: no decodable video track found in '%s'", filePath);
		nestegg_destroy(demuxCtx);
		demuxCtx = nullptr;
		fclose(fileHandle);
		fileHandle = nullptr;
		errorReason = "no decodable video track found";
		return false;
	}

	// Initialize decoders
	const bool usesPacketDecoder = (videoCodec != EMediaCodecId::Unknown);
	if (usesPacketDecoder)
	{
		if (!InitPacketVideoDecoder(videoCodecPrivate.data(), videoCodecPrivate.size()))
		{
			LOGError("CVideoSourceWebMVpx::Open: no OS decoder for %s", info.videoCodecName.c_str());
			const std::string why = "no OS decoder for " + info.videoCodecName;
			FreeResources();   // clears errorReason and info, so the reason is built first and set after
			errorReason = why;
			return false;
		}
	}
	else if (!InitVideoDecoder())
	{
		LOGError("CVideoSourceWebMVpx::Open: failed to initialize VP9 decoder");
		FreeResources();   // clears errorReason, so the reason is set after it
		errorReason = "failed to initialize VP9 decoder";
		return false;
	}

	// The AAC decoder was built during track enumeration (it has to be, to
	// know whether the track is usable at all); only Opus is initialised here.
	if (info.hasAudio && info.audioCodecName == "opus")
	{
		if (!InitAudioDecoder())
		{
			LOGWarning("CVideoSourceWebMVpx::Open: failed to initialize Opus decoder, continuing without audio");
			info.hasAudio = false;
			audioTrack = -1;
		}
	}

#if MT_ENABLE_FFMPEG
	// SILENT IS THE STORE BUILD'S ANSWER, NOT THE PRIVATE BUILD'S. Where
	// FFmpeg is linked it decodes DTS, TrueHD and the rest, and this
	// lane -- ahead of it in the player's chain -- must not keep a file it
	// can only play mute. Refusing hands it on with its sound.
	if (sawAudioTrack && !info.hasAudio)
	{
		LOGD("CVideoSourceWebMVpx::Open: '%s' has audio this lane cannot decode -- left to FFmpeg", filePath);
		FreeResources();   // clears errorReason, so the reason is set after it
		errorReason = "this lane cannot decode the file's audio; FFmpeg can";
		return false;
	}
#else
	(void)sawAudioTrack;
#endif

	errorReason.clear();

	LOGD("CVideoSourceWebMVpx::Open: successfully opened '%s'", filePath);
	return true;
}

// ============================================================================
// InitVideoDecoder
// ============================================================================
bool CVideoSourceWebMVpx::InitVideoDecoder()
{
	LOGD("CVideoSourceWebMVpx::InitVideoDecoder");

	vpxDecoder = new vpx_codec_ctx_t();
	memset(vpxDecoder, 0, sizeof(vpx_codec_ctx_t));

	vpx_codec_dec_cfg_t cfg;
	memset(&cfg, 0, sizeof(cfg));
	cfg.threads = 2;
	cfg.w = static_cast<unsigned int>(info.width);
	cfg.h = static_cast<unsigned int>(info.height);

	vpx_codec_err_t err = vpx_codec_dec_init(
		vpxDecoder, vpxIsVP8 ? vpx_codec_vp8_dx() : vpx_codec_vp9_dx(), &cfg, 0);
	if (err != VPX_CODEC_OK)
	{
		LOGError("CVideoSourceWebMVpx::InitVideoDecoder: vpx_codec_dec_init failed: %s", vpx_codec_err_to_string(err));
		delete vpxDecoder;
		vpxDecoder = nullptr;
		return false;
	}

	LOGD("CVideoSourceWebMVpx::InitVideoDecoder: %s decoder initialized (%dx%d, 2 threads)",
		 vpxIsVP8 ? "VP8" : "VP9", info.width, info.height);
	return true;
}

// ============================================================================
// InitAudioDecoder
// ============================================================================
bool CVideoSourceWebMVpx::InitAudioDecoder()
{
	LOGD("CVideoSourceWebMVpx::InitAudioDecoder: channels=%d, sampleRate=%u", audioChannelCount, info.audioSampleRate);

	if (audioChannelCount < 1 || audioChannelCount > 2)
	{
		LOGError("CVideoSourceWebMVpx::InitAudioDecoder: unsupported channel count %d (only mono/stereo supported)", audioChannelCount);
		return false;
	}

	int opusErr = 0;
	opusDecoder = opus_decoder_create(48000, audioChannelCount, &opusErr);
	if (opusErr != OPUS_OK || !opusDecoder)
	{
		LOGError("CVideoSourceWebMVpx::InitAudioDecoder: opus_decoder_create failed: %s", opus_strerror(opusErr));
		opusDecoder = nullptr;
		return false;
	}

	LOGD("CVideoSourceWebMVpx::InitAudioDecoder: Opus decoder initialized");
	return true;
}

// ============================================================================
// ReadVideoFrame
// ============================================================================
bool CVideoSourceWebMVpx::ReadVideoFrame(SDecodedVideoFrame &out)
{
	// One demuxer, two decode models -- dispatched once, here, rather than
	// branched at every step below.
	for (;;)
	{
		const bool got = (videoCodec == EMediaCodecId::Unknown) ? ReadVideoFrameVpx(out)
																: ReadVideoFramePacket(out);
		if (!got)
			return false;
		// PRECISE SEEK: a frame before the target was decoded only so the
		// target could be. Half a frame of tolerance absorbs the millisecond
		// rounding of Matroska timestamps.
		const double halfFrame = 0.5 / (info.fps > 0.0 ? info.fps : 60.0);
		if (skipUntilPts >= 0.0 && out.pts < skipUntilPts - halfFrame)
		{
			if (abortPredicate && abortPredicate())
			{
				errorReason.clear();
				return false;
			}
			continue;
		}
		skipUntilPts = -1.0;
		return true;
	}
}

// ============================================================================
// ReadNextVideoPacket -- the half that does NOT differ between the two paths
// ============================================================================
nestegg_packet *CVideoSourceWebMVpx::ReadNextVideoPacket()
{
	for (;;)
	{
		nestegg_packet *packet = nullptr;
		int ret = nestegg_read_packet(demuxCtx, &packet);
		if (ret <= 0 || !packet)
		{
			// ret == 0 means EOF, ret < 0 means error. An empty errorReason is
			// how the caller tells clean EOS from a failure.
			errorReason = (ret < 0) ? "nestegg_read_packet failed" : "";
			if (ret < 0)
				LOGWarning("CVideoSourceWebMVpx: nestegg_read_packet failed (%d)", ret);
			return nullptr;
		}

		unsigned int track = 0;
		nestegg_packet_track(packet, &track);
		if (static_cast<int>(track) == videoTrack)
			return packet;

		if (static_cast<int>(track) == audioTrack && info.hasAudio)
		{
			if (info.audioCodecName == "aac")
				DecodeAudioPacketAAC(packet);
			else if (info.audioCodecName == "vorbis")
				DecodeAudioPacketVorbis(packet);
			else if (pcmBits > 0)
				DecodeAudioPacketPcm(packet);
			else if (compressedAudioCodec != EMediaCodecId::Unknown)
				DecodeAudioPacketCompressed(packet);
			else
				DecodeAudioPacket(packet);
		}
		nestegg_free_packet(packet);
	}
}

bool CVideoSourceWebMVpx::ReadVideoFrameVpx(SDecodedVideoFrame &out)
{
	// Demux and decode packets until we have at least one video frame queued,
	// or we hit real end-of-stream/error. Audio packets encountered along the
	// way are decoded and queued for ReadAudio().
	while (pendingVideoImages.empty())
	{
		// First finish decoding chunks of the current video packet, if any
		if (currentVideoPacket)
		{
			if (currentVideoPacketChunk < currentVideoPacketNumChunks)
			{
				DecodeNextVideoChunk();
				continue;
			}
			FreeCurrentVideoPacket();
		}

		nestegg_packet *packet = ReadNextVideoPacket();
		if (!packet)
			return false;

		// Adopt as the current video packet; chunks are decoded lazily above
		AdoptVideoPacket(packet);
	}

	SPendingVideoImage pending = pendingVideoImages.front();
	pendingVideoImages.pop_front();

	vpx_image_t *img = pending.img;

	// Store color space/range info (only known once the bitstream is decoded).
	// The vpx value is ALREADY the engine's normalized convention (VPX_CS_*)
	// -- do NOT route it through VideoColor_NormalizeMatrix, whose input is
	// the FFmpeg convention (the two disagree on the meaning of 1 and 2).
	// CM-E: only the UNKNOWN(0) -> resolution-heuristic step applies here.
	vpxColorSpace = img->cs;
	vpxColorRange = img->range;
	// SMPTE_240 (4) folds into the 709 family, matching the FFmpeg-side fold
	// (its coefficients are 709's, not 601's); SMPTE_170 (3) and SRGB (7)
	// land on the consumers' 601 else-branch, which is right for 170 and the
	// least-wrong answer for the never-seen-in-practice sRGB-tagged YUV case.
	info.colorSpace = (vpxColorSpace == 4)
						  ? 2
						  : (vpxColorSpace != 0)
						  ? vpxColorSpace
						  : (((int)img->d_h >= 720 || (int)img->d_w >= 1280) ? 2 : 1);
	info.fullRange = (vpxColorRange == 1);

	bool frameHasAlpha = (info.hasAlpha && img->planes[VPX_PLANE_ALPHA] != nullptr);

	out.plane[0] = img->planes[VPX_PLANE_Y];
	out.plane[1] = img->planes[VPX_PLANE_U];
	out.plane[2] = img->planes[VPX_PLANE_V];
	out.plane[3] = frameHasAlpha ? img->planes[VPX_PLANE_ALPHA] : nullptr;
	out.stride[0] = img->stride[VPX_PLANE_Y];
	out.stride[1] = img->stride[VPX_PLANE_U];
	out.stride[2] = img->stride[VPX_PLANE_V];
	out.stride[3] = frameHasAlpha ? img->stride[VPX_PLANE_ALPHA] : 0;
	out.width = static_cast<int>(img->d_w);
	out.height = static_cast<int>(img->d_h);
	out.pixelFormat = frameHasAlpha ? EVideoPixelFormat::YUVA420P : EVideoPixelFormat::YUV420P;
	out.pts = pending.pts;

	return true;
}

// ============================================================================
// ReadAudio
// ============================================================================
bool CVideoSourceWebMVpx::ReadAudio(SDecodedAudio &out)
{
	while (!pendingAudioFrames.empty())
	{
		out = std::move(pendingAudioFrames.front());
		pendingAudioFrames.pop_front();
		// After a precise seek, audio that ENDS before the target belongs to
		// the stretch decoded only to reach it; the first block that reaches
		// the target plays, whole.
		if (audioSkipUntilPts >= 0.0 && out.channels > 0 && out.sampleRate > 0)
		{
			const double dur = (double)out.pcm.size() / (double)out.channels / (double)out.sampleRate;
			if (out.pts + dur <= audioSkipUntilPts)
				continue;
		}
		audioSkipUntilPts = -1.0;
		return true;
	}
	return false;
}

// ============================================================================
// DecodeNextVideoChunk
// ============================================================================
void CVideoSourceWebMVpx::DecodeNextVideoChunk()
{
	unsigned int i = currentVideoPacketChunk++;

	unsigned char *data = nullptr;
	size_t dataLen = 0;
	int ret = PacketData(currentVideoPacket, i, &data, &dataLen);
	if (ret != 0 || !data || dataLen == 0)
		return;

	vpx_codec_err_t err = vpx_codec_decode(vpxDecoder, data, static_cast<unsigned int>(dataLen), nullptr, 0);
	if (err != VPX_CODEC_OK)
	{
		LOGError("CVideoSourceWebMVpx::DecodeNextVideoChunk: vpx_codec_decode failed: %s", vpx_codec_err_to_string(err));
		return;
	}

	// Retrieve decoded frames (valid until the next vpx_codec_decode call)
	vpx_codec_iter_t iter = nullptr;
	vpx_image_t *img = nullptr;
	while ((img = vpx_codec_get_frame(vpxDecoder, &iter)) != nullptr)
	{
		pendingVideoImages.push_back({img, currentVideoPacketPts});
	}
}

// ============================================================================
// FreeCurrentVideoPacket
// ============================================================================
void CVideoSourceWebMVpx::FreeCurrentVideoPacket()
{
	if (currentVideoPacket)
	{
		nestegg_free_packet(currentVideoPacket);
		currentVideoPacket = nullptr;
	}
	currentVideoPacketChunk = 0;
	currentVideoPacketNumChunks = 0;
	currentVideoPacketPts = 0.0;
}

// ============================================================================
// DecodeAudioPacket
// ============================================================================
void CVideoSourceWebMVpx::DecodeAudioPacket(nestegg_packet *packet)
{
	if (!opusDecoder)
		return;

	unsigned int numChunks = 0;
	nestegg_packet_count(packet, &numChunks);

	// Get packet timestamp (nanoseconds)
	uint64_t tstampNs = 0;
	nestegg_packet_tstamp(packet, &tstampNs);
	double pts = static_cast<double>(tstampNs) / 1000000000.0;

	// Opus decode buffer: max frame size is 120ms at 48kHz = 5760 samples per channel
	// Support up to 2 channels (mono/stereo); >2 channels rejected at init time
	static constexpr int MAX_OPUS_FRAME_SAMPLES = 5760;
	static constexpr int MAX_OPUS_CHANNELS = 2;
	float pcmBuffer[MAX_OPUS_FRAME_SAMPLES * MAX_OPUS_CHANNELS];

	for (unsigned int i = 0; i < numChunks; i++)
	{
		unsigned char *data = nullptr;
		size_t dataLen = 0;
		int ret = PacketData(packet, i, &data, &dataLen);
		if (ret != 0 || !data || dataLen == 0)
			continue;

		int samplesDecoded = opus_decode_float(
			opusDecoder,
			data,
			static_cast<opus_int32>(dataLen),
			pcmBuffer,
			MAX_OPUS_FRAME_SAMPLES,
			0  // no FEC
		);

		if (samplesDecoded < 0)
		{
			LOGError("CVideoSourceWebMVpx::DecodeAudioPacket: opus_decode_float failed: %s", opus_strerror(samplesDecoded));
			continue;
		}

		if (samplesDecoded > 0)
		{
			SDecodedAudio audio;
			audio.channels = audioChannelCount;
			audio.sampleRate = 48000;
			audio.pts = pts;

			int totalSamples = samplesDecoded * audioChannelCount;
			audio.pcm.resize(static_cast<size_t>(totalSamples));
			for (int s = 0; s < totalSamples; s++)
			{
				audio.pcm[s] = FloatToS16(pcmBuffer[s]);
			}

			pendingAudioFrames.push_back(std::move(audio));
		}
	}
}


// ============================================================================
// AdoptVideoPacket
// ============================================================================
void CVideoSourceWebMVpx::AdoptVideoPacket(nestegg_packet *packet)
{
	currentVideoPacket = packet;
	currentVideoPacketChunk = 0;
	currentVideoPacketNumChunks = 0;
	nestegg_packet_count(packet, &currentVideoPacketNumChunks);

	uint64_t tstampNs = 0;
	nestegg_packet_tstamp(packet, &tstampNs);
	currentVideoPacketPts = static_cast<double>(tstampNs) / 1000000000.0;

	// UNKNOWN counts as "not a keyframe". The flag is advisory to every
	// decoder here -- both OS decoders find their own IDR -- so the safe
	// reading is the one that never claims a random frame is seekable.
	currentVideoPacketKeyframe =
		(nestegg_packet_has_keyframe(packet) == NESTEGG_PACKET_HAS_KEYFRAME_TRUE);
}

// ============================================================================
// InitPacketVideoDecoder -- H.264 / HEVC through the OS
// ============================================================================
bool CVideoSourceWebMVpx::InitPacketVideoDecoder(const u8 *codecPrivate, size_t codecPrivateLen)
{
	packetDecoder.reset();
	wantsAnnexB = false;
	nalLengthSize = 4;
	annexBParameterSets.clear();

#if defined(__APPLE__)
	// One VideoToolbox class for both codecs: the session, sample-buffer and
	// output plumbing are identical, only the CMVideoCodecType and the
	// configuration-record atom name differ.
	CVideoDecoderHEVCVT *vt = new CVideoDecoderHEVCVT();
	vt->SetCodec(videoCodec);
	packetDecoder.reset(vt);
#elif defined(_WIN32)
	packetDecoder.reset(new CVideoDecoderHEVCMF(
		(videoCodec == EMediaCodecId::H264)       ? CVideoDecoderHEVCMF::ECodec::H264 :
		(videoCodec == EMediaCodecId::MPEG4Part2) ? CVideoDecoderHEVCMF::ECodec::MPEG4V
												  : CVideoDecoderHEVCMF::ECodec::HEVC));
#else
	// Linux has no OS video decoder to route to. Returning false here is what
	// makes CVideoPlayer's chain fall through to FFmpeg in a private build,
	// and what makes a store build say so instead of showing a black frame.
	(void)codecPrivate; (void)codecPrivateLen;
	LOGWarning("CVideoSourceWebMVpx: no OS video decoder on this platform for Matroska H.264/HEVC");
	return false;
#endif

	if (!packetDecoder)
		return false;

	// The predicate may have been handed to this source BEFORE the file was
	// opened -- CVideoPlayer does exactly that -- so it is installed here as
	// well as in SetAbortPredicate(). Whichever happens second wins, and both
	// orders end with the decoder holding it.
	if (abortPredicate)
		packetDecoder->SetAbortPredicate(abortPredicate);

	const bool isHevc = (videoCodec == EMediaCodecId::HEVC);
	const u8 *initData = codecPrivate;
	int initSize = (int)codecPrivateLen;

	// ANNEX-B DECODERS GET A CONVERTED STREAM. Media Foundation wants
	// start-code-prefixed parameter sets and packets; Matroska stores
	// length-prefixed NALs and an avcC/hvcC record. CVideoSourceFFmpeg solved
	// this with libavcodec's mp4toannexb bitstream filter, which a store build
	// does not have -- MT_AnnexB is that conversion, written to be testable
	// without the platform that needs it.
	// MPEG-4 Part 2 is not NAL-carried: its packets and its VOL header go to
	// the decoder as they are, whatever framing the decoder prefers for H.264.
	wantsAnnexB = (videoCodec != EMediaCodecId::MPEG4Part2) && packetDecoder->WantsAnnexB();
	if (videoCodec == EMediaCodecId::MPEG4Part2)
	{
		// nothing to convert
	}
	else if (wantsAnnexB)
	{
		if (!MT_AnnexB::ParseConfigRecord(codecPrivate, codecPrivateLen, isHevc,
										  annexBParameterSets, nalLengthSize))
		{
			LOGError("CVideoSourceWebMVpx: could not parse the %s configuration record",
					 isHevc ? "hvcC" : "avcC");
			packetDecoder.reset();
			return false;
		}
		initData = annexBParameterSets.data();
		initSize = (int)annexBParameterSets.size();
	}
	else
	{
		// Even the non-Annex-B path needs the prefix width, because a Seek()
		// or a later WantsAnnexB() decoder would otherwise guess it.
		std::vector<u8> ignored;
		MT_AnnexB::ParseConfigRecord(codecPrivate, codecPrivateLen, isHevc, ignored, nalLengthSize);
	}

	// colorTrc: Matroska CAN carry a Colour element, but nestegg does not
	// expose it, so this is honestly unspecified rather than falsely SDR-
	// tagged. The decoder's own 8/10-bit fallback covers the HDR case badly
	// but not destructively; see the tracker note on 3.10.
	if (!packetDecoder->Init(initData, initSize, info.width, info.height, 2))
	{
		LOGError("CVideoSourceWebMVpx: %s decoder init failed: %s",
				 info.videoCodecName.c_str(), packetDecoder->GetErrorReason().c_str());
		packetDecoder.reset();
		return false;
	}

	LOGD("CVideoSourceWebMVpx: %s decoded by the OS (%s, nalLengthSize=%d)",
		 info.videoCodecName.c_str(), wantsAnnexB ? "Annex-B" : "length-prefixed", nalLengthSize);
	return true;
}

// ============================================================================
// InitAacAudioDecoder
// ============================================================================
bool CVideoSourceWebMVpx::InitAacAudioDecoder(const u8 *asc, size_t ascLen)
{
#ifdef MT_HAVE_NATIVE_AAC
	audioCodecPrivate.assign(asc, asc + ascLen);
	aacDecoder.reset(new CAudioDecoderAACNative());
	if (!aacDecoder->Init(audioCodecPrivate.data(), (int)audioCodecPrivate.size()))
	{
		LOGWarning("CVideoSourceWebMVpx: AAC decoder init failed: %s",
				   aacDecoder->GetErrorReason().c_str());
		aacDecoder.reset();
		return false;
	}
	return true;
#else
	(void)asc; (void)ascLen;
	return false;
#endif
}

// ============================================================================
// ReadVideoFramePacket -- H.264 / HEVC
// ============================================================================
bool CVideoSourceWebMVpx::ReadVideoFramePacket(SDecodedVideoFrame &out)
{
	if (!packetDecoder)
		return false;

	for (;;)
	{
		// Finish the current packet's chunks before demuxing another. Matroska
		// lacing is rare for video, but the vpx path already honours it and a
		// path that silently dropped laced frames would produce a subtly short
		// clip rather than an error anyone would notice.
		if (currentVideoPacket)
		{
			if (currentVideoPacketChunk < currentVideoPacketNumChunks)
			{
				unsigned int i = currentVideoPacketChunk++;
				unsigned char *data = nullptr;
				size_t dataLen = 0;
				if (PacketData(currentVideoPacket, i, &data, &dataLen) != 0 ||
					!data || dataLen == 0)
					continue;

				const u8 *feed = (const u8 *)data;
				int feedSize = (int)dataLen;
				if (wantsAnnexB)
				{
					if (!MT_AnnexB::ConvertPacket((const u8 *)data, dataLen, nalLengthSize, annexBScratch))
						continue;   // corrupt sample: skip it, do not feed half a NAL
					feed = annexBScratch.data();
					feedSize = (int)annexBScratch.size();
				}

				SVideoPacket pkt(feed, feedSize,
								 (i64)(currentVideoPacketPts * 1000000.0),
								 currentVideoPacketKeyframe);
				if (packetDecoder->DecodePacket(&pkt, out))
					return true;

				// An EMPTY reason means "no frame yet, keep feeding" (the
				// reorder window is not full); a non-empty one is a genuine
				// failure the caller must not read as clean EOS.
				const std::string &err = packetDecoder->GetErrorReason();
				if (!err.empty())
				{
					errorReason = err;
					return false;
				}
				continue;
			}
			FreeCurrentVideoPacket();
		}

		nestegg_packet *packet = ReadNextVideoPacket();
		if (!packet)
		{
			if (!errorReason.empty())
				return false;
			// Clean EOF: drain whatever the decoder still holds, one frame per
			// call, exactly as the FFmpeg source does.
			return packetDecoder->DecodePacket(NULL, out);
		}
		AdoptVideoPacket(packet);
	}
}

// ============================================================================
// DecodeAudioPacketAAC
// ============================================================================
void CVideoSourceWebMVpx::DecodeAudioPacketAAC(nestegg_packet *packet)
{
#ifdef MT_HAVE_NATIVE_AAC
	if (!aacDecoder)
		return;

	unsigned int numChunks = 0;
	nestegg_packet_count(packet, &numChunks);

	uint64_t tstampNs = 0;
	nestegg_packet_tstamp(packet, &tstampNs);
	const double pts = static_cast<double>(tstampNs) / 1000000000.0;

	for (unsigned int i = 0; i < numChunks; i++)
	{
		unsigned char *data = nullptr;
		size_t dataLen = 0;
		if (PacketData(packet, i, &data, &dataLen) != 0 || !data || dataLen == 0)
			continue;

		std::vector<s16> pcm;
		int channels = 0;
		u32 rate = 0;
		if (!aacDecoder->DecodePacket((const u8 *)data, (int)dataLen, pcm, channels, rate))
		{
			LOGError("CVideoSourceWebMVpx::DecodeAudioPacketAAC: %s",
					 aacDecoder->GetErrorReason().c_str());
			continue;
		}
		if (pcm.empty())
			continue;   // still priming -- not an error

		SDecodedAudio audio;
		audio.channels = (channels > 0) ? channels : audioChannelCount;
		audio.sampleRate = (rate > 0) ? rate : info.audioSampleRate;
		audio.pts = pts;
		audio.pcm = std::move(pcm);

		// THE DECODER'S RATE WINS, not the container's. HE-AAC's SBR doubles
		// the output rate and Matroska records the CORE rate, so a clip
		// mastered at 22.05 kHz + SBR decodes at 44.1 and would play an octave
		// low if we believed the header.
		info.audioSampleRate = audio.sampleRate;
		info.audioChannels = audio.channels;

		pendingAudioFrames.push_back(std::move(audio));
	}
#else
	(void)packet;
#endif
}


// ============================================================================
// Header stripping (ContentCompAlgo 3)
// ============================================================================
bool CVideoSourceWebMVpx::ReadStripPrefix(int track, std::vector<u8> &prefixOut)
{
	prefixOut.clear();
	uint64_t algo = 0;
	unsigned char *settings = nullptr;
	size_t len = 0;
	const int r = nestegg_track_content_compression(demuxCtx, static_cast<unsigned int>(track),
													&algo, &settings, &len);
	if (r != 0)
		return true;              // not compressed (or unreadable: play as stored)
	if (algo != 3)
		return false;             // zlib / bzlib / lzo: not undone here
	if (settings != nullptr && len > 0)
		prefixOut.assign(settings, settings + len);
	LOGD("CVideoSourceWebMVpx: track %d uses header stripping (%zu bytes restored per frame)",
		 track, prefixOut.size());
	return true;
}

int CVideoSourceWebMVpx::PacketData(nestegg_packet *packet, unsigned int item,
									unsigned char **data, size_t *length)
{
	const int r = nestegg_packet_data(packet, item, data, length);
	if (r != 0 || *data == nullptr)
		return r;
	unsigned int track = 0;
	nestegg_packet_track(packet, &track);
	const bool isVideo = static_cast<int>(track) == videoTrack;
	const std::vector<u8> &prefix = isVideo ? videoStripPrefix : audioStripPrefix;
	if (prefix.empty())
		return r;
	std::vector<u8> &scratch = isVideo ? videoPacketScratch : audioPacketScratch;
	scratch.clear();
	scratch.reserve(prefix.size() + *length);
	scratch.insert(scratch.end(), prefix.begin(), prefix.end());
	scratch.insert(scratch.end(), *data, *data + *length);
	*data = scratch.data();
	*length = scratch.size();
	return r;
}

// ============================================================================
// MP3 / MP2 / AC-3 / E-AC-3 / FLAC / PCM in Matroska (2026-10-17)
//
// nestegg names only some of these (MP3, FLAC, PCM) and merges the three PCM
// layouts into one id, so the CodecID string decides. The compressed five go
// to the OS decoder the AVI and FLV lanes already use -- AudioToolbox or Media
// Foundation, whose licences cover AC-3 and E-AC-3 -- and PCM needs no
// decoder at all. DTS is the one common Matroska audio codec left out: no OS
// decoder reads it on either platform, so those files play silent with a log
// line naming the codec (or go to FFmpeg, where it is linked).
// ============================================================================
bool CVideoSourceWebMVpx::TryOpenExtraAudioTrack(unsigned int track)
{
	char *idString = nullptr;
	if (nestegg_track_codec_string(demuxCtx, track, &idString) != 0 || idString == nullptr)
		return false;
	const std::string id(idString);

	nestegg_audio_params audioParams;
	memset(&audioParams, 0, sizeof(audioParams));
	nestegg_track_audio_params(demuxCtx, track, &audioParams);
	const u32 rate = static_cast<u32>(audioParams.rate + 0.5);
	const int channels = static_cast<int>(audioParams.channels);
	if (rate == 0 || channels <= 0)
	{
		LOGWarning("CVideoSourceWebMVpx: audio track %u ('%s') gives no rate or channel count",
				   track, id.c_str());
		return false;
	}

	// PCM: interleaved samples, nothing to decode.
	if (id == "A_PCM/INT/LIT" || id == "A_PCM/INT/BIG" || id == "A_PCM/FLOAT/IEEE")
	{
		const int bits = static_cast<int>(audioParams.depth);
		const bool isFloat = (id == "A_PCM/FLOAT/IEEE");
		const bool supported = isFloat ? (bits == 32 || bits == 64)
									   : (bits == 16 || bits == 24 || bits == 32 ||
										  (bits == 8 && id == "A_PCM/INT/LIT"));
		if (!supported)
		{
			LOGWarning("CVideoSourceWebMVpx: %d-bit '%s' audio is not handled", bits, id.c_str());
			return false;
		}
		pcmBits = bits;
		pcmFloat = isFloat;
		pcmBigEndian = (id == "A_PCM/INT/BIG");
		audioTrack = static_cast<int>(track);
		audioChannelCount = channels;
		info.hasAudio = true;
		info.audioChannels = channels;
		info.audioSampleRate = rate;
		info.audioCodecName = "pcm";
		return true;
	}

	EMediaCodecId codec = EMediaCodecId::Unknown;
	const char *name = "";
	if (id == "A_MPEG/L3")                          { codec = EMediaCodecId::MP3;  name = "mp3"; }
	else if (id == "A_MPEG/L2")                     { codec = EMediaCodecId::MP2;  name = "mp2"; }
	else if (id == "A_AC3" || id.rfind("A_AC3/", 0) == 0) { codec = EMediaCodecId::AC3; name = "ac3"; }
	else if (id == "A_EAC3")                        { codec = EMediaCodecId::EAC3; name = "eac3"; }
	else if (id == "A_FLAC")                        { codec = EMediaCodecId::FLAC; name = "flac"; }
	if (codec == EMediaCodecId::Unknown)
		return false;

	// FLAC's decoder needs STREAMINFO, which Matroska keeps in CodecPrivate
	// ("fLaC" + metadata blocks). The other three are self-describing.
	compressedAudioConfig.clear();
	if (codec == EMediaCodecId::FLAC)
	{
		unsigned char *cp = nullptr;
		size_t cpLen = 0;
		if (nestegg_track_codec_private(demuxCtx, track, &cp, &cpLen) != 0 || cp == nullptr || cpLen == 0)
		{
			LOGWarning("CVideoSourceWebMVpx: FLAC track %u has no CodecPrivate", track);
			return false;
		}
		compressedAudioConfig.assign(cp, cp + cpLen);
	}

#ifdef MT_HAVE_NATIVE_COMPRESSED_AUDIO
	compressedAudioDecoder.reset(new CAudioDecoderCompressedNative());
	if (!compressedAudioDecoder->Init(codec, rate, channels,
									  compressedAudioConfig.empty() ? nullptr : compressedAudioConfig.data(),
									  compressedAudioConfig.size()))
	{
		LOGWarning("CVideoSourceWebMVpx: %s decoder init failed: %s; continuing without audio",
				   name, compressedAudioDecoder->GetErrorReason().c_str());
		compressedAudioDecoder.reset();
		return false;
	}
	compressedAudioCodec = codec;
	audioTrack = static_cast<int>(track);
	audioChannelCount = channels;
	info.hasAudio = true;
	info.audioChannels = channels;
	info.audioSampleRate = rate;
	info.audioCodecName = name;
	return true;
#else
	LOGWarning("CVideoSourceWebMVpx: no OS audio decoder on this platform for %s", name);
	return false;
#endif
}

void CVideoSourceWebMVpx::DecodeAudioPacketCompressed(nestegg_packet *packet)
{
#ifdef MT_HAVE_NATIVE_COMPRESSED_AUDIO
	if (!compressedAudioDecoder)
		return;

	unsigned int numChunks = 0;
	nestegg_packet_count(packet, &numChunks);
	uint64_t tstampNs = 0;
	nestegg_packet_tstamp(packet, &tstampNs);
	const double pts = static_cast<double>(tstampNs) / 1000000000.0;

	for (unsigned int i = 0; i < numChunks; i++)
	{
		unsigned char *data = nullptr;
		size_t dataLen = 0;
		if (PacketData(packet, i, &data, &dataLen) != 0 || !data || dataLen == 0)
			continue;

		std::vector<s16> pcm;
		int channels = 0;
		u32 rate = 0;
		if (!compressedAudioDecoder->DecodeChunk((const u8 *)data, (int)dataLen, pcm, channels, rate))
		{
			LOGError("CVideoSourceWebMVpx::DecodeAudioPacketCompressed: %s",
					 compressedAudioDecoder->GetErrorReason().c_str());
			continue;
		}
		if (pcm.empty())
			continue;

		SDecodedAudio audio;
		audio.channels = (channels > 0) ? channels : audioChannelCount;
		audio.sampleRate = (rate > 0) ? rate : info.audioSampleRate;
		audio.pts = pts;
		audio.pcm = std::move(pcm);
		// The decoder's layout wins: AC-3 5.1 comes out downmixed.
		info.audioSampleRate = audio.sampleRate;
		info.audioChannels = audio.channels;
		pendingAudioFrames.push_back(std::move(audio));
	}
#else
	(void)packet;
#endif
}

void CVideoSourceWebMVpx::DecodeAudioPacketPcm(nestegg_packet *packet)
{
	unsigned int numChunks = 0;
	nestegg_packet_count(packet, &numChunks);
	uint64_t tstampNs = 0;
	nestegg_packet_tstamp(packet, &tstampNs);
	const double pts = static_cast<double>(tstampNs) / 1000000000.0;
	const size_t bytesPerSample = static_cast<size_t>(pcmBits / 8);

	for (unsigned int i = 0; i < numChunks; i++)
	{
		unsigned char *data = nullptr;
		size_t dataLen = 0;
		if (PacketData(packet, i, &data, &dataLen) != 0 || !data || dataLen == 0)
			continue;

		const size_t count = dataLen / bytesPerSample;
		SDecodedAudio audio;
		audio.channels = audioChannelCount;
		audio.sampleRate = info.audioSampleRate;
		audio.pts = pts;
		audio.pcm.resize(count);
		for (size_t k = 0; k < count; k++)
		{
			const u8 *b = data + k * bytesPerSample;
			s16 v = 0;
			if (pcmFloat)
			{
				double f;
				if (pcmBits == 32) { float x; memcpy(&x, b, 4); f = x; }
				else               { memcpy(&f, b, 8); }
				if (f > 1.0) f = 1.0;
				if (f < -1.0) f = -1.0;
				v = static_cast<s16>(f * 32767.0);
			}
			else if (pcmBits == 8)
			{
				v = static_cast<s16>((static_cast<int>(b[0]) - 128) << 8);   // 8-bit PCM is unsigned
			}
			else if (pcmBigEndian)
			{
				v = static_cast<s16>((b[0] << 8) | b[1]);                   // keep the top 16 bits
			}
			else
			{
				v = static_cast<s16>((b[bytesPerSample - 1] << 8) | b[bytesPerSample - 2]);
			}
			audio.pcm[k] = v;
		}
		if (!audio.pcm.empty())
			pendingAudioFrames.push_back(std::move(audio));
	}
}

// ============================================================================
// Vorbis, through Tremor
//
// WebM hands the three Vorbis setup headers (identification, comment, setup)
// as nestegg codec_data items 0..2 rather than as Ogg pages, so this drives
// Tremor's LOW-LEVEL synthesis API directly instead of ov_open/ov_read the way
// CSlrMusicFileOgg does. Same library, same vendored copy, no new dependency.
// ============================================================================

struct CVideoSourceWebMVpx::SVorbisState
{
	vorbis_info    vi;
	vorbis_comment vc;
	vorbis_dsp_state vd;
	vorbis_block   vb;
	bool dspReady = false;
	bool blockReady = false;
};

bool CVideoSourceWebMVpx::InitVorbisAudioDecoder(unsigned int track)
{
	unsigned int count = 0;
	if (nestegg_track_codec_data_count(demuxCtx, track, &count) != 0 || count != 3)
	{
		LOGError("CVideoSourceWebMVpx: Vorbis track has %u codec_data items, expected 3", count);
		return false;
	}

	SVorbisState *st = new SVorbisState();
	vorbis_info_init(&st->vi);
	vorbis_comment_init(&st->vc);

	for (unsigned int i = 0; i < 3; i++)
	{
		unsigned char *data = nullptr;
		size_t len = 0;
		if (nestegg_track_codec_data(demuxCtx, track, i, &data, &len) != 0 || !data || len == 0)
		{
			LOGError("CVideoSourceWebMVpx: Vorbis setup header %u missing", i);
			vorbis_comment_clear(&st->vc);
			vorbis_info_clear(&st->vi);
			delete st;
			return false;
		}
		ogg_packet op;
		memset(&op, 0, sizeof(op));
		op.packet = data;
		op.bytes = (long)len;
		op.b_o_s = (i == 0) ? 1 : 0;
		op.packetno = (ogg_int64_t)i;
		const int r = vorbis_synthesis_headerin(&st->vi, &st->vc, &op);
		if (r < 0)
		{
			LOGError("CVideoSourceWebMVpx: vorbis_synthesis_headerin(%u) failed: %d", i, r);
			vorbis_comment_clear(&st->vc);
			vorbis_info_clear(&st->vi);
			delete st;
			return false;
		}
	}

	if (vorbis_synthesis_init(&st->vd, &st->vi) != 0)
	{
		LOGError("CVideoSourceWebMVpx: vorbis_synthesis_init failed");
		vorbis_comment_clear(&st->vc);
		vorbis_info_clear(&st->vi);
		delete st;
		return false;
	}
	st->dspReady = true;
	vorbis_block_init(&st->vd, &st->vb);
	st->blockReady = true;

	// THE STREAM'S OWN CHANNEL COUNT AND RATE, not the container's. Matroska's
	// audio element is written by a muxer; the identification header is written
	// by the encoder, and it is the one the decoded samples actually match.
	if (st->vi.channels > 0)
		audioChannelCount = st->vi.channels;
	if (st->vi.rate > 0)
		info.audioSampleRate = (u32)st->vi.rate;

	vorbisState = st;
	return true;
}

void CVideoSourceWebMVpx::DecodeAudioPacketVorbis(nestegg_packet *packet)
{
	SVorbisState *st = vorbisState;
	if (st == nullptr || !st->dspReady)
		return;

	unsigned int numChunks = 0;
	nestegg_packet_count(packet, &numChunks);

	uint64_t tstampNs = 0;
	nestegg_packet_tstamp(packet, &tstampNs);
	const double pts = static_cast<double>(tstampNs) / 1000000000.0;

	const int channels = (audioChannelCount > 0) ? audioChannelCount : st->vi.channels;

	for (unsigned int i = 0; i < numChunks; i++)
	{
		unsigned char *data = nullptr;
		size_t dataLen = 0;
		if (PacketData(packet, i, &data, &dataLen) != 0 || !data || dataLen == 0)
			continue;

		ogg_packet op;
		memset(&op, 0, sizeof(op));
		op.packet = data;
		op.bytes = (long)dataLen;
		op.granulepos = -1;
		if (vorbis_synthesis(&st->vb, &op) != 0)
			continue;              // an undecodable packet is skipped, not fatal
		vorbis_synthesis_blockin(&st->vd, &st->vb);

		ogg_int32_t **pcm = nullptr;
		int samples;
		while ((samples = vorbis_synthesis_pcmout(&st->vd, &pcm)) > 0)
		{
			SDecodedAudio audio;
			audio.channels = channels;
			audio.sampleRate = info.audioSampleRate;
			audio.pts = pts;
			audio.pcm.resize((size_t)samples * (size_t)channels);

			// TREMOR IS FIXED POINT: its output is 8.24-ish and the canonical
			// conversion to s16 is >>9 with a clamp, which is what
			// ov_read()/CSlrMusicFileOgg get for free from the same library.
			for (int ch = 0; ch < channels; ch++)
			{
				const ogg_int32_t *src = pcm[ch];
				for (int sIdx = 0; sIdx < samples; sIdx++)
				{
					int v = (int)(src[sIdx] >> 9);
					if (v > 32767) v = 32767;
					else if (v < -32768) v = -32768;
					audio.pcm[(size_t)sIdx * (size_t)channels + (size_t)ch] = (s16)v;
				}
			}
			vorbis_synthesis_read(&st->vd, samples);
			pendingAudioFrames.push_back(std::move(audio));
		}
	}
}

void CVideoSourceWebMVpx::SetAbortPredicate(std::function<bool()> pred)
{
	abortPredicate = pred;
	if (packetDecoder)
		packetDecoder->SetAbortPredicate(pred);
}

void CVideoSourceWebMVpx::WakeAbort()
{
	if (packetDecoder)
		packetDecoder->Abort();
}

// ============================================================================
// Seek
// ============================================================================
bool CVideoSourceWebMVpx::Seek(double seconds)
{
	// Clip-relative time contract (IVideoSource.h): `seconds` here and every
	// pts this source emits (ReadVideoFrame/ReadAudio) are already
	// clip-relative with no translation needed -- nestegg/WebM has no
	// container-level start_time offset (unlike MPEG-TS/AVCHD; see
	// CVideoSourceFFmpeg), so this class's startTime is implicitly always 0.
	if (!demuxCtx || videoTrack < 0)
		return false;

	if (seconds < 0.0)
		seconds = 0.0;
	if (info.duration > 0.0 && seconds > info.duration)
		seconds = info.duration;
	// A target at or past the last frame means the last frame: the precise
	// skip below would otherwise run off the end toward a time no frame has.
	const double frameDur = 1.0 / (info.fps > 0.0 ? info.fps : 30.0);
	if (info.duration > frameDur && seconds > info.duration - frameDur)
		seconds = info.duration - frameDur;

	uint64_t tstampNs = static_cast<uint64_t>(seconds * 1000000000.0);
	int ret = nestegg_track_seek(demuxCtx, static_cast<unsigned int>(videoTrack), tstampNs);
	if (ret != 0)
	{
		LOGWarning("CVideoSourceWebMVpx::Seek: nestegg_track_seek failed for time %.3f", seconds);
	}

	// Reset Opus decoder state to avoid glitches
	if (opusDecoder)
	{
		opus_decoder_ctl(opusDecoder, OPUS_RESET_STATE);
	}

	if (vorbisState != nullptr && vorbisState->dspReady)
		vorbis_synthesis_restart(&vorbisState->vd);

	// The packet decoders carry a reorder queue and, for AAC, a converter
	// priming state. Both describe the stream BEFORE the seek; keeping either
	// across the discontinuity emits frames from the old position.
	if (packetDecoder)
		packetDecoder->Flush();
#ifdef MT_HAVE_NATIVE_AAC
	if (aacDecoder && !audioCodecPrivate.empty())
	{
		// Re-callable by contract (CAudioDecoderAACApple::Init): tears down the
		// converter and rebuilds it, which is the documented way to drop its
		// priming state across a discontinuity.
		aacDecoder->Init(audioCodecPrivate.data(), (int)audioCodecPrivate.size());
	}
#endif
#ifdef MT_HAVE_NATIVE_COMPRESSED_AUDIO
	// Re-Init drops the half frame carried from before the seek.
	if (compressedAudioDecoder)
		compressedAudioDecoder->Init(compressedAudioCodec, info.audioSampleRate, audioChannelCount,
									 compressedAudioConfig.empty() ? nullptr : compressedAudioConfig.data(),
									 compressedAudioConfig.size());
#endif

	// Discard anything queued ahead of the seek point
	FreeCurrentVideoPacket();
	pendingVideoImages.clear();
	pendingAudioFrames.clear();
	errorReason.clear();

	// Precise: decode forward from the keyframe nestegg landed on, dropping
	// what precedes the target (ReadVideoFrame / ReadAudio).
	skipUntilPts = (seconds > 0.0) ? seconds : -1.0;
	audioSkipUntilPts = skipUntilPts;

	return (ret == 0);
}

// ============================================================================
// Close
// ============================================================================
void CVideoSourceWebMVpx::Close()
{
	FreeResources();
}

// ============================================================================
// FreeResources
// ============================================================================
void CVideoSourceWebMVpx::FreeResources()
{
	// Free any partially decoded packet before tearing down the demuxer
	FreeCurrentVideoPacket();

	// Destroy VPX decoder
	if (vpxDecoder)
	{
		vpx_codec_destroy(vpxDecoder);
		delete vpxDecoder;
		vpxDecoder = nullptr;
	}

	// Destroy Opus decoder
	if (opusDecoder)
	{
		opus_decoder_destroy(opusDecoder);
		opusDecoder = nullptr;
	}

	if (vorbisState != nullptr)
	{
		if (vorbisState->blockReady) vorbis_block_clear(&vorbisState->vb);
		if (vorbisState->dspReady)   vorbis_dsp_clear(&vorbisState->vd);
		vorbis_comment_clear(&vorbisState->vc);
		vorbis_info_clear(&vorbisState->vi);
		delete vorbisState;
		vorbisState = nullptr;
	}
	vpxIsVP8 = false;

	packetDecoder.reset();
#ifdef MT_HAVE_NATIVE_AAC
	aacDecoder.reset();
#endif
#ifdef MT_HAVE_NATIVE_COMPRESSED_AUDIO
	compressedAudioDecoder.reset();
#endif
	compressedAudioCodec = EMediaCodecId::Unknown;
	compressedAudioConfig.clear();
	skipUntilPts = -1.0;
	audioSkipUntilPts = -1.0;
	videoStripPrefix.clear();
	audioStripPrefix.clear();
	videoPacketScratch.clear();
	audioPacketScratch.clear();
	pcmBits = 0;
	pcmFloat = false;
	pcmBigEndian = false;
	videoCodec = EMediaCodecId::Unknown;
	videoCodecPrivate.clear();
	audioCodecPrivate.clear();
	annexBParameterSets.clear();
	annexBScratch.clear();
	nalLengthSize = 4;
	wantsAnnexB = false;
	currentVideoPacketKeyframe = false;

	// Destroy nestegg demuxer
	if (demuxCtx)
	{
		nestegg_destroy(demuxCtx);
		demuxCtx = nullptr;
	}

	// Close file
	if (fileHandle)
	{
		fclose(fileHandle);
		fileHandle = nullptr;
	}

	pendingVideoImages.clear();
	pendingAudioFrames.clear();

	videoTrack = -1;
	audioTrack = -1;
	audioChannelCount = 0;
	vpxColorSpace = 0;
	vpxColorRange = 0;

	info = SVideoInfo();
	errorReason.clear();
}
#endif // MT_ENABLE_WEBM_VPX
