// Custom media sink receiving the H.264 samples of MediaCapture (StartRecordToCustomSinkAsync).
//
// The capture engine of MediaCapture (IMFCaptureRecordSink::SetCustomSink) adds one stream sink per
// recorded stream with IMFMediaSink::AddStreamSink, passing the output type of the encoder
// (MFVideoFormat_H264), then drives the stream sinks with the presentation clock:
// OnClockStart -> the stream sink queues MEStreamSinkStarted and MEStreamSinkRequestSample events,
// the engine answers each request with ProcessSample. At the end of the recording the engine places a
// marker (MEStreamSinkMarker is expected back), stops the clock, and shuts the sink down.
// The design follows the media sink of the Windows 8.1 "Real-time communication" sample (StspMediaSink),
// written with plain COM classes (like the callbacks of wp81camdump) instead of WRL.

#include "stdafx.h"
#include "H264Sink.h"

using Microsoft::WRL::ComPtr;
namespace WF = ABI::Windows::Foundation;
namespace WFC = ABI::Windows::Foundation::Collections;
namespace WM = ABI::Windows::Media;

H264SinkStats h264SinkStats = {};

// Latency (see H264SinkLatency). The encoder strips the capture time from its output samples, so the input
// samples of the encoder are noted by a hook (H264SinkNoteEncoderInput), and found again in the sink by their
// sample time (kept by the encoder). The presentation clock can't be used: it follows the samples
// (clock - sample time is always one frame).
static SRWLOCK latencyLock = SRWLOCK_INIT;
static H264SinkLatency latencyStats = {};

#define ENCODER_INPUTS 64 // ~2 s at 30 fps: more than the frames inside the encoder
struct EncoderInput
{
	LONGLONG sampleTime, inputTime, captureTime;
};
static EncoderInput encoderInputs[ENCODER_INPUTS];
static LONG encoderInputCount = 0; // total, the last ENCODER_INPUTS are kept

void H264SinkNoteEncoderInput(LONGLONG sampleTime, LONGLONG inputTime, LONGLONG captureTime)
{
	AcquireSRWLockExclusive(&latencyLock);
	EncoderInput &input = encoderInputs[encoderInputCount % ENCODER_INPUTS];
	input.sampleTime = sampleTime;
	input.inputTime = inputTime;
	input.captureTime = captureTime;
	encoderInputCount++;
	ReleaseSRWLockExclusive(&latencyLock);
}

// Finds the encoder input of an output sample, by its sample time (the encoder may round it to the ms).
// Returns FALSE when not found; *nearest is then the smallest difference seen (-1: no input at all).
static BOOL FindEncoderInput(LONGLONG sampleTime, EncoderInput *found, LONGLONG *nearest)
{
	LONGLONG best = -1;
	AcquireSRWLockShared(&latencyLock);
	LONG count = encoderInputCount < ENCODER_INPUTS ? encoderInputCount : ENCODER_INPUTS;
	for (LONG i = 0; i < count; i++)
	{
		LONGLONG diff = encoderInputs[i].sampleTime - sampleTime;
		if (diff < 0) diff = -diff;
		if (best < 0 || diff < best)
		{
			best = diff;
			*found = encoderInputs[i];
		}
	}
	ReleaseSRWLockShared(&latencyLock);
	*nearest = best;
	return best >= 0 && best <= 10000;
}

static void AddLatency(LONGLONG encoded, LONGLONG sent, LONGLONG camera)
{
	AcquireSRWLockExclusive(&latencyLock);
	if (latencyStats.count == 0 || encoded < latencyStats.encodedMin) latencyStats.encodedMin = encoded;
	if (latencyStats.count == 0 || encoded > latencyStats.encodedMax) latencyStats.encodedMax = encoded;
	if (latencyStats.count == 0 || sent > latencyStats.sentMax) latencyStats.sentMax = sent;
	latencyStats.encodedSum += encoded;
	latencyStats.sentSum += sent;
	latencyStats.count++;
	if (camera >= 0)
	{
		latencyStats.cameraSum += camera;
		latencyStats.cameraCount++;
	}
	ReleaseSRWLockExclusive(&latencyLock);
}

void H264SinkTakeLatency(H264SinkLatency *latency)
{
	AcquireSRWLockExclusive(&latencyLock);
	*latency = latencyStats;
	memset(&latencyStats, 0, sizeof(latencyStats));
	ReleaseSRWLockExclusive(&latencyLock);
}

// QPC time in 100 ns units, as MFSampleExtension_DeviceTimestamp
LONGLONG H264SinkQpcNow()
{
	static LARGE_INTEGER frequency = {};
	if (frequency.QuadPart == 0) QueryPerformanceFrequency(&frequency);
	LARGE_INTEGER counter;
	QueryPerformanceCounter(&counter);
	return (counter.QuadPart / frequency.QuadPart) * 10000000 +
		(counter.QuadPart % frequency.QuadPart) * 10000000 / frequency.QuadPart;
}

// Prints the attributes of a sample (-v, first sample): which metadata survives the encoder
static void PrintSampleAttributes(IMFSample *sample)
{
	UINT32 count = 0;
	sample->GetCount(&count);
	printf("  first sample attributes (%u):\n", count);
	for (UINT32 i = 0; i < count; i++)
	{
		GUID key;
		PROPVARIANT value;
		PropVariantInit(&value);
		if (FAILED(sample->GetItemByIndex(i, &key, &value))) continue;
		printf("    {%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X} ", (unsigned long)key.Data1, key.Data2, key.Data3,
			key.Data4[0], key.Data4[1], key.Data4[2], key.Data4[3], key.Data4[4], key.Data4[5], key.Data4[6], key.Data4[7]);
		switch (value.vt)
		{
		case VT_UI4: printf("UINT32 %lu\n", (unsigned long)value.ulVal); break;
		case VT_UI8: printf("UINT64 %llu\n", (unsigned long long)value.uhVal.QuadPart); break;
		case VT_R8: printf("double %f\n", value.dblVal); break;
		default: printf("type %u\n", (unsigned)value.vt); break;
		}
		PropVariantClear(&value);
	}
}
static H264SinkFormat sinkFormat = {};

// Requests outstanding at the start: lets the encoder run ahead of the network a little
#define INITIAL_SAMPLE_REQUESTS 3

static const BYTE startCode[4] = { 0, 0, 0, 1 };

static BOOL HasStartCode(const BYTE *p, DWORD size)
{
	return (size >= 4 && p[0] == 0 && p[1] == 0 && p[2] == 0 && p[3] == 1) ||
		(size >= 3 && p[0] == 0 && p[1] == 0 && p[2] == 1);
}

// Finds the NAL unit types of an Annex-B buffer: returns TRUE if it contains an SPS (type 7)
static BOOL AnnexBHasSps(const BYTE *p, DWORD size)
{
	for (DWORD i = 0; i + 3 < size; i++)
	{
		if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1)
		{
			if ((p[i + 3] & 0x1F) == 7) return TRUE;
			i += 2;
		}
	}
	return FALSE;
}

// avcC (AVCDecoderConfigurationRecord) -> Annex-B SPS/PPS. Returns the size written (0 if invalid).
static DWORD AvcCToAnnexB(const BYTE *p, DWORD size, BYTE *out, DWORD outSize)
{
	if (size < 7 || p[0] != 1) return 0;
	DWORD pos = 5, written = 0;
	for (int set = 0; set < 2; set++)
	{
		if (pos >= size) return 0;
		int count = set == 0 ? (p[pos] & 0x1F) : p[pos];
		pos++;
		for (int i = 0; i < count; i++)
		{
			if (pos + 2 > size) return 0;
			DWORD len = ((DWORD)p[pos] << 8) | p[pos + 1];
			pos += 2;
			if (pos + len > size || written + 4 + len > outSize) return 0;
			memcpy(out + written, startCode, 4);
			memcpy(out + written + 4, p + pos, len);
			written += 4 + len;
			pos += len;
		}
	}
	return written;
}

static void PrintGuid(const char *what, REFIID iid)
{
	if (!verbose) return;
	printf("  %s {%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}\n", what, iid.Data1, iid.Data2, iid.Data3,
		iid.Data4[0], iid.Data4[1], iid.Data4[2], iid.Data4[3], iid.Data4[4], iid.Data4[5], iid.Data4[6], iid.Data4[7]);
}

static void PrintMediaType(const char *what, IMFMediaType *type)
{
	if (!verbose) return;
	if (type == nullptr)
	{
		printf("  %s: (none)\n", what);
		return;
	}
	GUID major = GUID_NULL, subtype = GUID_NULL;
	type->GetGUID(MF_MT_MAJOR_TYPE, &major);
	type->GetGUID(MF_MT_SUBTYPE, &subtype);
	UINT32 width = 0, height = 0, num = 0, den = 0, bitrate = 0;
	MFGetAttributeSize(type, MF_MT_FRAME_SIZE, &width, &height);
	MFGetAttributeRatio(type, MF_MT_FRAME_RATE, &num, &den);
	type->GetUINT32(MF_MT_AVG_BITRATE, &bitrate);
	UINT32 headerSize = 0;
	type->GetBlobSize(MF_MT_MPEG_SEQUENCE_HEADER, &headerSize);
	printf("  %s: %s subtype %08lX-%04X, %ux%u, %u/%u fps, %u bps, sequence header %u bytes\n", what,
		major == MFMediaType_Video ? "video" : major == MFMediaType_Audio ? "audio" : "other",
		subtype.Data1, subtype.Data2, width, height, num, den, bitrate, headerSize);
}

// ---------------------------------------------------------------------------------------------------
// Stream sink

class H264StreamSink : public IMFStreamSink, public IMFMediaTypeHandler
{
	volatile ULONG refCount = 1;
	CRITICAL_SECTION lock;
	DWORD id;
	IMFMediaSink *parent; // weak: the media sink owns the stream sinks
	H264Writer writer;
	ComPtr<IMFMediaEventQueue> eventQueue;
	ComPtr<IMFMediaType> currentType;
	BYTE parameterSets[1024]; // SPS/PPS in Annex-B
	DWORD parameterSetsSize = 0;
	BOOL avcc = FALSE;         // samples length-prefixed instead of Annex-B
	BOOL formatChecked = FALSE;
	BOOL gotKeyFrame = FALSE;
	BOOL shutdown = FALSE;
	BYTE *convertBuffer = nullptr;
	DWORD convertBufferSize = 0;
	BOOL latencyChecked = FALSE;

	~H264StreamSink()
	{
		free(convertBuffer);
		DeleteCriticalSection(&lock);
	}

	// Reads the SPS/PPS of the current type
	void ReadParameterSets()
	{
		parameterSetsSize = 0;
		if (!currentType) return;
		BYTE header[1024];
		UINT32 headerSize = 0;
		if (FAILED(currentType->GetBlob(MF_MT_MPEG_SEQUENCE_HEADER, header, sizeof(header), &headerSize)) || headerSize == 0)
		{
			if (verbose) printf("  no MF_MT_MPEG_SEQUENCE_HEADER: the SPS/PPS must be in the samples\n");
			return;
		}
		if (HasStartCode(header, headerSize))
		{
			memcpy(parameterSets, header, headerSize);
			parameterSetsSize = headerSize;
		}
		else
		{
			parameterSetsSize = AvcCToAnnexB(header, headerSize, parameterSets, sizeof(parameterSets));
			if (verbose) printf("  sequence header is avcC (%u bytes -> %u bytes Annex-B)\n", headerSize, parameterSetsSize);
		}
	}

	HRESULT CheckShutdown() const { return shutdown ? MF_E_SHUTDOWN : S_OK; }

	// Builds the access unit in Annex-B: the SPS/PPS first when asked, then the sample (converted when it's
	// length-prefixed, 4 bytes big endian). Returns its size in convertBuffer (0 on error).
	DWORD BuildAccessUnit(const BYTE *data, DWORD size, BOOL withParameterSets)
	{
		DWORD needed = size + parameterSetsSize + 64;
		if (convertBufferSize < needed)
		{
			free(convertBuffer);
			convertBufferSize = needed + 65536;
			convertBuffer = (BYTE *)malloc(convertBufferSize);
			if (convertBuffer == nullptr) { convertBufferSize = 0; return 0; }
		}
		DWORD out = 0;
		if (withParameterSets)
		{
			memcpy(convertBuffer, parameterSets, parameterSetsSize);
			out = parameterSetsSize;
		}
		if (!avcc)
		{
			memcpy(convertBuffer + out, data, size);
			return out + size;
		}
		DWORD in = 0;
		while (in + 4 <= size)
		{
			DWORD len = ((DWORD)data[in] << 24) | ((DWORD)data[in + 1] << 16) | ((DWORD)data[in + 2] << 8) | data[in + 3];
			in += 4;
			if (len > size - in || out + 4 + len > convertBufferSize) break;
			memcpy(convertBuffer + out, startCode, 4);
			memcpy(convertBuffer + out + 4, data + in, len);
			out += 4 + len;
			in += len;
		}
		return out;
	}

public:
	H264StreamSink(DWORD streamId, IMFMediaSink *parentSink, H264Writer w) : id(streamId), parent(parentSink), writer(w)
	{
		InitializeCriticalSectionEx(&lock, 0, 0);
	}

	HRESULT Initialize(IMFMediaType *type)
	{
		HRESULT hr = MFCreateEventQueue(&eventQueue);
		if (FAILED(hr))
		{
			printf("MFCreateEventQueue failed 0x%08lX\n", (unsigned long)hr);
			return hr;
		}
		if (type) return SetCurrentMediaType(type);
		return S_OK;
	}

	// Clock state, called by the media sink
	HRESULT Start()
	{
		EnterCriticalSection(&lock);
		HRESULT hr = CheckShutdown();
		if (SUCCEEDED(hr)) hr = eventQueue->QueueEventParamVar(MEStreamSinkStarted, GUID_NULL, S_OK, nullptr);
		for (int i = 0; SUCCEEDED(hr) && i < INITIAL_SAMPLE_REQUESTS; i++)
		{
			hr = eventQueue->QueueEventParamVar(MEStreamSinkRequestSample, GUID_NULL, S_OK, nullptr);
		}
		LeaveCriticalSection(&lock);
		if (verbose) printf("  stream sink %lu started 0x%08lX\n", id, (unsigned long)hr);
		return hr;
	}

	HRESULT Stop()
	{
		EnterCriticalSection(&lock);
		HRESULT hr = CheckShutdown();
		if (SUCCEEDED(hr)) hr = eventQueue->QueueEventParamVar(MEStreamSinkStopped, GUID_NULL, S_OK, nullptr);
		LeaveCriticalSection(&lock);
		if (verbose) printf("  stream sink %lu stopped\n", id);
		return hr;
	}

	HRESULT Pause()
	{
		EnterCriticalSection(&lock);
		HRESULT hr = CheckShutdown();
		if (SUCCEEDED(hr)) hr = eventQueue->QueueEventParamVar(MEStreamSinkPaused, GUID_NULL, S_OK, nullptr);
		LeaveCriticalSection(&lock);
		return hr;
	}

	void Shutdown()
	{
		EnterCriticalSection(&lock);
		if (!shutdown)
		{
			shutdown = TRUE;
			if (eventQueue) eventQueue->Shutdown();
			currentType.Reset();
		}
		LeaveCriticalSection(&lock);
	}

	DWORD Id() const { return id; }

	// IUnknown
	STDMETHODIMP QueryInterface(REFIID riid, void **ppv) override
	{
		if (ppv == nullptr) return E_POINTER;
		if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFStreamSink) || riid == __uuidof(IMFMediaEventGenerator))
		{
			*ppv = static_cast<IMFStreamSink *>(this);
		}
		else if (riid == __uuidof(IMFMediaTypeHandler))
		{
			*ppv = static_cast<IMFMediaTypeHandler *>(this);
		}
		else
		{
			PrintGuid("stream QueryInterface: no", riid);
			*ppv = nullptr;
			return E_NOINTERFACE;
		}
		AddRef();
		return S_OK;
	}
	STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&refCount); }
	STDMETHODIMP_(ULONG) Release() override
	{
		ULONG count = InterlockedDecrement(&refCount);
		if (count == 0) delete this;
		return count;
	}

	// IMFMediaEventGenerator
	STDMETHODIMP GetEvent(DWORD flags, IMFMediaEvent **event) override
	{
		// Not under the lock: GetEvent can block
		ComPtr<IMFMediaEventQueue> queue;
		EnterCriticalSection(&lock);
		HRESULT hr = CheckShutdown();
		if (SUCCEEDED(hr)) queue = eventQueue;
		LeaveCriticalSection(&lock);
		if (FAILED(hr)) return hr;
		return queue->GetEvent(flags, event);
	}
	STDMETHODIMP BeginGetEvent(IMFAsyncCallback *callback, IUnknown *state) override
	{
		EnterCriticalSection(&lock);
		HRESULT hr = CheckShutdown();
		if (SUCCEEDED(hr)) hr = eventQueue->BeginGetEvent(callback, state);
		LeaveCriticalSection(&lock);
		return hr;
	}
	STDMETHODIMP EndGetEvent(IMFAsyncResult *result, IMFMediaEvent **event) override
	{
		EnterCriticalSection(&lock);
		HRESULT hr = CheckShutdown();
		if (SUCCEEDED(hr)) hr = eventQueue->EndGetEvent(result, event);
		LeaveCriticalSection(&lock);
		return hr;
	}
	STDMETHODIMP QueueEvent(MediaEventType type, REFGUID extendedType, HRESULT status, const PROPVARIANT *value) override
	{
		EnterCriticalSection(&lock);
		HRESULT hr = CheckShutdown();
		if (SUCCEEDED(hr)) hr = eventQueue->QueueEventParamVar(type, extendedType, status, value);
		LeaveCriticalSection(&lock);
		return hr;
	}

	// IMFStreamSink
	STDMETHODIMP GetMediaSink(IMFMediaSink **mediaSink) override
	{
		if (mediaSink == nullptr) return E_POINTER;
		HRESULT hr = CheckShutdown();
		if (FAILED(hr)) return hr;
		*mediaSink = parent;
		parent->AddRef();
		return S_OK;
	}
	STDMETHODIMP GetIdentifier(DWORD *identifier) override
	{
		if (identifier == nullptr) return E_POINTER;
		*identifier = id;
		return CheckShutdown();
	}
	STDMETHODIMP GetMediaTypeHandler(IMFMediaTypeHandler **handler) override
	{
		if (handler == nullptr) return E_POINTER;
		HRESULT hr = CheckShutdown();
		if (FAILED(hr)) return hr;
		*handler = static_cast<IMFMediaTypeHandler *>(this);
		AddRef();
		return S_OK;
	}

	STDMETHODIMP ProcessSample(IMFSample *sample) override
	{
		if (sample == nullptr) return E_POINTER;

		// Latency: the input of this frame in the encoder (noted by the encoder hook) -> encoded sample in the sink
		LONGLONG arrivalTime = H264SinkQpcNow();
		LONGLONG sampleTime = 0, nearest = -1;
		EncoderInput input = {};
		BOOL haveSampleTime = SUCCEEDED(sample->GetSampleTime(&sampleTime));
		BOOL measured = haveSampleTime && FindEncoderInput(sampleTime, &input, &nearest);

		EnterCriticalSection(&lock);
		HRESULT hr = CheckShutdown();
		if (FAILED(hr))
		{
			LeaveCriticalSection(&lock);
			return hr;
		}

		ComPtr<IMFMediaBuffer> buffer;
		hr = sample->ConvertToContiguousBuffer(&buffer);
		BYTE *data = nullptr;
		DWORD size = 0;
		if (SUCCEEDED(hr)) hr = buffer->Lock(&data, nullptr, &size);
		if (SUCCEEDED(hr))
		{
			UINT32 cleanPoint = 0;
			sample->GetUINT32(MFSampleExtension_CleanPoint, &cleanPoint);

			if (!formatChecked && size >= 4)
			{
				formatChecked = TRUE;
				avcc = !HasStartCode(data, size);
				if (verbose)
				{
					printf("  first sample: %lu bytes, %s, %s\n", size, cleanPoint ? "keyframe" : "not a keyframe",
						avcc ? "length-prefixed (converted to Annex-B)" : "Annex-B");
					PrintSampleAttributes(sample);
				}
			}

			if (!gotKeyFrame && !cleanPoint)
			{
				// A decoder can't start before a keyframe
				InterlockedIncrement(&h264SinkStats.droppedBeforeKeyFrame);
			}
			else
			{
				gotKeyFrame = TRUE;
				// SPS/PPS before each keyframe, unless the encoder already put them in the sample
				BOOL withParameterSets = FALSE;
				if (cleanPoint)
				{
					InterlockedIncrement(&h264SinkStats.keyFrames);
					withParameterSets = parameterSetsSize != 0 && (avcc || !AnnexBHasSps(data, size));
				}
				// Sample time (100 ns), or computed from the frame rate when the sample has none
				LONGLONG time = 0;
				if (FAILED(sample->GetSampleTime(&time)))
				{
					time = (LONGLONG)h264SinkStats.frames * 10000000 * sinkFormat.fpsDen / sinkFormat.fpsNum;
				}
				DWORD auSize = BuildAccessUnit(data, size, withParameterSets);
				if (auSize != 0) writer(convertBuffer, auSize, time, cleanPoint != 0);
				InterlockedIncrement(&h264SinkStats.frames);
			}
			buffer->Unlock();
		}
		else
		{
			printf("\nCannot read a sample 0x%08lX\n", (unsigned long)hr);
		}

		// Ask for the next one
		HRESULT requestHr = eventQueue->QueueEventParamVar(MEStreamSinkRequestSample, GUID_NULL, S_OK, nullptr);
		BOOL firstCheck = !latencyChecked;
		latencyChecked = TRUE;
		LeaveCriticalSection(&lock);

		if (measured)
		{
			// camera: capture -> encoder input, when the camera source set the capture time
			LONGLONG camera = input.captureTime != 0 ? input.inputTime - input.captureTime : -1;
			AddLatency(arrivalTime - input.inputTime, H264SinkQpcNow() - input.inputTime, camera);
			if (firstCheck && verbose)
			{
				printf("  latency: first sample found at the encoder input (sample time %lld ms): encoder %lld ms, %s",
					sampleTime / 10000, (arrivalTime - input.inputTime) / 10000,
					camera >= 0 ? "camera " : "no capture time at the encoder input\n");
				if (camera >= 0) printf("%lld ms\n", camera / 10000);
			}
		}
		else if (firstCheck)
		{
			if (!haveSampleTime) printf("  latency not measured: encoded sample without sample time\n");
			else if (nearest < 0) printf("  latency not measured: the encoder hook saw no input sample\n");
			else printf("  latency not measured: no encoder input with the sample time %lld ms (nearest %lld ms away)\n",
				sampleTime / 10000, nearest / 10000);
		}
		return SUCCEEDED(hr) ? requestHr : hr;
	}

	STDMETHODIMP PlaceMarker(MFSTREAMSINK_MARKER_TYPE markerType, const PROPVARIANT *markerValue,
		const PROPVARIANT *contextValue) override
	{
		// No samples are kept: the marker is reached at once
		EnterCriticalSection(&lock);
		HRESULT hr = CheckShutdown();
		if (SUCCEEDED(hr)) hr = eventQueue->QueueEventParamVar(MEStreamSinkMarker, GUID_NULL, S_OK, contextValue);
		LeaveCriticalSection(&lock);
		if (verbose) printf("  stream sink %lu marker %d\n", id, (int)markerType);
		return hr;
	}

	STDMETHODIMP Flush() override
	{
		return CheckShutdown();
	}

	// IMFMediaTypeHandler
	STDMETHODIMP IsMediaTypeSupported(IMFMediaType *type, IMFMediaType **closest) override
	{
		if (closest) *closest = nullptr;
		if (type == nullptr) return E_POINTER;
		HRESULT hr = CheckShutdown();
		if (FAILED(hr)) return hr;
		GUID major = GUID_NULL, subtype = GUID_NULL;
		type->GetGUID(MF_MT_MAJOR_TYPE, &major);
		type->GetGUID(MF_MT_SUBTYPE, &subtype);
		BOOL supported = major == MFMediaType_Video && subtype == MFVideoFormat_H264;
		if (!supported) PrintMediaType("rejected media type", type);
		return supported ? S_OK : MF_E_INVALIDMEDIATYPE;
	}
	STDMETHODIMP GetMediaTypeCount(DWORD *count) override
	{
		if (count == nullptr) return E_POINTER;
		if (verbose) printf("  stream GetMediaTypeCount\n");
		// One type: the current one, or a generic H.264 video type before it is set
		*count = 1;
		return CheckShutdown();
	}
	STDMETHODIMP GetMediaTypeByIndex(DWORD index, IMFMediaType **type) override
	{
		if (type == nullptr) return E_POINTER;
		*type = nullptr;
		if (verbose) printf("  stream GetMediaTypeByIndex(%lu)\n", index);
		HRESULT hr = CheckShutdown();
		if (FAILED(hr)) return hr;
		if (index != 0) return MF_E_NO_MORE_TYPES;
		EnterCriticalSection(&lock);
		if (currentType)
		{
			*type = currentType.Get();
			(*type)->AddRef();
		}
		else
		{
			ComPtr<IMFMediaType> generic;
			hr = MFCreateMediaType(&generic);
			if (SUCCEEDED(hr)) hr = generic->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
			if (SUCCEEDED(hr)) hr = generic->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
			if (SUCCEEDED(hr)) hr = MFSetAttributeSize(generic.Get(), MF_MT_FRAME_SIZE, sinkFormat.width, sinkFormat.height);
			if (SUCCEEDED(hr)) hr = MFSetAttributeRatio(generic.Get(), MF_MT_FRAME_RATE, sinkFormat.fpsNum, sinkFormat.fpsDen);
			if (SUCCEEDED(hr)) hr = MFSetAttributeRatio(generic.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
			if (SUCCEEDED(hr)) hr = generic->SetUINT32(MF_MT_AVG_BITRATE, sinkFormat.bitrate);
			if (SUCCEEDED(hr)) hr = generic->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
			if (SUCCEEDED(hr)) *type = generic.Detach();
		}
		LeaveCriticalSection(&lock);
		return hr;
	}
	STDMETHODIMP SetCurrentMediaType(IMFMediaType *type) override
	{
		HRESULT hr = IsMediaTypeSupported(type, nullptr);
		if (FAILED(hr)) return hr;
		EnterCriticalSection(&lock);
		currentType = type;
		ReadParameterSets();
		LeaveCriticalSection(&lock);
		PrintMediaType("stream type", type);
		return S_OK;
	}
	STDMETHODIMP GetCurrentMediaType(IMFMediaType **type) override
	{
		if (verbose) printf("  stream GetCurrentMediaType%s\n", currentType ? "" : " (not set)");
		if (type == nullptr) return E_POINTER;
		*type = nullptr;
		HRESULT hr = CheckShutdown();
		if (FAILED(hr)) return hr;
		EnterCriticalSection(&lock);
		if (currentType)
		{
			*type = currentType.Get();
			(*type)->AddRef();
		}
		else
		{
			hr = MF_E_NOT_INITIALIZED;
		}
		LeaveCriticalSection(&lock);
		return hr;
	}
	STDMETHODIMP GetMajorType(GUID *majorType) override
	{
		if (majorType == nullptr) return E_POINTER;
		*majorType = MFMediaType_Video;
		return CheckShutdown();
	}
};

// ---------------------------------------------------------------------------------------------------
// Media sink, and the IMediaExtension given to MediaCapture

#define MAX_STREAMS 4

class H264MediaSink : public WM::IMediaExtension, public IMFMediaSink, public IMFClockStateSink
{
	volatile ULONG refCount = 1;
	CRITICAL_SECTION lock;
	H264Writer writer;
	H264StreamSink *streams[MAX_STREAMS] = {};
	DWORD streamCount = 0;
	ComPtr<IMFPresentationClock> clock;
	BOOL shutdown = FALSE;

	~H264MediaSink()
	{
		for (DWORD i = 0; i < streamCount; i++) streams[i]->Release();
		DeleteCriticalSection(&lock);
	}

	HRESULT CheckShutdown() const { return shutdown ? MF_E_SHUTDOWN : S_OK; }

	// Applies a clock state change to every stream sink
	template <typename F> HRESULT ForEachStream(F f)
	{
		EnterCriticalSection(&lock);
		HRESULT hr = CheckShutdown();
		for (DWORD i = 0; SUCCEEDED(hr) && i < streamCount; i++) hr = f(streams[i]);
		LeaveCriticalSection(&lock);
		return hr;
	}

public:
	explicit H264MediaSink(H264Writer w) : writer(w)
	{
		InitializeCriticalSectionEx(&lock, 0, 0);
	}

	// IUnknown
	STDMETHODIMP QueryInterface(REFIID riid, void **ppv) override
	{
		if (ppv == nullptr) return E_POINTER;
		if (riid == __uuidof(IUnknown) || riid == __uuidof(IInspectable) || riid == __uuidof(WM::IMediaExtension))
		{
			*ppv = static_cast<WM::IMediaExtension *>(this);
		}
		else if (riid == __uuidof(IMFMediaSink))
		{
			*ppv = static_cast<IMFMediaSink *>(this);
		}
		else if (riid == __uuidof(IMFClockStateSink))
		{
			*ppv = static_cast<IMFClockStateSink *>(this);
		}
		else
		{
			PrintGuid("sink QueryInterface: no", riid);
			*ppv = nullptr;
			return E_NOINTERFACE;
		}
		PrintGuid("sink QueryInterface: yes", riid);
		AddRef();
		return S_OK;
	}
	STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&refCount); }
	STDMETHODIMP_(ULONG) Release() override
	{
		ULONG count = InterlockedDecrement(&refCount);
		if (count == 0) delete this;
		return count;
	}

	// IInspectable
	STDMETHODIMP GetIids(ULONG *iidCount, IID **iids) override
	{
		*iidCount = 0;
		*iids = nullptr;
		return S_OK;
	}
	STDMETHODIMP GetRuntimeClassName(HSTRING *className) override
	{
		static const wchar_t name[] = L"Wp81VidCam.H264Sink";
		return WindowsCreateString(name, ARRAYSIZE(name) - 1, className);
	}
	STDMETHODIMP GetTrustLevel(TrustLevel *trustLevel) override
	{
		*trustLevel = BaseTrust;
		return S_OK;
	}

	// IMediaExtension
	STDMETHODIMP SetProperties(WFC::IPropertySet *configuration) override
	{
		if (verbose) printf("  sink SetProperties\n");
		return S_OK;
	}

	// IMFMediaSink
	STDMETHODIMP GetCharacteristics(DWORD *characteristics) override
	{
		if (verbose) printf("  sink GetCharacteristics\n");
		if (characteristics == nullptr) return E_POINTER;
		*characteristics = MEDIASINK_RATELESS;
		return CheckShutdown();
	}

	STDMETHODIMP AddStreamSink(DWORD streamSinkIdentifier, IMFMediaType *mediaType, IMFStreamSink **streamSink) override
	{
		if (streamSink == nullptr) return E_POINTER;
		*streamSink = nullptr;
		if (verbose) printf("  sink AddStreamSink(%lu)\n", streamSinkIdentifier);
		EnterCriticalSection(&lock);
		HRESULT hr = CheckShutdown();
		for (DWORD i = 0; SUCCEEDED(hr) && i < streamCount; i++)
		{
			if (streams[i]->Id() == streamSinkIdentifier) hr = MF_E_STREAMSINK_EXISTS;
		}
		if (SUCCEEDED(hr) && streamCount == MAX_STREAMS) hr = MF_E_STREAMSINKS_FIXED;
		H264StreamSink *stream = nullptr;
		if (SUCCEEDED(hr))
		{
			stream = new H264StreamSink(streamSinkIdentifier, static_cast<IMFMediaSink *>(this), writer);
			hr = stream->Initialize(mediaType);
			if (FAILED(hr))
			{
				stream->Release();
				stream = nullptr;
			}
		}
		if (SUCCEEDED(hr))
		{
			streams[streamCount++] = stream; // the reference of new
			*streamSink = stream;
			stream->AddRef();
		}
		LeaveCriticalSection(&lock);
		if (FAILED(hr)) printf("AddStreamSink(%lu) failed 0x%08lX\n", streamSinkIdentifier, (unsigned long)hr);
		return hr;
	}

	STDMETHODIMP RemoveStreamSink(DWORD streamSinkIdentifier) override
	{
		if (verbose) printf("  sink RemoveStreamSink\n");
		EnterCriticalSection(&lock);
		HRESULT hr = CheckShutdown();
		if (SUCCEEDED(hr))
		{
			hr = MF_E_INVALIDSTREAMNUMBER;
			for (DWORD i = 0; i < streamCount; i++)
			{
				if (streams[i]->Id() != streamSinkIdentifier) continue;
				streams[i]->Shutdown();
				streams[i]->Release();
				for (DWORD j = i + 1; j < streamCount; j++) streams[j - 1] = streams[j];
				streamCount--;
				hr = S_OK;
				break;
			}
		}
		LeaveCriticalSection(&lock);
		return hr;
	}

	STDMETHODIMP GetStreamSinkCount(DWORD *count) override
	{
		if (verbose) printf("  sink GetStreamSinkCount\n");
		if (count == nullptr) return E_POINTER;
		EnterCriticalSection(&lock);
		*count = streamCount;
		HRESULT hr = CheckShutdown();
		LeaveCriticalSection(&lock);
		return hr;
	}

	STDMETHODIMP GetStreamSinkByIndex(DWORD index, IMFStreamSink **streamSink) override
	{
		if (verbose) printf("  sink GetStreamSinkByIndex\n");
		if (streamSink == nullptr) return E_POINTER;
		*streamSink = nullptr;
		EnterCriticalSection(&lock);
		HRESULT hr = CheckShutdown();
		if (SUCCEEDED(hr))
		{
			if (index < streamCount)
			{
				*streamSink = streams[index];
				streams[index]->AddRef();
			}
			else
			{
				hr = MF_E_INVALIDINDEX;
			}
		}
		LeaveCriticalSection(&lock);
		return hr;
	}

	STDMETHODIMP GetStreamSinkById(DWORD streamSinkIdentifier, IMFStreamSink **streamSink) override
	{
		if (verbose) printf("  sink GetStreamSinkById\n");
		if (streamSink == nullptr) return E_POINTER;
		*streamSink = nullptr;
		EnterCriticalSection(&lock);
		HRESULT hr = CheckShutdown();
		if (SUCCEEDED(hr))
		{
			hr = MF_E_INVALIDSTREAMNUMBER;
			for (DWORD i = 0; i < streamCount; i++)
			{
				if (streams[i]->Id() != streamSinkIdentifier) continue;
				*streamSink = streams[i];
				streams[i]->AddRef();
				hr = S_OK;
				break;
			}
		}
		LeaveCriticalSection(&lock);
		return hr;
	}

	STDMETHODIMP SetPresentationClock(IMFPresentationClock *presentationClock) override
	{
		EnterCriticalSection(&lock);
		HRESULT hr = CheckShutdown();
		if (SUCCEEDED(hr) && clock) clock->RemoveClockStateSink(static_cast<IMFClockStateSink *>(this));
		if (SUCCEEDED(hr) && presentationClock) hr = presentationClock->AddClockStateSink(static_cast<IMFClockStateSink *>(this));
		if (SUCCEEDED(hr)) clock = presentationClock;
		LeaveCriticalSection(&lock);
		if (verbose) printf("  sink SetPresentationClock 0x%08lX\n", (unsigned long)hr);
		return hr;
	}

	STDMETHODIMP GetPresentationClock(IMFPresentationClock **presentationClock) override
	{
		if (verbose) printf("  sink GetPresentationClock\n");
		if (presentationClock == nullptr) return E_POINTER;
		*presentationClock = nullptr;
		EnterCriticalSection(&lock);
		HRESULT hr = CheckShutdown();
		if (SUCCEEDED(hr))
		{
			if (clock)
			{
				*presentationClock = clock.Get();
				clock->AddRef();
			}
			else
			{
				hr = MF_E_NO_CLOCK;
			}
		}
		LeaveCriticalSection(&lock);
		return hr;
	}

	STDMETHODIMP Shutdown() override
	{
		EnterCriticalSection(&lock);
		if (!shutdown)
		{
			shutdown = TRUE;
			for (DWORD i = 0; i < streamCount; i++) streams[i]->Shutdown();
			if (clock)
			{
				clock->RemoveClockStateSink(static_cast<IMFClockStateSink *>(this));
				clock.Reset();
			}
			if (verbose) printf("  sink Shutdown\n");
		}
		LeaveCriticalSection(&lock);
		return S_OK;
	}

	// IMFClockStateSink
	STDMETHODIMP OnClockStart(MFTIME systemTime, LONGLONG clockStartOffset) override
	{
		return ForEachStream([](H264StreamSink *s) { return s->Start(); });
	}
	STDMETHODIMP OnClockStop(MFTIME systemTime) override
	{
		return ForEachStream([](H264StreamSink *s) { return s->Stop(); });
	}
	STDMETHODIMP OnClockPause(MFTIME systemTime) override
	{
		return ForEachStream([](H264StreamSink *s) { return s->Pause(); });
	}
	STDMETHODIMP OnClockRestart(MFTIME systemTime) override
	{
		return ForEachStream([](H264StreamSink *s) { return s->Start(); });
	}
	STDMETHODIMP OnClockSetRate(MFTIME systemTime, float rate) override
	{
		return S_OK;
	}
};

HRESULT CreateH264Sink(H264Writer writer, const H264SinkFormat &format, WM::IMediaExtension **sink)
{
	if (sink == nullptr) return E_POINTER;
	sinkFormat = format;
	if (sinkFormat.fpsDen == 0) { sinkFormat.fpsNum = 30; sinkFormat.fpsDen = 1; }
	memset((void *)&h264SinkStats, 0, sizeof(h264SinkStats));
	H264MediaSink *mediaSink = new H264MediaSink(writer); // refCount 1, owned by the caller
	// MediaCapture doesn't add the stream sink: it expects the sink to have it already (it calls
	// GetStreamSinkCount, and fails with MF_E_INVALIDREQUEST when there is none)
	ComPtr<IMFStreamSink> stream;
	HRESULT hr = mediaSink->AddStreamSink(0, nullptr, &stream);
	if (FAILED(hr))
	{
		mediaSink->Release();
		return hr;
	}
	*sink = mediaSink;
	return S_OK;
}
