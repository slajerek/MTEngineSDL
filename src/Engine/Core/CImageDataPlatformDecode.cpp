#include "CImageData.h"
#include "DBG_Log.h"
#include "SYS_FileUtf8.h"
// libjxl ships only in the image-codec bundle (MT_CAP_PHOTO_CODECS); an app
// that turns the capability off has no jxl headers, so JXL decode drops out.
#if defined(__has_include)
#if __has_include(<jxl/decode.h>)
#define MT_HAS_LIBJXL 1
#endif
#endif
#if MT_HAS_LIBJXL
#define JXL_STATIC_DEFINE
#include <jxl/decode.h>
#endif
#include <cstdio>
#include <limits>

// THE LAST RESORT: hand a file the engine's own decoder refused to the
// operating system's decoder.
//
// stb_image is strict by design -- it aborts on the first bad symbol and has
// no error recovery at all. The platform decoders do: ImageIO and WIC decode
// up to the corruption and keep what they got, which is why a photo that
// the photo app called "unsupported or corrupt" opens in Preview or in Explorer's
// preview pane without complaint. To a photographer that reads as OUR bug,
// because from where they are standing it is one.
//
// This runs ONLY after stb_image has failed AND the missing-EOI repair has
// failed (CImageData::Load). It is not a shortcut around the normal path: the
// normal path is faster, portable, and already handles every healthy file.
//
// PLATFORM PARITY IS DELIBERATELY IMPERFECT HERE, and that is a decision
// rather than an oversight. macOS gets ImageIO, Windows gets WIC, and Linux
// gets nothing -- there is no equivalent system decoder to call. So a
// pathologically damaged file may open on two of the three platforms. The
// alternative was to refuse it everywhere for the sake of symmetry, which
// helps nobody: the Linux user is no better off for the Mac user also being
// unable to see their photo.
bool CImageData::LoadWithPlatformDecoder(const char *fileName)
{
	ResetDecodeScaleOutputs();   // D-1 lifecycle: every public loader starts unscaled
#if defined(MACOS) || defined(__APPLE__)
	return LoadWithImageIO_Apple(fileName);
#elif defined(WIN32) || defined(_WIN32)
	return LoadWithWIC_Windows(fileName);
#else
	// Linux: no system image decoder to fall back on. The file stays refused,
	// which is the same behaviour as before this path existed.
	(void)fileName;
	return false;
#endif
}

#if !MT_HAS_LIBJXL
bool CImageData::LoadJXL(const char *fileName)
{
	ResetDecodeScaleOutputs();
	LOGError("CImageData::LoadJXL: JPEG XL not supported on this build (%s)", fileName);
	return false;
}
#else
bool CImageData::LoadJXL(const char *fileName)
{
	ResetDecodeScaleOutputs();   // D-1 lifecycle: every public loader starts unscaled
	FILE *f = SYS_FopenUtf8(fileName, "rb");
	if (!f) return false;
	fseek(f, 0, SEEK_END);
	const long fileSize = ftell(f);
	fseek(f, 0, SEEK_SET);
	if (fileSize <= 0) { fclose(f); return false; }
	std::vector<u8> bytes((size_t)fileSize);
	const bool readOk = fread(bytes.data(), 1, bytes.size(), f) == bytes.size();
	fclose(f);
	if (!readOk) return false;

	JxlDecoder *dec = JxlDecoderCreate(nullptr);
	if (!dec) return false;
	bool ok = JxlDecoderSubscribeEvents(dec, JXL_DEC_BASIC_INFO | JXL_DEC_FULL_IMAGE) == JXL_DEC_SUCCESS;
	if (ok) ok = JxlDecoderSetInput(dec, bytes.data(), bytes.size()) == JXL_DEC_SUCCESS;
	if (ok) JxlDecoderCloseInput(dec);

	JxlBasicInfo info = {};
	u8 *pixels = nullptr;
	while (ok)
	{
		const JxlDecoderStatus st = JxlDecoderProcessInput(dec);
		if (st == JXL_DEC_BASIC_INFO)
		{
			ok = JxlDecoderGetBasicInfo(dec, &info) == JXL_DEC_SUCCESS &&
				 info.xsize > 0 && info.ysize > 0 &&
				 info.xsize <= (size_t)std::numeric_limits<int>::max() &&
				 info.ysize <= (size_t)std::numeric_limits<int>::max();
		}
		else if (st == JXL_DEC_NEED_IMAGE_OUT_BUFFER)
		{
			const JxlPixelFormat format = { 4, JXL_TYPE_UINT8, JXL_NATIVE_ENDIAN, 0 };
			size_t size = 0;
			ok = JxlDecoderImageOutBufferSize(dec, &format, &size) == JXL_DEC_SUCCESS &&
				 size == (size_t)info.xsize * (size_t)info.ysize * 4;
			if (ok)
			{
				pixels = new (std::nothrow) u8[size];
				ok = pixels && JxlDecoderSetImageOutBuffer(dec, &format, pixels, size) == JXL_DEC_SUCCESS;
			}
		}
		else if (st == JXL_DEC_FULL_IMAGE)
			continue;
		else if (st == JXL_DEC_SUCCESS)
			break;
		else
			ok = false;
	}
	JxlDecoderDestroy(dec);
	if (!ok || !pixels) { delete[] pixels; return false; }
	width = (int)info.xsize;
	height = (int)info.ysize;
	type = IMG_TYPE_RGBA;
	resultData = pixels;
	return true;
}
#endif // MT_HAS_LIBJXL

// NON-MACOS STUB. The real body lives in CImageDataHEIF_Apple.mm, which is
// only ever compiled on macOS -- so on Windows and Linux the declaration in
// CImageData.h had no definition at all, an S-5 regression neither of those
// platforms had actually linked until the S-6 baseline pass caught it
// (CTestHeicHdrDecode's "off macOS the HDR arm declines" arm calls this
// unconditionally, precisely to prove the decline). Windows has no HEIC HDR
// gain-map decode and Linux has no HEIC decode at all, so declining
// unconditionally is correct on both, not a placeholder for one to be filled
// in later.
#if !defined(MACOS) && !defined(__APPLE__)
bool CImageData::LoadWithImageIO_AppleHDR(const char *fileName)
{
	(void)fileName;
	return false;
}

bool CImageData::HasGainMap(const char *fileName)
{
	(void)fileName;
	return false;   // no gain-map decode off macOS -- the stub above declines too
}
#endif

// ============================================================================
// FORMAT ROUTING TABLES (2026-10-17) -- see CImageData.h.
// ============================================================================
#include <algorithm>
#include <cctype>
#include <cstring>

namespace
{
	std::string LowerExt(const char *ext)
	{
		std::string e = ext ? ext : "";
		for (char &c : e)
			c = (char)tolower((unsigned char)c);
		return e;
	}

	bool Contains(const std::vector<std::string> &v, const char *ext)
	{
		const std::string e = LowerExt(ext);
		return !e.empty() && std::find(v.begin(), v.end(), e) != v.end();
	}

	// The curated half of PlatformImageExtensions. JPEG XL is always admitted
	// through bundled libjxl; every other row is matched against the UTI ImageIO
	// reports or the extension WIC's decoders declare.
	//
	// CURATED, NOT "EVERYTHING THE OS READS": ImageIO also reads PDF, PICT,
	// ASTC, PVR and ATX, and a photo browser that lists every PDF in a folder
	// as a photo is wrong. Formats the engine decodes itself (JPEG, PNG,
	// TIFF, WebP, HEIF, AVIF, RAW, KTX2, BMP, TGA, GIF) are not here either:
	// their own loaders run first and stay authoritative.
	struct SPlatformImageFormat
	{
		const char *ext;
		const char *appleUti;   // NULL: no ImageIO decoder (Windows-only row)
	};
	const SPlatformImageFormat kPlatformImageFormats[] = {
		{ ".jxl",  "public.jpeg-xl" },          // ImageIO since macOS 14; WIC with the JPEG XL extension
		{ ".exr",  "com.ilm.openexr-image" },
		{ ".jp2",  "public.jpeg-2000" },
		{ ".j2k",  "public.jpeg-2000" },
		{ ".jpf",  "public.jpeg-2000" },
		{ ".jpx",  "public.jpeg-2000" },
		{ ".psd",  "com.adobe.photoshop-image" },
		{ ".ico",  "com.microsoft.ico" },
		{ ".cur",  "com.microsoft.cur" },
		{ ".icns", "com.apple.icns" },
		{ ".dds",  "com.microsoft.dds" },
		{ ".hdr",  "public.radiance" },
		{ ".pbm",  "public.pbm" },
		{ ".pgm",  "public.pbm" },
		{ ".ppm",  "public.pbm" },
		{ ".pnm",  "public.pbm" },
		{ ".sgi",  "com.sgi.sgi-image" },
		{ ".mpo",  "public.mpo-image" },
		{ ".jxr",  NULL },                      // JPEG XR: WIC built-in since Windows 7
		{ ".wdp",  NULL },
		{ ".hdp",  NULL },
	};
}

const std::vector<std::string> &CImageData::RawExtensions()
{
	// LibRaw's mainstream camera extensions. The first nine are the original
	// set; the rest were added 2026-10-17 (Nikon .nrw, Samsung .srw, Leica
	// .rwl, Hasselblad .3fr/.fff, Phase One .iiq, Epson .erf, Minolta .mrw,
	// Mamiya .mef, Leaf .mos, Kodak .kdc/.dcr/.k25, Canon .crw, Sony
	// .sr2/.srf, Olympus .ori). LibRaw is CDDL in every build, so all of them
	// are in every tier. `.raw` is left out on purpose: it is also the name of
	// every headerless pixel dump, and listing it would show those files as
	// photos that then fail to open.
	static const std::vector<std::string> kRaw = {
		".cr2", ".cr3", ".nef", ".arw", ".dng", ".raf", ".rw2", ".orf", ".pef",
		".nrw", ".srw", ".rwl", ".3fr", ".fff", ".iiq", ".erf", ".mrw", ".mef",
		".mos", ".kdc", ".dcr", ".k25", ".crw", ".sr2", ".srf", ".ori",
	};
	return kRaw;
}

bool CImageData::IsRawExtension(const char *extWithDot)
{
	return Contains(RawExtensions(), extWithDot);
}

const std::vector<std::string> &CImageData::PlatformImageExtensions()
{
	// Built once: what the OS decodes does not change under a running
	// process except by the user installing a codec extension, and a list
	// that changed mid-session would make a folder's contents flicker.
	static const std::vector<std::string> kList = []()
	{
		std::vector<std::string> ids;
		QueryPlatformDecoderIdentifiers(ids);
		for (std::string &id : ids)
			id = LowerExt(id.c_str());
		std::vector<std::string> out;
		for (const SPlatformImageFormat &f : kPlatformImageFormats)
		{
#if defined(MACOS) || defined(__APPLE__)
			const bool present = strcmp(f.ext, ".jxl") == 0 ||
				(f.appleUti != NULL && Contains(ids, f.appleUti));
#else
			// JPEG XL is decoded by the bundled BSD-licensed libjxl. Do not make
			// folder visibility depend on a WIC extension that may be absent or,
			// on ARM64, registered but impossible to instantiate.
			const bool present = strcmp(f.ext, ".jxl") == 0 || Contains(ids, f.ext);
#endif
			if (present)
				out.push_back(f.ext);
		}
		LOGD("CImageData::PlatformImageExtensions: %zu of %zu curated formats decodable here",
			 out.size(), sizeof(kPlatformImageFormats) / sizeof(kPlatformImageFormats[0]));
		return out;
	}();
	return kList;
}

bool CImageData::IsPlatformImageExtension(const char *extWithDot)
{
	return Contains(PlatformImageExtensions(), extWithDot);
}

const std::vector<std::string> &CImageData::StbExtraImageExtensions()
{
	// stb_image's PSD (composite only, 8/16-bit RGB), HDR (Radiance RGBE)
	// and PNM (binary P5/P6 -- so .pgm/.ppm, not the 1-bit .pbm).
	static const std::vector<std::string> kStb = { ".psd", ".hdr", ".pgm", ".ppm" };
	return kStb;
}

#if !defined(MACOS) && !defined(__APPLE__) && !defined(WIN32) && !defined(_WIN32)
void CImageData::QueryPlatformDecoderIdentifiers(std::vector<std::string> &out)
{
	out.clear();   // Linux: no OS image decoder to ask
}
#endif
