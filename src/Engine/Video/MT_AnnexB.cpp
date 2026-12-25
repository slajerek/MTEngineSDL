#include "MT_AnnexB.h"
#include "DBG_Log.h"
#include <cstring>

namespace
{
	inline void AppendStartCode(std::vector<u8> &out)
	{
		static const u8 kStartCode[4] = { 0x00, 0x00, 0x00, 0x01 };
		out.insert(out.end(), kStartCode, kStartCode + 4);
	}

	inline u32 ReadBE(const u8 *p, int n)
	{
		u32 v = 0;
		for (int i = 0; i < n; i++)
			v = (v << 8) | p[i];
		return v;
	}

	// Copy `count` length-prefixed (always 2-byte, inside a config record) NAL
	// units starting at *pos, each preceded by a start code. Advances *pos.
	bool CopyPrefixedNals(const u8 *cfg, size_t cfgLen, size_t *pos,
						  unsigned count, std::vector<u8> &out)
	{
		for (unsigned i = 0; i < count; i++)
		{
			if (*pos + 2 > cfgLen)
				return false;
			const u32 nalLen = ReadBE(cfg + *pos, 2);
			*pos += 2;
			if (*pos + nalLen > cfgLen)
				return false;
			AppendStartCode(out);
			out.insert(out.end(), cfg + *pos, cfg + *pos + nalLen);
			*pos += nalLen;
		}
		return true;
	}
}

bool MT_AnnexB::ParseConfigRecord(const u8 *cfg, size_t cfgLen, bool isHevc,
								  std::vector<u8> &outParameterSets, int &outNalLengthSize)
{
	outParameterSets.clear();
	outNalLengthSize = 4;

	if (cfg == NULL || cfgLen == 0)
		return false;

	if (!isHevc)
	{
		// avcC: 5 fixed bytes, then SPS array, then PPS array. The length size
		// lives in the low 2 bits of byte 4 (the other 6 are reserved 1s).
		if (cfgLen < 7)
			return false;
		outNalLengthSize = (int)((cfg[4] & 0x03) + 1);
		size_t pos = 5;
		const unsigned numSps = cfg[pos++] & 0x1F;
		if (!CopyPrefixedNals(cfg, cfgLen, &pos, numSps, outParameterSets))
			return false;
		if (pos >= cfgLen)
			return true;   // SPS present, PPS in-band: unusual but not an error
		const unsigned numPps = cfg[pos++];
		if (!CopyPrefixedNals(cfg, cfgLen, &pos, numPps, outParameterSets))
			return false;
		return true;
	}

	// hvcC: 22 fixed bytes, then an array-of-arrays (VPS, SPS, PPS, SEI...).
	// The length size is in the low 2 bits of byte 21.
	if (cfgLen < 23)
		return false;
	outNalLengthSize = (int)((cfg[21] & 0x03) + 1);
	size_t pos = 22;
	const unsigned numArrays = cfg[pos++];
	for (unsigned a = 0; a < numArrays; a++)
	{
		// One byte of array_completeness/reserved/NAL_unit_type, which the
		// Annex-B stream does not carry: the NAL header inside each unit
		// already says what it is.
		if (pos + 3 > cfgLen)
			return false;
		pos += 1;
		const unsigned numNalus = ReadBE(cfg + pos, 2);
		pos += 2;
		if (!CopyPrefixedNals(cfg, cfgLen, &pos, numNalus, outParameterSets))
			return false;
	}
	return true;
}

bool MT_AnnexB::ConvertPacket(const u8 *data, size_t size, int nalLengthSize,
							  std::vector<u8> &out)
{
	out.clear();
	if (data == NULL || size == 0)
		return false;
	if (nalLengthSize != 1 && nalLengthSize != 2 && nalLengthSize != 4)
		return false;

	// Every NAL grows by (4 - nalLengthSize) bytes at most; reserving the
	// worst case keeps this to one allocation on the decode thread.
	out.reserve(size + (size / 8) + 16);

	size_t pos = 0;
	while (pos + (size_t)nalLengthSize <= size)
	{
		const u32 nalLen = ReadBE(data + pos, nalLengthSize);
		pos += (size_t)nalLengthSize;
		if (nalLen == 0)
			continue;               // a zero-length NAL is skippable, not fatal
		if (pos + nalLen > size)
		{
			// Truncated relative to its own prefix: the packet is corrupt, and
			// handing a decoder half a NAL is how a crash gets blamed on the
			// decoder.
			LOGWarning("MT_AnnexB::ConvertPacket: NAL length %u overruns %zu-byte packet", nalLen, size);
			return false;
		}
		AppendStartCode(out);
		out.insert(out.end(), data + pos, data + pos + nalLen);
		pos += nalLen;
	}
	return !out.empty();
}

// ============================================================================
// Annex-B -> avcC (2026-10-17)
// ============================================================================
namespace
{
	// Calls fn(nal, len) for each NAL unit between start codes. Trailing
	// zero bytes belong to the next start code (a 4-byte code is a zero
	// byte plus a 3-byte one), so they are trimmed from the NAL before it.
	template <typename F>
	void ForEachAnnexBNal(const u8 *data, size_t size, F fn)
	{
		size_t i = 0;
		size_t nalStart = (size_t)-1;
		while (i + 3 <= size)
		{
			if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1)
			{
				if (nalStart != (size_t)-1)
				{
					size_t end = i;
					while (end > nalStart && data[end - 1] == 0)
						end--;
					if (end > nalStart)
						fn(data + nalStart, end - nalStart);
				}
				i += 3;
				nalStart = i;
				continue;
			}
			i++;
		}
		if (nalStart != (size_t)-1 && nalStart < size)
			fn(data + nalStart, size - nalStart);
	}
}

bool MT_AnnexB::IsAnnexB(const u8 *data, size_t size)
{
	if (data == NULL)
		return false;
	if (size >= 3 && data[0] == 0 && data[1] == 0 && data[2] == 1)
		return true;
	return size >= 4 && data[0] == 0 && data[1] == 0 && data[2] == 0 && data[3] == 1;
}

bool MT_AnnexB::BuildAvcCFromAnnexB(const u8 *data, size_t size, std::vector<u8> &outAvcC)
{
	outAvcC.clear();
	if (data == NULL || size == 0)
		return false;

	std::vector<std::vector<u8>> sps, pps;
	ForEachAnnexBNal(data, size, [&](const u8 *nal, size_t len)
	{
		const int type = nal[0] & 0x1F;
		std::vector<std::vector<u8>> *dst = (type == 7) ? &sps : (type == 8) ? &pps : NULL;
		if (dst == NULL || len > 0xFFFF)
			return;
		std::vector<u8> v(nal, nal + len);
		for (const std::vector<u8> &have : *dst)
			if (have == v)
				return;
		if (dst->size() < 31)
			dst->push_back(v);
	});
	if (sps.empty() || pps.empty() || sps[0].size() < 4)
		return false;

	outAvcC.push_back(1);              // configurationVersion
	outAvcC.push_back(sps[0][1]);      // AVCProfileIndication
	outAvcC.push_back(sps[0][2]);      // profile_compatibility
	outAvcC.push_back(sps[0][3]);      // AVCLevelIndication
	outAvcC.push_back(0xFF);           // 6 reserved bits + lengthSizeMinusOne = 3
	outAvcC.push_back((u8)(0xE0 | sps.size()));
	for (const std::vector<u8> &v : sps)
	{
		outAvcC.push_back((u8)(v.size() >> 8));
		outAvcC.push_back((u8)(v.size() & 0xFF));
		outAvcC.insert(outAvcC.end(), v.begin(), v.end());
	}
	outAvcC.push_back((u8)pps.size());
	for (const std::vector<u8> &v : pps)
	{
		outAvcC.push_back((u8)(v.size() >> 8));
		outAvcC.push_back((u8)(v.size() & 0xFF));
		outAvcC.insert(outAvcC.end(), v.begin(), v.end());
	}
	return true;
}

bool MT_AnnexB::AnnexBToLengthPrefixed(const u8 *data, size_t size, std::vector<u8> &out)
{
	out.clear();
	if (data == NULL || size == 0)
		return false;
	out.reserve(size + 16);
	ForEachAnnexBNal(data, size, [&](const u8 *nal, size_t len)
	{
		out.push_back((u8)(len >> 24));
		out.push_back((u8)(len >> 16));
		out.push_back((u8)(len >> 8));
		out.push_back((u8)(len & 0xFF));
		out.insert(out.end(), nal, nal + len);
	});
	return !out.empty();
}
