#include "CVideoSourceFlv.h"

#include "IVideoPacketDecoder.h"
#include "MT_AnnexB.h"
#include "DBG_Log.h"

#if defined(__APPLE__)
#include "CVideoDecoderHEVCVT.h"
#include "CAudioDecoderAACApple.h"
#include "CAudioDecoderCompressedApple.h"
#elif defined(_WIN32)
#include "CVideoDecoderHEVCMF.h"
#include "CAudioDecoderAACMF.h"
#include "CAudioDecoderCompressedMF.h"
#endif

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <string>

// ============================================================================
// Primitives
// ============================================================================
namespace
{
	// FLV is BIG-endian throughout -- the opposite of AVI.
	u32 BE24(const u8 *p) { return ((u32)p[0] << 16) | ((u32)p[1] << 8) | (u32)p[2]; }
	u32 BE32(const u8 *p) { return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | (u32)p[3]; }
	i32 SI24(const u8 *p)
	{
		u32 v = BE24(p);
		return (v & 0x800000) ? (i32)(v | 0xFF000000u) : (i32)v;
	}

	const u8 kTagAudio  = 8;
	const u8 kTagVideo  = 9;
	const u8 kTagScript = 18;

	// FLV video codec ids (VideoTagHeader CodecID).
	const int kVideoSorenson   = 2;
	const int kVideoScreen     = 3;
	const int kVideoVP6        = 4;
	const int kVideoVP6Alpha   = 5;
	const int kVideoScreen2    = 6;
	const int kVideoAVC        = 7;

	// FLV SoundFormat values this lane decodes.
	const int kAudioPcmPlatform = 0;
	const int kAudioMp3         = 2;
	const int kAudioPcmLE       = 3;
	const int kAudioAac         = 10;
	const int kAudioMp3_8k      = 14;

	const char *VideoCodecName(int id)
	{
		switch (id)
		{
			case kVideoSorenson: return "Sorenson Spark (flv1)";
			case kVideoScreen:   return "Screen Video";
			case kVideoVP6:      return "On2 VP6 (vp6f)";
			case kVideoVP6Alpha: return "On2 VP6 with alpha (vp6a)";
			case kVideoScreen2:  return "Screen Video 2";
			case kVideoAVC:      return "h264";
			default:             return "unknown";
		}
	}

	// ------------------------------------------------------------------------
	// AMF0 -- just enough of it for onMetaData. Every value is skipped
	// correctly whatever its type, because a muxer may put anything in there
	// and one misread length desynchronises the rest of the object.
	// ------------------------------------------------------------------------
	struct SAmfReader
	{
		const u8 *d;
		size_t n;
		size_t pos = 0;
		bool ok = true;
		int depth = 0;

		SAmfReader(const u8 *data, size_t size) : d(data), n(size) {}

		bool Need(size_t k) { if (pos + k > n) ok = false; return ok; }
		u8 U8() { if (!Need(1)) return 0; return d[pos++]; }
		u16 U16() { if (!Need(2)) return 0; u16 v = (u16)((d[pos] << 8) | d[pos+1]); pos += 2; return v; }
		u32 U32() { if (!Need(4)) return 0; u32 v = BE32(d + pos); pos += 4; return v; }
		double Num()
		{
			if (!Need(8)) return 0.0;
			u64 bits = 0;
			for (int i = 0; i < 8; i++) bits = (bits << 8) | d[pos + i];
			pos += 8;
			double v;
			memcpy(&v, &bits, 8);
			return v;
		}
		std::string Str(size_t len)
		{
			if (!Need(len)) return std::string();
			std::string s((const char *)d + pos, len);
			pos += len;
			return s;
		}
		std::string ShortStr() { u16 len = U16(); return Str(len); }
	};

	struct SAmfValue
	{
		int type = -1;
		double number = 0.0;
		bool boolean = false;
		std::vector<double> numbers;   // a strict array of numbers
	};

	// Reads one value. Object/array members are read and DISCARDED unless the
	// caller asked for them through `onMember`, which receives each member's
	// name and value at depth 1.
	typedef std::function<void(const std::string &, const SAmfValue &, SAmfReader &)> FAmfMember;

	SAmfValue ReadAmfValue(SAmfReader &r, const FAmfMember &onMember);

	void ReadAmfMembers(SAmfReader &r, const FAmfMember &onMember)
	{
		while (r.ok)
		{
			std::string name = r.ShortStr();
			if (!r.ok) return;
			if (name.empty() && r.pos < r.n && r.d[r.pos] == 9)   // object end marker
			{
				r.pos++;
				return;
			}
			SAmfValue v = ReadAmfValue(r, onMember);
			// depth 1 = a member of the top-level object (ReadAmfValue has
			// already counted the object itself); nested members are deeper.
			if (onMember && r.depth == 1)
				onMember(name, v, r);
		}
	}

	SAmfValue ReadAmfValue(SAmfReader &r, const FAmfMember &onMember)
	{
		SAmfValue v;
		v.type = r.U8();
		if (!r.ok) return v;
		if (++r.depth > 16) { r.ok = false; return v; }   // hostile nesting
		switch (v.type)
		{
			case 0:  v.number = r.Num(); break;                   // number
			case 1:  v.boolean = r.U8() != 0; break;              // boolean
			case 2:  r.ShortStr(); break;                         // string
			case 3:  ReadAmfMembers(r, onMember); break;          // object
			case 5: case 6: break;                                // null, undefined
			case 7:  r.U16(); break;                              // reference
			case 8:  r.U32(); ReadAmfMembers(r, onMember); break; // ECMA array
			case 10:                                              // strict array
			{
				u32 count = r.U32();
				for (u32 i = 0; i < count && r.ok; i++)
				{
					SAmfValue e = ReadAmfValue(r, FAmfMember());
					if (e.type == 0) v.numbers.push_back(e.number);
				}
				break;
			}
			case 11: r.Num(); r.U16(); break;                     // date
			case 12: { u32 len = r.U32(); r.Str(len); break; }    // long string
			default: r.ok = false; break;                         // unknown: stop, do not guess
		}
		r.depth--;
		return v;
	}

	// ------------------------------------------------------------------------
	// H.264 SPS -> picture size. The decoders take the size up front (Media
	// Foundation's MF_MT_FRAME_SIZE, VideoToolbox's format description), and
	// onMetaData is optional and sometimes wrong, so the SPS -- what the
	// decoder itself will believe -- is the source of truth.
	// ------------------------------------------------------------------------
	struct SBits
	{
		std::vector<u8> d;
		size_t bit = 0;
		bool ok = true;
		u32 U(int k)
		{
			u32 v = 0;
			for (int i = 0; i < k; i++)
			{
				if (bit >= d.size() * 8) { ok = false; return 0; }
				v = (v << 1) | ((d[bit >> 3] >> (7 - (bit & 7))) & 1);
				bit++;
			}
			return v;
		}
		u32 UE()
		{
			int zeros = 0;
			while (ok && U(1) == 0) { if (++zeros > 31) { ok = false; return 0; } }
			if (!ok) return 0;
			return ((1u << zeros) - 1) + U(zeros);
		}
		i32 SE()
		{
			u32 k = UE();
			return (k & 1) ? (i32)((k + 1) / 2) : -(i32)(k / 2);
		}
	};

	bool H264SpsSize(const u8 *nal, size_t size, int &outW, int &outH)
	{
		if (size < 4) return false;
		SBits b;
		// Drop the emulation-prevention bytes (00 00 03) -- they are not part
		// of the RBSP the fields below are coded in.
		for (size_t i = 1; i < size; i++)   // [0] is the NAL header
		{
			if (i >= 3 && nal[i] == 3 && nal[i-1] == 0 && nal[i-2] == 0)
				continue;
			b.d.push_back(nal[i]);
		}
		const u32 profile = b.U(8);
		b.U(16);                 // constraint flags + level
		b.UE();                  // seq_parameter_set_id
		u32 chroma = 1;
		bool separatePlanes = false;
		if (profile == 100 || profile == 110 || profile == 122 || profile == 244 || profile == 44 ||
			profile == 83 || profile == 86 || profile == 118 || profile == 128 || profile == 138 ||
			profile == 139 || profile == 134 || profile == 135)
		{
			chroma = b.UE();
			if (chroma == 3) separatePlanes = b.U(1) != 0;
			b.UE(); b.UE();       // bit depths
			b.U(1);               // qpprime_y_zero_transform_bypass
			if (b.U(1))           // seq_scaling_matrix_present
			{
				const int lists = (chroma == 3) ? 12 : 8;
				for (int i = 0; i < lists && b.ok; i++)
				{
					if (!b.U(1)) continue;
					const int n = (i < 6) ? 16 : 64;
					int last = 8, next = 8;
					for (int j = 0; j < n && b.ok; j++)
					{
						if (next != 0) next = (last + b.SE() + 256) % 256;
						last = (next == 0) ? last : next;
					}
				}
			}
		}
		b.UE();                  // log2_max_frame_num_minus4
		const u32 pocType = b.UE();
		if (pocType == 0)
			b.UE();
		else if (pocType == 1)
		{
			b.U(1); b.SE(); b.SE();
			const u32 cycle = b.UE();
			for (u32 i = 0; i < cycle && b.ok && i < 256; i++) b.SE();
		}
		b.UE();                  // max_num_ref_frames
		b.U(1);                  // gaps_in_frame_num_allowed
		const u32 wMbs = b.UE() + 1;
		const u32 hMapUnits = b.UE() + 1;
		const u32 frameMbsOnly = b.U(1);
		if (!frameMbsOnly) b.U(1);   // mb_adaptive_frame_field
		b.U(1);                      // direct_8x8_inference
		u32 cl = 0, cr = 0, ct = 0, cb = 0;
		if (b.U(1)) { cl = b.UE(); cr = b.UE(); ct = b.UE(); cb = b.UE(); }
		if (!b.ok) return false;

		int w = (int)(wMbs * 16);
		int h = (int)((2 - frameMbsOnly) * hMapUnits * 16);
		const u32 chromaArrayType = separatePlanes ? 0 : chroma;
		u32 cropX = 1, cropY = 2 - frameMbsOnly;
		if (chromaArrayType != 0)
		{
			cropX = (chroma == 3) ? 1 : 2;
			cropY = ((chroma == 1) ? 2 : 1) * (2 - frameMbsOnly);
		}
		w -= (int)((cl + cr) * cropX);
		h -= (int)((ct + cb) * cropY);
		if (w <= 0 || h <= 0 || w > 16384 || h > 16384) return false;
		outW = w;
		outH = h;
		return true;
	}

	// The first SPS in an avcC record.
	bool AvcCSize(const std::vector<u8> &avcC, int &w, int &h)
	{
		if (avcC.size() < 8 || avcC[0] != 1) return false;
		const int numSps = avcC[5] & 0x1F;
		if (numSps < 1) return false;
		const size_t len = ((size_t)avcC[6] << 8) | avcC[7];
		if (8 + len > avcC.size()) return false;
		return H264SpsSize(avcC.data() + 8, len, w, h);
	}

	// MP3's own frame header says the true rate and channel count; FLV's
	// SoundRate field cannot even express 22050 vs 24000.
	bool Mp3HeaderInfo(const u8 *p, size_t n, u32 &rate, int &channels)
	{
		for (size_t i = 0; i + 4 <= n; i++)
		{
			if (p[i] != 0xFF || (p[i+1] & 0xE0) != 0xE0) continue;
			const int version = (p[i+1] >> 3) & 3;   // 3 MPEG-1, 2 MPEG-2, 0 MPEG-2.5
			const int layer = (p[i+1] >> 1) & 3;
			const int srIdx = (p[i+2] >> 2) & 3;
			if (version == 1 || layer == 0 || srIdx == 3) continue;
			static const u32 kRates[3] = { 44100, 48000, 32000 };
			rate = kRates[srIdx] >> (version == 3 ? 0 : (version == 2 ? 1 : 2));
			channels = ((p[i+3] >> 6) == 3) ? 1 : 2;
			return true;
		}
		return false;
	}
}

// ============================================================================
// Construction
// ============================================================================
CVideoSourceFlv::CVideoSourceFlv() {}
CVideoSourceFlv::~CVideoSourceFlv() { Close(); }

bool CVideoSourceFlv::CanProbablyOpen(const char *filePath)
{
	if (filePath == NULL || filePath[0] == '\0')
		return false;
	std::string p(filePath);
	size_t dot = p.find_last_of('.');
	if (dot == std::string::npos)
		return false;
	std::string ext = p.substr(dot);
	for (char &c : ext) c = (char)tolower((unsigned char)c);
	// .avi and .divx too: Flash video saved under an AVI name is common in the
	// wild, and the AVI lane -- tried first -- declines it in one read.
	return ext == ".flv" || ext == ".avi" || ext == ".divx";
}

// BY VALUE, for the reason CVideoSourceAvi::FailOpen gives: callers pass
// `errorReason` itself, and Close() empties it.
bool CVideoSourceFlv::FailOpen(std::string reason)
{
	Close();
	errorReason = reason;
	return false;
}

// ============================================================================
// Tag I/O
// ============================================================================
bool CVideoSourceFlv::ReadTag(long pos, STag &tag)
{
	if (!file || pos < 0 || pos + 11 > fileSize)
		return false;
	if (fseek(file, pos, SEEK_SET) != 0)
		return false;
	u8 h[11];
	if (fread(h, 1, 11, file) != 11)
		return false;
	tag.pos = pos;
	tag.type = h[0] & 0x1F;
	tag.encrypted = (h[0] & 0x20) != 0;
	tag.dataSize = BE24(h + 1);
	tag.timestampMs = BE24(h + 4) | ((u32)h[7] << 24);
	// A tag that claims to run past the end of the file is a truncated file,
	// not a tag. Stop here rather than read garbage as the next header.
	if (tag.DataPos() + (long)tag.dataSize > fileSize)
		return false;
	return true;
}

bool CVideoSourceFlv::ReadTagData(const STag &tag, std::vector<u8> &out)
{
	out.resize(tag.dataSize);
	if (tag.dataSize == 0)
		return true;
	if (fseek(file, tag.DataPos(), SEEK_SET) != 0)
		return false;
	return fread(out.data(), 1, tag.dataSize, file) == tag.dataSize;
}

// ============================================================================
// Open
// ============================================================================
bool CVideoSourceFlv::Open(const char *filePath)
{
	Close();

	file = fopen(filePath, "rb");
	if (!file)
	{
		errorReason = "failed to open file";
		return false;
	}
	fseek(file, 0, SEEK_END);
	fileSize = ftell(file);
	fseek(file, 0, SEEK_SET);

	u8 hdr[9];
	if (fread(hdr, 1, 9, file) != 9 || hdr[0] != 'F' || hdr[1] != 'L' || hdr[2] != 'V')
		return FailOpen("not an FLV file");
	if (hdr[3] != 1)
		return FailOpen("unsupported FLV version " + std::to_string(hdr[3]));
	const u32 headerSize = BE32(hdr + 5);
	if (headerSize < 9 || (long)headerSize + 4 > fileSize)
		return FailOpen("malformed FLV header");
	// The header's audio/video presence flags are advisory -- muxers get them
	// wrong -- so the tags themselves decide what is in the file.
	firstTagPos = (long)headerSize + 4;   // PreviousTagSize0 follows the header

	if (!ScanHeaders())
		return FailOpen(errorReason.empty() ? "could not read the FLV tags" : errorReason);

	if (!InitVideoDecoder())
		return FailOpen(errorReason);

	if (audioFormat >= 0)
	{
		if (InitAudioDecoder())
			audioUsable = true;
		else
		{
			LOGWarning("CVideoSourceFlv: audio (SoundFormat %d) is not decodable here; continuing silent",
					   audioFormat);
			info.hasAudio = false;
			info.audioCodecName.clear();
		}
	}

	if (!AdoptMetadataKeyframes())
		indexScanPos = firstTagPos;
	SettleDuration();

	readPos = firstTagPos;
	audioPtsBase = -1.0;
	audioFramesEmitted = 0;
	skipUntilPts = -1.0;
	errorReason.clear();

	LOGD("CVideoSourceFlv: '%s' %s %dx%d %.2ffps %.3fs, audio '%s' %u Hz x%d, %s",
		 filePath, info.videoCodecName.c_str(), info.width, info.height, info.fps, info.duration,
		 info.audioCodecName.c_str(), info.audioSampleRate, info.audioChannels,
		 indexComplete ? "keyframe table from onMetaData" : "keyframes indexed on demand");
	return true;
}

// Reads tags from the start until the stream configuration is known: the
// first video tag (and, for H.264, its avcC), the first audio tag (and, for
// AAC, its AudioSpecificConfig), onMetaData. Bounded, so a file whose
// configuration never arrives is refused instead of read to the end.
bool CVideoSourceFlv::ScanHeaders()
{
	const long scanLimit = firstTagPos + 4 * 1024 * 1024;
	long pos = firstTagPos;
	bool firstVideoSeen = false;
	bool haveFirstVideoTs = false;
	bool audioConfigured = false;
	u32 prevVideoTs = 0;
	int videoDeltas = 0;
	double deltaSum = 0.0;

	STag tag;
	while (pos < scanLimit && ReadTag(pos, tag))
	{
		if (tag.encrypted)
		{
			errorReason = "encrypted FLV is not supported";
			return false;
		}
		if (tag.type == kTagScript && tag.dataSize > 0 && tag.dataSize < 1024 * 1024)
		{
			if (ReadTagData(tag, tagScratch))
				ParseMetadata(tagScratch.data(), tagScratch.size());
		}
		else if (tag.type == kTagVideo && tag.dataSize >= 1)
		{
			if (!ReadTagData(tag, tagScratch))
				break;
			const u8 *d = tagScratch.data();
			if (d[0] & 0x80)
			{
				// Enhanced RTMP: a FourCC follows instead of a codec id.
				errorReason = "FLV with an enhanced-RTMP video codec (HEVC/AV1/VP9 in FLV) is not supported";
				return false;
			}
			const int frameType = d[0] >> 4;
			const int codecId = d[0] & 0x0F;
			if (!firstVideoSeen)
			{
				firstVideoSeen = true;
				videoCodecId = codecId;
				info.videoCodecName = VideoCodecName(codecId);
				if (codecId != kVideoAVC)
				{
					// NAMED. A private build falls through to FFmpeg, which
					// decodes all of these; a store build tells the user which.
					errorReason = std::string("no OS decoder for this FLV's video codec (") +
								  VideoCodecName(codecId) + ")";
					return false;
				}
			}
			if (codecId == kVideoAVC && tag.dataSize >= 5 && frameType != 5)
			{
				const u8 avcType = d[1];
				if (avcType == 0 && avcConfig.empty())
				{
					avcConfig.assign(d + 5, d + tag.dataSize);
				}
				else if (avcType == 1)
				{
					const double pts = ((double)tag.timestampMs + (double)SI24(d + 2)) / 1000.0;
					if (!haveFirstVideoTs)
					{
						haveFirstVideoTs = true;
						startTime = pts;
					}
					else if (tag.timestampMs > prevVideoTs && videoDeltas < 30)
					{
						deltaSum += (double)(tag.timestampMs - prevVideoTs);
						videoDeltas++;
					}
					prevVideoTs = tag.timestampMs;
				}
			}
		}
		else if (tag.type == kTagAudio && tag.dataSize >= 1)
		{
			if (!ReadTagData(tag, tagScratch))
				break;
			const u8 *d = tagScratch.data();
			const int format = d[0] >> 4;
			if (audioFormat < 0)
			{
				audioFormat = format;
				pcmBits = (d[0] & 0x02) ? 16 : 8;
				info.hasAudio = true;
				info.audioChannels = (d[0] & 0x01) ? 2 : 1;
				static const u32 kRates[4] = { 5512, 11025, 22050, 44100 };
				info.audioSampleRate = kRates[(d[0] >> 2) & 3];
				if (format == kAudioMp3_8k) info.audioSampleRate = 8000;
				info.audioCodecName =
					(format == kAudioAac) ? "aac" :
					(format == kAudioMp3 || format == kAudioMp3_8k) ? "mp3" :
					(format == kAudioPcmLE || format == kAudioPcmPlatform) ? "pcm" : "unsupported";
			}
			if (format == kAudioAac && tag.dataSize >= 2 && d[1] == 0 && aacConfig.empty())
			{
				aacConfig.assign(d + 2, d + tag.dataSize);
				audioConfigured = true;
			}
			else if ((format == kAudioMp3 || format == kAudioMp3_8k) && !audioConfigured && tag.dataSize > 1)
			{
				u32 rate = 0; int ch = 0;
				if (Mp3HeaderInfo(d + 1, tag.dataSize - 1, rate, ch))
				{
					info.audioSampleRate = rate;
					info.audioChannels = ch;
					audioConfigured = true;
				}
			}
			else if (format != kAudioAac)
				audioConfigured = true;
		}

		const bool videoReady = firstVideoSeen && !avcConfig.empty() && haveFirstVideoTs;
		const bool audioReady = audioFormat < 0 || audioConfigured;
		// Eight frame intervals measure the frame rate when onMetaData does
		// not state it, and a second's worth of tags with no audio tag in
		// sight is a silent file.
		if (videoReady && audioReady && (videoDeltas >= 8 || prevVideoTs >= 1000))
			break;
		pos = tag.NextPos();
	}

	if (!firstVideoSeen)
	{
		errorReason = "no video stream in this FLV";
		return false;
	}
	if (avcConfig.empty())
	{
		errorReason = "FLV H.264 stream has no AVC sequence header";
		return false;
	}

	// The SPS is what the decoder will believe; metadata is only the fallback.
	int w = 0, h = 0;
	if (AvcCSize(avcConfig, w, h))
	{
		info.width = w;
		info.height = h;
	}
	if (info.width <= 0 || info.height <= 0)
	{
		errorReason = "could not determine the FLV's picture size";
		return false;
	}

	if (videoDeltas > 0)
	{
		const double measured = deltaSum / (double)videoDeltas / 1000.0;
		if (frameDuration <= 0.0 && measured > 0.0)
			frameDuration = measured;
	}
	if (info.fps <= 0.0 && frameDuration > 0.0)
		info.fps = 1.0 / frameDuration;
	if (frameDuration <= 0.0)
		frameDuration = (info.fps > 0.0) ? 1.0 / info.fps : 1.0 / 30.0;
	return true;
}

void CVideoSourceFlv::ParseMetadata(const u8 *data, size_t size)
{
	SAmfReader r(data, size);
	// The first value is the event name, a string: "onMetaData".
	SAmfValue name = ReadAmfValue(r, FAmfMember());
	if (!r.ok || name.type != 2)
		return;

	FAmfMember onMember = [this](const std::string &key, const SAmfValue &v, SAmfReader &)
	{
		if (v.type != 0) return;
		if (key == "duration" && v.number > 0.0 && std::isfinite(v.number))
			info.duration = v.number;
		else if (key == "width" && info.width == 0 && v.number > 0.0 && v.number < 16384.0)
			info.width = (int)v.number;
		else if (key == "height" && info.height == 0 && v.number > 0.0 && v.number < 16384.0)
			info.height = (int)v.number;
		else if (key == "framerate" && v.number > 0.0 && v.number < 1000.0)
		{
			info.fps = v.number;
			frameDuration = 1.0 / v.number;
		}
	};

	// "keyframes" is an object of two strict arrays; read it at depth 1 here
	// rather than teaching the generic member hook about nesting.
	SAmfReader probe = r;
	SAmfValue top = ReadAmfValue(r, onMember);
	(void)top;

	// Second pass for the keyframes table only. Cheap: onMetaData is small.
	r = probe;
	u8 type = r.U8();
	if (!r.ok || (type != 3 && type != 8)) return;
	if (type == 8) r.U32();
	while (r.ok && r.pos < r.n)
	{
		std::string key = r.ShortStr();
		if (!r.ok) return;
		if (key.empty() && r.pos < r.n && r.d[r.pos] == 9) return;
		if (key == "keyframes" && r.pos < r.n && (r.d[r.pos] == 3 || r.d[r.pos] == 8))
		{
			const u8 kt = r.U8();
			if (kt == 8) r.U32();
			while (r.ok && r.pos < r.n)
			{
				std::string sub = r.ShortStr();
				if (!r.ok) return;
				if (sub.empty() && r.pos < r.n && r.d[r.pos] == 9) { r.pos++; break; }
				SAmfValue arr = ReadAmfValue(r, FAmfMember());
				if (sub == "filepositions") metaKeyframePositions = arr.numbers;
			}
			continue;
		}
		ReadAmfValue(r, FAmfMember());
	}
}

// onMetaData's keyframe table is written by the muxer and wrong often enough
// (re-muxed files keep the old positions) that only its POSITIONS are taken,
// and each one is verified: it must be a video keyframe tag, and its time is
// read from the tag itself (the table's times are DTS, and some muxers write
// them rounded). One small read per keyframe -- a few hundred for an hour of
// video -- buys an index that is complete before the first seek. Any entry
// that fails discards the whole table and the lane indexes on demand.
bool CVideoSourceFlv::AdoptMetadataKeyframes()
{
	if (metaKeyframePositions.size() < 2)
		return false;
	std::vector<SKeyframe> adopted;
	adopted.reserve(metaKeyframePositions.size());
	for (double p : metaKeyframePositions)
	{
		if (!(p >= (double)firstTagPos && p < (double)fileSize))
			return false;
		STag tag;
		SKeyframe k;
		if (!ReadTag((long)p, tag) || !KeyframeAt(tag, k.time))
			return false;
		k.tagPos = tag.pos;
		if (!adopted.empty() && k.tagPos <= adopted.back().tagPos)
			return false;
		adopted.push_back(k);
	}
	keyframes.swap(adopted);
	indexComplete = true;
	indexScanPos = fileSize;
	return true;
}

// THE DURATION IS THE FILE'S, NOT THE METADATA'S. onMetaData states what the
// muxer intended; a download that stopped early keeps the full figure -- a
// real 1.9 MB file claimed 528 s -- and a seek bar built on it points at
// content that is not there. So the claim is checked against the file:
//  * the trailing PreviousTagSize leads, in one read, to the last tag; when it
//    is valid, the earlier of the two times wins;
//  * when it is NOT valid the file ends mid-tag, i.e. it is truncated, and the
//    tag headers are walked to the real end. That walk also completes the
//    seek index, so it is never paid twice -- and it is paid only by broken
//    files.
void CVideoSourceFlv::SettleDuration()
{
	double tail = -1.0;
	if (fileSize >= firstTagPos + 15)
	{
		u8 b[4];
		STag tag;
		if (fseek(file, fileSize - 4, SEEK_SET) == 0 && fread(b, 1, 4, file) == 4)
		{
			const u32 lastSize = BE32(b);
			const long lastPos = fileSize - 4 - (long)lastSize;
			if (lastSize >= 11 && lastPos >= firstTagPos && ReadTag(lastPos, tag) &&
				tag.NextPos() == fileSize && (tag.type == kTagAudio || tag.type == kTagVideo || tag.type == kTagScript))
				tail = (double)tag.timestampMs / 1000.0 - startTime + frameDuration;
		}
	}
	if (tail <= 0.0)
	{
		indexComplete = false;
		keyframes.clear();
		indexScanPos = firstTagPos;
		ExtendIndex(1e300);
		if (lastTagTimestampMs > 0)
			tail = (double)lastTagTimestampMs / 1000.0 - startTime + frameDuration;
	}
	if (tail > 0.0 && (info.duration <= 0.0 || tail < info.duration - 0.5))
		info.duration = tail;
}

// ============================================================================
// Decoder setup
// ============================================================================
bool CVideoSourceFlv::InitVideoDecoder()
{
#if defined(__APPLE__)
	CVideoDecoderHEVCVT *vt = new CVideoDecoderHEVCVT();
	vt->SetCodec(EMediaCodecId::H264);
	packetDecoder.reset(vt);
#elif defined(_WIN32)
	packetDecoder.reset(new CVideoDecoderHEVCMF(CVideoDecoderHEVCMF::ECodec::H264));
#else
	errorReason = "no OS video decoder on this platform";
	return false;
#endif
	if (!packetDecoder)
	{
		errorReason = "could not create an OS video decoder";
		return false;
	}
	if (abortPredicate)
		packetDecoder->SetAbortPredicate(abortPredicate);

	wantsAnnexB = packetDecoder->WantsAnnexB();
	const u8 *initData = avcConfig.data();
	int initSize = (int)avcConfig.size();
	if (!MT_AnnexB::ParseConfigRecord(avcConfig.data(), avcConfig.size(), false,
									  annexBParameterSets, nalLengthSize))
	{
		errorReason = "malformed AVC sequence header in this FLV";
		packetDecoder.reset();
		return false;
	}
	if (wantsAnnexB)
	{
		initData = annexBParameterSets.data();
		initSize = (int)annexBParameterSets.size();
	}

	if (!packetDecoder->Init(initData, initSize, info.width, info.height, 2))
	{
		errorReason = "OS decoder rejected this FLV's h264 stream: " + packetDecoder->GetErrorReason();
		packetDecoder.reset();
		return false;
	}
	return true;
}

bool CVideoSourceFlv::InitAudioDecoder()
{
	switch (audioFormat)
	{
		case kAudioPcmLE:
		case kAudioPcmPlatform:
			// "Platform endian" means little-endian in every file that exists:
			// the players that wrote it were x86. FFmpeg reads it the same way.
			return true;

		case kAudioAac:
#ifdef MT_HAVE_NATIVE_AAC
			if (aacConfig.empty())
				return false;
			aacDecoder.reset(new CAudioDecoderAACNative());
			if (!aacDecoder->Init(aacConfig.data(), (int)aacConfig.size()))
			{
				LOGWarning("CVideoSourceFlv: AAC decoder init failed: %s", aacDecoder->GetErrorReason().c_str());
				aacDecoder.reset();
				return false;
			}
			return true;
#else
			return false;
#endif

		case kAudioMp3:
		case kAudioMp3_8k:
#ifdef MT_HAVE_NATIVE_COMPRESSED_AUDIO
			mp3Decoder.reset(new CAudioDecoderCompressedNative());
			if (!mp3Decoder->Init(EMediaCodecId::MP3, info.audioSampleRate, info.audioChannels))
			{
				LOGWarning("CVideoSourceFlv: MP3 decoder init failed: %s", mp3Decoder->GetErrorReason().c_str());
				mp3Decoder.reset();
				return false;
			}
			return true;
#else
			return false;
#endif

		default:
			return false;
	}
}

// ============================================================================
// Reading
// ============================================================================
bool CVideoSourceFlv::ReadNextVideoPacket(std::vector<u8> &out, double &pts, bool &keyframe)
{
	STag tag;
	while (ReadTag(readPos, tag))
	{
		readPos = tag.NextPos();
		if (tag.dataSize == 0)
			continue;

		if (tag.type == kTagAudio && audioUsable)
		{
			if (ReadTagData(tag, tagScratch))
				DecodeAudioTag(tagScratch.data(), tagScratch.size(), tag.timestampMs);
			continue;
		}
		if (tag.type != kTagVideo || tag.dataSize < 5)
			continue;
		if (!ReadTagData(tag, out))
			return false;
		const int frameType = out[0] >> 4;
		if ((out[0] & 0x0F) != kVideoAVC || frameType == 5)
			continue;   // a command frame, or a codec switch this lane cannot follow
		if (out[1] != 1)
			continue;   // sequence header (already applied) or end of sequence

		pts = ((double)tag.timestampMs + (double)SI24(out.data() + 2)) / 1000.0 - startTime;
		keyframe = (frameType == 1);
		out.erase(out.begin(), out.begin() + 5);
		return true;
	}
	return false;
}

bool CVideoSourceFlv::ReadVideoFrame(SDecodedVideoFrame &out)
{
	if (!packetDecoder)
		return false;

	std::vector<u8> payload;
	for (;;)
	{
		if (Aborted())
		{
			errorReason.clear();   // abort is not an error (IVideoSource.h)
			return false;
		}

		double pts = 0.0;
		bool keyframe = false;
		bool decoded = false;
		if (!ReadNextVideoPacket(payload, pts, keyframe))
		{
			// End of file: drain the decoder one frame per call.
			if (!packetDecoder->DecodePacket(NULL, out))
				return false;
			decoded = true;
		}
		else
		{
			if (payload.empty())
				continue;
			const u8 *feed = payload.data();
			int feedSize = (int)payload.size();
			if (wantsAnnexB)
			{
				if (!MT_AnnexB::ConvertPacket(payload.data(), payload.size(), nalLengthSize, annexBScratch))
					continue;
				feed = annexBScratch.data();
				feedSize = (int)annexBScratch.size();
			}
			SVideoPacket pkt(feed, feedSize, (i64)llround(pts * 1000000.0), keyframe);
			if (packetDecoder->DecodePacket(&pkt, out))
				decoded = true;
			else
			{
				const std::string &err = packetDecoder->GetErrorReason();
				if (!err.empty())
				{
					errorReason = err;
					return false;
				}
				continue;   // buffering
			}
		}

		if (decoded)
		{
			// PRECISE SEEK: a frame before the target was only decoded so
			// that the target can be. Half a frame of tolerance absorbs
			// millisecond rounding in the tag timestamps.
			if (skipUntilPts >= 0.0 && out.pts < skipUntilPts - 0.5 * frameDuration)
				continue;
			skipUntilPts = -1.0;
			return true;
		}
	}
}

void CVideoSourceFlv::DecodeAudioTag(const u8 *data, size_t size, u32 timestampMs)
{
	if (size < 2)
		return;
	const int format = data[0] >> 4;
	if (format != audioFormat)
		return;   // a mid-stream switch this lane does not follow

	if (audioPtsBase < 0.0)
	{
		audioPtsBase = std::max(0.0, (double)timestampMs / 1000.0 - startTime);
		audioFramesEmitted = 0;
	}

	std::vector<s16> pcm;
	int ch = info.audioChannels;
	u32 rate = info.audioSampleRate;

	if (format == kAudioAac)
	{
#ifdef MT_HAVE_NATIVE_AAC
		if (!aacDecoder || data[1] != 1)
			return;   // the AudioSpecificConfig tag, already applied
		if (!aacDecoder->DecodePacket(data + 2, (int)size - 2, pcm, ch, rate))
		{
			LOGError("CVideoSourceFlv: AAC decode failed: %s", aacDecoder->GetErrorReason().c_str());
			return;
		}
#else
		return;
#endif
	}
	else if (format == kAudioMp3 || format == kAudioMp3_8k)
	{
#ifdef MT_HAVE_NATIVE_COMPRESSED_AUDIO
		if (!mp3Decoder)
			return;
		if (!mp3Decoder->DecodeChunk(data + 1, (int)size - 1, pcm, ch, rate))
		{
			LOGError("CVideoSourceFlv: MP3 decode failed: %s", mp3Decoder->GetErrorReason().c_str());
			return;
		}
#else
		return;
#endif
	}
	else if (format == kAudioPcmLE || format == kAudioPcmPlatform)
	{
		const u8 *p = data + 1;
		const size_t n = size - 1;
		if (pcmBits == 16)
		{
			pcm.resize(n / 2);
			for (size_t i = 0; i < pcm.size(); i++)
				pcm[i] = (s16)((u16)p[2*i] | ((u16)p[2*i+1] << 8));
		}
		else
		{
			pcm.resize(n);
			for (size_t i = 0; i < n; i++)
				pcm[i] = (s16)(((int)p[i] - 128) << 8);
		}
	}
	EmitAudio(pcm, ch, rate);
}

void CVideoSourceFlv::EmitAudio(std::vector<s16> &pcm, int channels, u32 rate)
{
	if (pcm.empty() || channels <= 0 || rate == 0)
		return;   // priming
	// The decoder's answer wins over the tag header's: FLV's SoundRate field
	// cannot express most real rates, and HE-AAC doubles the core rate.
	info.audioChannels = channels;
	info.audioSampleRate = rate;

	SDecodedAudio audio;
	audio.channels = channels;
	audio.sampleRate = rate;
	audio.pts = audioPtsBase + (double)audioFramesEmitted / (double)rate;
	audioFramesEmitted += pcm.size() / (size_t)channels;
	audio.pcm.swap(pcm);
	pendingAudio.push_back(std::move(audio));
}

bool CVideoSourceFlv::ReadAudio(SDecodedAudio &out)
{
	if (pendingAudio.empty())
		return false;
	out = std::move(pendingAudio.front());
	pendingAudio.pop_front();
	return true;
}

// ============================================================================
// Seek index
// ============================================================================
// A keyframe's time is when it is PRESENTED -- tag DTS plus the composition
// offset. With B-frames the two differ by a frame or two, and a seek that
// picked keyframes by DTS would land after its target.
bool CVideoSourceFlv::KeyframeAt(const STag &tag, double &outTime)
{
	if (tag.type != kTagVideo || tag.dataSize < 5)
		return false;
	u8 b[5];
	if (fseek(file, tag.DataPos(), SEEK_SET) != 0 || fread(b, 1, 5, file) != 5)
		return false;
	// Frame type 1, H.264, and a NAL packet rather than the sequence header.
	if ((b[0] >> 4) != 1 || (b[0] & 0x0F) != kVideoAVC || b[1] != 1)
		return false;
	outTime = std::max(0.0, ((double)tag.timestampMs + (double)SI24(b + 2)) / 1000.0 - startTime);
	return true;
}

void CVideoSourceFlv::ExtendIndex(double untilSeconds)
{
	if (indexComplete)
		return;
	STag tag;
	int sinceAbortCheck = 0;
	while (ReadTag(indexScanPos, tag))
	{
		if (++sinceAbortCheck >= 256)
		{
			sinceAbortCheck = 0;
			if (Aborted()) return;
		}
		indexScanPos = tag.NextPos();
		if (tag.type == kTagAudio || tag.type == kTagVideo)
			lastTagTimestampMs = std::max(lastTagTimestampMs, tag.timestampMs);
		SKeyframe k;
		if (!KeyframeAt(tag, k.time))
			continue;
		k.tagPos = tag.pos;
		keyframes.push_back(k);
		if (k.time > untilSeconds)
			return;
	}
	indexComplete = true;
}

const CVideoSourceFlv::SKeyframe *CVideoSourceFlv::KeyframeAtOrBefore(double seconds)
{
	ExtendIndex(seconds);
	const SKeyframe *chosen = nullptr;
	for (const SKeyframe &k : keyframes)
	{
		if (k.time <= seconds + 1e-6) chosen = &k;
		else break;
	}
	return chosen;
}

bool CVideoSourceFlv::LandOn(const SKeyframe &k)
{
	readPos = k.tagPos;
	if (packetDecoder) packetDecoder->Flush();
#ifdef MT_HAVE_NATIVE_AAC
	if (aacDecoder && !aacConfig.empty())
		aacDecoder->Init(aacConfig.data(), (int)aacConfig.size());   // re-callable by contract
#endif
#ifdef MT_HAVE_NATIVE_COMPRESSED_AUDIO
	if (mp3Decoder)
		mp3Decoder->Init(EMediaCodecId::MP3, info.audioSampleRate, info.audioChannels);
#endif
	pendingAudio.clear();
	audioPtsBase = -1.0;
	audioFramesEmitted = 0;
	errorReason.clear();
	return true;
}

// ============================================================================
// Seek
// ============================================================================
bool CVideoSourceFlv::Seek(double seconds)
{
	if (!file || !packetDecoder)
		return false;
	if (seconds < 0.0) seconds = 0.0;
	if (info.duration > 0.0 && seconds > info.duration) seconds = info.duration;

	const SKeyframe *k = KeyframeAtOrBefore(seconds);
	if (Aborted()) { errorReason.clear(); return false; }
	SKeyframe start;
	if (k) start = *k;
	else { start.tagPos = firstTagPos; start.time = 0.0; }   // before the first keyframe: the head
	LandOn(start);
	skipUntilPts = (seconds > start.time) ? seconds : -1.0;
	return true;
}

bool CVideoSourceFlv::SeekFast(double seconds, double *outLandedPts)
{
	if (!file || !packetDecoder)
		return false;
	if (seconds < 0.0) seconds = 0.0;
	if (info.duration > 0.0 && seconds > info.duration) seconds = info.duration;

	const SKeyframe *k = KeyframeAtOrBefore(seconds);
	if (Aborted()) { errorReason.clear(); return false; }
	SKeyframe start;
	if (k) start = *k;
	else { start.tagPos = firstTagPos; start.time = 0.0; }
	LandOn(start);
	skipUntilPts = -1.0;
	if (outLandedPts) *outLandedPts = start.time;
	return true;
}

bool CVideoSourceFlv::SeekFastForward(double seconds, double *outLandedPts)
{
	if (!file || !packetDecoder)
		return false;
	if (seconds < 0.0) seconds = 0.0;
	ExtendIndex(seconds);
	if (Aborted()) { errorReason.clear(); return false; }
	for (const SKeyframe &k : keyframes)
	{
		if (k.time >= seconds - 1e-6)
		{
			LandOn(k);
			skipUntilPts = -1.0;
			if (outLandedPts) *outLandedPts = k.time;
			return true;
		}
	}
	return false;   // no later keyframe: the caller falls back to a precise seek
}

// ============================================================================
// Abort plumbing / teardown
// ============================================================================
void CVideoSourceFlv::SetAbortPredicate(std::function<bool()> pred)
{
	abortPredicate = pred;
	if (packetDecoder) packetDecoder->SetAbortPredicate(pred);
}

void CVideoSourceFlv::WakeAbort()
{
	if (packetDecoder) packetDecoder->Abort();
}

void CVideoSourceFlv::Close()
{
	packetDecoder.reset();
#ifdef MT_HAVE_NATIVE_AAC
	aacDecoder.reset();
#endif
#ifdef MT_HAVE_NATIVE_COMPRESSED_AUDIO
	mp3Decoder.reset();
#endif
	if (file) { fclose(file); file = nullptr; }
	fileSize = 0;
	firstTagPos = readPos = 0;
	startTime = 0.0;
	videoCodecId = -1;
	avcConfig.clear();
	frameDuration = 0.0;
	annexBParameterSets.clear();
	annexBScratch.clear();
	nalLengthSize = 4;
	wantsAnnexB = false;
	skipUntilPts = -1.0;
	audioFormat = -1;
	aacConfig.clear();
	pcmBits = 16;
	audioUsable = false;
	pendingAudio.clear();
	audioPtsBase = -1.0;
	audioFramesEmitted = 0;
	keyframes.clear();
	indexScanPos = 0;
	indexComplete = false;
	lastTagTimestampMs = 0;
	metaKeyframePositions.clear();
	tagScratch.clear();
	info = SVideoInfo();
	errorReason.clear();
}
