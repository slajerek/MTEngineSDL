#include "CAudioDecoderCompressedMF.h"

#if defined(_WIN32)

#include "MT_AudioFrames.h"
#include "MFComThreadGuard.h"
#include "DBG_Log.h"

#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <wmcodecdsp.h>
#include <cstring>

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfuuid.lib")

using MFComThreadGuard::EnsureComInitializedForThisThread;
using MFComThreadGuard::EnsureMFStarted;

CAudioDecoderCompressedMF::CAudioDecoderCompressedMF() {}
CAudioDecoderCompressedMF::~CAudioDecoderCompressedMF() { Teardown(); }

void CAudioDecoderCompressedMF::Teardown()
{
	if (decoderMFT) { decoderMFT->Release(); decoderMFT = nullptr; }
	outputChannels = 0;
	outputSampleRate = 0;
	carry.clear();
}

bool CAudioDecoderCompressedMF::Init(EMediaCodecId codec, u32 sampleRate, int channels,
									 const u8 *config, size_t configSize)
{
	Teardown();
	errorReason.clear();
	codecId = codec;

	GUID subtype = {};
	switch (codec)
	{
		case EMediaCodecId::MP3: subtype = MFAudioFormat_MP3; break;
		case EMediaCodecId::MP2: subtype = MFAudioFormat_MPEG; break;
		case EMediaCodecId::AC3: subtype = MFAudioFormat_Dolby_AC3; break;
		// UNVERIFIED on Windows: the Dolby decoder MFT that ships with
		// Windows takes both; the Windows probe checks it is enumerable.
		case EMediaCodecId::EAC3: subtype = MFAudioFormat_Dolby_DDPlus; break;
		// Windows 10+ ships a FLAC decoder MFT. UNVERIFIED, like the rest of
		// this file's additions: see the user-data candidates below.
		case EMediaCodecId::FLAC: subtype = MFAudioFormat_FLAC; break;
		default:
			errorReason = "CAudioDecoderCompressedMF: unsupported codec";
			return false;
	}
	if (sampleRate == 0 || channels <= 0)
	{
		errorReason = "CAudioDecoderCompressedMF: container gave no rate or channel count";
		return false;
	}

	EnsureComInitializedForThisThread();
	EnsureMFStarted();

	HRESULT hr = E_FAIL;
	if (codec == EMediaCodecId::AC3 || codec == EMediaCodecId::EAC3)
	{
		// MFTEnumEx returns the Dolby IEC-61937 *converter* on current Windows,
		// which is passthrough for SPDIF/HDMI and cannot produce PCM. The SDK's
		// documented Dolby Digital Plus decoder is a separate system MFT and
		// accepts both AC-3 and E-AC-3 elementary frames.
		hr = CoCreateInstance(CLSID_CMSDDPlusDecMFT, nullptr, CLSCTX_INPROC_SERVER,
						  IID_PPV_ARGS(&decoderMFT));
	}
	else
	{
		// MP2/MP3/FLAC have no single decoder CLSID shared by all supported
		// Windows editions, so enumerate the decoder for the exact input type.
		MFT_REGISTER_TYPE_INFO inInfo = { MFMediaType_Audio, subtype };
		IMFActivate **activates = nullptr;
		UINT32 count = 0;
		hr = MFTEnumEx(MFT_CATEGORY_AUDIO_DECODER, MFT_ENUM_FLAG_ALL,
					  &inInfo, nullptr, &activates, &count);
		if (SUCCEEDED(hr) && count > 0)
			hr = activates[0]->ActivateObject(IID_PPV_ARGS(&decoderMFT));
		else if (SUCCEEDED(hr))
			hr = MF_E_TOPO_CODEC_NOT_FOUND;
		for (UINT32 i = 0; i < count; i++) if (activates[i]) activates[i]->Release();
		if (activates) CoTaskMemFree(activates);
	}
	if (FAILED(hr) || !decoderMFT)
	{
		decoderMFT = nullptr;
		errorReason = "Media Foundation could not activate the audio decoder";
		return false;
	}

	// FLAC's configuration rides in MF_MT_USER_DATA, and Microsoft documents
	// no layout for it. The candidates are tried in order and the first the
	// MFT accepts wins (and is logged, so the Windows run says which): the
	// codec private exactly as the container stored it ("fLaC" + metadata
	// blocks for Matroska), the STREAMINFO block with its 4-byte header, the
	// bare 34-byte body.
	std::vector<std::vector<u8>> userData;
	int bitsPerSample = 0;
	if (codec == EMediaCodecId::FLAC)
	{
		MT_AudioFrames::SFlacStreamInfo si;
		if (!MT_AudioFrames::ParseFlacStreamInfo(config, configSize, si))
		{
			errorReason = "CAudioDecoderCompressedMF: FLAC without a readable STREAMINFO";
			Teardown();
			return false;
		}
		sampleRate = si.sampleRate;
		channels = si.channels;
		bitsPerSample = si.bitsPerSample;
		userData.push_back(std::vector<u8>(config, config + configSize));
		std::vector<u8> block = { 0x80, 0, 0, 34 };
		block.insert(block.end(), si.body, si.body + 34);
		userData.push_back(block);
		userData.push_back(std::vector<u8>(si.body, si.body + 34));
	}
	else
	{
		userData.push_back(std::vector<u8>());   // one pass, no user data
	}

	for (size_t attempt = 0; attempt < userData.size(); attempt++)
	{
		IMFMediaType *inputType = nullptr;
		hr = MFCreateMediaType(&inputType);
		if (SUCCEEDED(hr))
		{
			inputType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
			inputType->SetGUID(MF_MT_SUBTYPE, subtype);
			inputType->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, (UINT32)sampleRate);
			inputType->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, (UINT32)channels);
			if (bitsPerSample > 0)
				inputType->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, (UINT32)bitsPerSample);
			if (!userData[attempt].empty())
				inputType->SetBlob(MF_MT_USER_DATA, userData[attempt].data(), (UINT32)userData[attempt].size());
			hr = decoderMFT->SetInputType(0, inputType, 0);
		}
		if (inputType) inputType->Release();
		if (SUCCEEDED(hr))
		{
			if (codec == EMediaCodecId::FLAC)
				LOGD("CAudioDecoderCompressedMF: FLAC input type accepted with user-data candidate %zu (%zu bytes)",
					 attempt, userData[attempt].size());
			break;
		}
	}
	if (FAILED(hr))
	{
		errorReason = "IMFTransform::SetInputType failed";
		Teardown();
		return false;
	}

	if (!SetOutputTypePCM())
	{
		Teardown();
		return false;
	}
	return true;
}

// Pick the MFT's first 16-bit PCM output type, exactly as CAudioDecoderAACMF
// does, and LEARN rate/channels from it rather than assuming the container's.
bool CAudioDecoderCompressedMF::SetOutputTypePCM()
{
	if (!decoderMFT) return false;
	for (DWORD i = 0; ; i++)
	{
		IMFMediaType *candidate = nullptr;
		if (FAILED(decoderMFT->GetOutputAvailableType(0, i, &candidate)) || !candidate)
			break;
		GUID sub = {};
		UINT32 bits = 0;
		const bool isPcm16 = SUCCEEDED(candidate->GetGUID(MF_MT_SUBTYPE, &sub)) &&
							 sub == MFAudioFormat_PCM &&
							 SUCCEEDED(candidate->GetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, &bits)) &&
							 bits == 16;
		if (isPcm16 && SUCCEEDED(decoderMFT->SetOutputType(0, candidate, 0)))
		{
			UINT32 ch = 0, rate = 0;
			if (SUCCEEDED(candidate->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &ch)) && ch > 0)
				outputChannels = (int)ch;
			if (SUCCEEDED(candidate->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &rate)) && rate > 0)
				outputSampleRate = (u32)rate;
			candidate->Release();
			return true;
		}
		candidate->Release();
	}
	errorReason = "no 16-bit PCM output type offered by the audio decoder MFT";
	return false;
}

bool CAudioDecoderCompressedMF::DecodeOneFrame(const u8 *data, int size, std::vector<s16> &outPCM)
{
	IMFSample *inputSample = nullptr;
	IMFMediaBuffer *inputBuffer = nullptr;
	HRESULT hr = MFCreateSample(&inputSample);
	if (SUCCEEDED(hr)) hr = MFCreateMemoryBuffer((DWORD)size, &inputBuffer);
	if (SUCCEEDED(hr))
	{
		BYTE *raw = nullptr;
		hr = inputBuffer->Lock(&raw, nullptr, nullptr);
		if (SUCCEEDED(hr))
		{
			memcpy(raw, data, (size_t)size);
			inputBuffer->Unlock();
			inputBuffer->SetCurrentLength((DWORD)size);
			hr = inputSample->AddBuffer(inputBuffer);
		}
	}
	if (SUCCEEDED(hr)) hr = decoderMFT->ProcessInput(0, inputSample, 0);
	if (inputBuffer) inputBuffer->Release();
	if (inputSample) inputSample->Release();
	if (FAILED(hr))
	{
		errorReason = "IMFTransform::ProcessInput failed";
		return false;
	}

	MFT_OUTPUT_STREAM_INFO streamInfo = {};
	decoderMFT->GetOutputStreamInfo(0, &streamInfo);
	bool mftProvidesSamples = (streamInfo.dwFlags &
		(MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;

	for (;;)
	{
		IMFSample *outputSample = nullptr;
		if (!mftProvidesSamples)
		{
			IMFMediaBuffer *outputBuffer = nullptr;
			if (FAILED(MFCreateSample(&outputSample)) ||
				FAILED(MFCreateMemoryBuffer(streamInfo.cbSize, &outputBuffer)))
			{
				if (outputSample) outputSample->Release();
				errorReason = "failed to allocate MFT output sample/buffer";
				return false;
			}
			outputSample->AddBuffer(outputBuffer);
			outputBuffer->Release();
		}

		MFT_OUTPUT_DATA_BUFFER outputDataBuffer = {};
		outputDataBuffer.dwStreamID = 0;
		outputDataBuffer.pSample = outputSample;
		DWORD statusFlags = 0;
		HRESULT hrOut = decoderMFT->ProcessOutput(0, 1, &outputDataBuffer, &statusFlags);

		if (hrOut == MF_E_TRANSFORM_NEED_MORE_INPUT)
		{
			if (outputSample) outputSample->Release();
			if (outputDataBuffer.pEvents) outputDataBuffer.pEvents->Release();
			break;   // this frame is drained -- normal
		}
		if (hrOut == MF_E_TRANSFORM_STREAM_CHANGE)
		{
			if (outputSample) outputSample->Release();
			if (outputDataBuffer.pEvents) outputDataBuffer.pEvents->Release();
			if (!SetOutputTypePCM())
			{
				errorReason = "output type renegotiation failed after MF_E_TRANSFORM_STREAM_CHANGE";
				return false;
			}
			decoderMFT->GetOutputStreamInfo(0, &streamInfo);
			mftProvidesSamples = (streamInfo.dwFlags &
				(MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
			continue;
		}
		if (FAILED(hrOut))
		{
			if (outputSample) outputSample->Release();
			if (outputDataBuffer.pEvents) outputDataBuffer.pEvents->Release();
			errorReason = "IMFTransform::ProcessOutput failed";
			return false;
		}

		IMFSample *resultSample = outputDataBuffer.pSample ? outputDataBuffer.pSample : outputSample;
		IMFMediaBuffer *contiguous = nullptr;
		if (resultSample && SUCCEEDED(resultSample->ConvertToContiguousBuffer(&contiguous)))
		{
			BYTE *raw = nullptr;
			DWORD rawLen = 0;
			if (SUCCEEDED(contiguous->Lock(&raw, nullptr, &rawLen)))
			{
				const size_t sampleCount = (size_t)rawLen / sizeof(s16);
				const size_t oldSize = outPCM.size();
				outPCM.resize(oldSize + sampleCount);
				memcpy(outPCM.data() + oldSize, raw, (size_t)rawLen);
				contiguous->Unlock();
			}
			contiguous->Release();
		}
		if (outputDataBuffer.pEvents) outputDataBuffer.pEvents->Release();
		if (outputDataBuffer.pSample) outputDataBuffer.pSample->Release();
		if (outputSample && outputSample != outputDataBuffer.pSample) outputSample->Release();
	}
	return true;
}

bool CAudioDecoderCompressedMF::DecodeChunk(const u8 *data, int size, std::vector<s16> &outPCM,
											int &outChannels, u32 &outSampleRate)
{
	outPCM.clear();
	outChannels = outputChannels;
	outSampleRate = outputSampleRate;

	if (!decoderMFT)
	{
		errorReason = "transform not initialized";
		return false;
	}
	if (!data || size <= 0)
		return true;

	const u8 *buf;
	size_t avail;
	std::vector<u8> joined;
	if (carry.empty()) { buf = data; avail = (size_t)size; }
	else
	{
		joined.reserve(carry.size() + (size_t)size);
		joined.insert(joined.end(), carry.begin(), carry.end());
		joined.insert(joined.end(), data, data + size);
		buf = joined.data(); avail = joined.size();
	}

	// FLAC: one container block is one frame, and a FLAC frame header has no
	// length to resynchronise by -- the chunk goes to the MFT whole.
	if (codecId == EMediaCodecId::FLAC)
	{
		if (!DecodeOneFrame(data, size, outPCM))
			return false;
		outChannels = outputChannels;
		outSampleRate = outputSampleRate;
		return true;
	}

	const bool isAc3 = (codecId == EMediaCodecId::AC3 || codecId == EMediaCodecId::EAC3);
	size_t pos = 0;
	for (;;)
	{
		pos += isAc3 ? MT_AudioFrames::FindAc3Sync(buf + pos, avail - pos)
					 : MT_AudioFrames::FindMpegSync(buf + pos, avail - pos);
		if (pos >= avail) break;
		const size_t frameSize = isAc3
			? MT_AudioFrames::Ac3FrameSize(buf + pos, avail - pos)
			: MT_AudioFrames::MpegFrameSize(buf + pos, avail - pos);
		if (frameSize == 0) break;
		if (!DecodeOneFrame(buf + pos, (int)frameSize, outPCM))
			return false;
		pos += frameSize;
	}

	carry.assign(buf + pos, buf + avail);
	if (carry.size() > 64 * 1024) carry.clear();

	outChannels = outputChannels;
	outSampleRate = outputSampleRate;
	return true;
}

#endif // _WIN32
