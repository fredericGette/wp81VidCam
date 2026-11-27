// wp81vidcam: records a video with the back camera of a Lumia (Windows Phone 8.1) from a console
// application. The video is encoded in H.264 and saved in an MP4 file, or streamed over TCP as a raw
// H.264 elementary stream (Annex-B).
//
// The WinRT MediaCapture API is used without app identity, as in wp81camdump: the activation factories
// are obtained directly from the DLLs implementing the runtime classes (DllGetActivationFactory).
// File: MediaCapture::StartRecordToStreamAsync with an MP4 (H.264) profile, on a stream over the file.
// Network: MediaCapture::StartRecordToCustomSinkAsync with the same profile and a custom media sink
// (H264Sink.cpp), which receives the encoded samples and sends them to the client.

#include "stdafx.h"
#include "H264Sink.h"
#include "TcpServer.h"
#include "TsMuxer.h"

using Microsoft::WRL::ComPtr;
namespace WF = ABI::Windows::Foundation;
namespace WFC = ABI::Windows::Foundation::Collections;
namespace WSS = ABI::Windows::Storage::Streams;
namespace WM = ABI::Windows::Media;
namespace WMC = ABI::Windows::Media::Capture;
namespace WMD = ABI::Windows::Media::Devices;
namespace WMP = ABI::Windows::Media::MediaProperties;

#define WINDOWS_MEDIA_DLL "C:\\Windows\\System32\\Windows.Media.dll"
#define VIDEOSINK_RT_DLL "C:\\Windows\\System32\\VideoSink_RT.dll"
#define MFCAPTUREENGINE_DLL "C:\\Windows\\System32\\MFCaptureEngine.dll"
#define DEFAULT_OUTPUT "C:\\Data\\Users\\Public\\Documents\\vidcam.mp4"
#define DEFAULT_WIDTH 1280
#define DEFAULT_HEIGHT 720

// Timeout of the camera operations
static const DWORD asyncTimeoutMs = 30000;

static Win32Api win32Api;
BOOL verbose = FALSE;
volatile LONG stopRequested = 0;

// RAII HSTRING
class HStr {
public:
	HSTRING h = nullptr;
	HStr() {}
	explicit HStr(const wchar_t *s) { WindowsCreateString(s, (UINT32)wcslen(s), &h); }
	~HStr() { if (h) WindowsDeleteString(h); }
	const wchar_t *c_str() const { return h ? WindowsGetStringRawBuffer(h, nullptr) : L""; }
	HSTRING *operator&() { return &h; }
};

#define CHECK(hr, what) \
	if (FAILED(hr)) { printf("%s failed 0x%08lX\n", what, (unsigned long)(hr)); return hr; } \
	else if (verbose) { printf("%s OK\n", what); }

static void PrintUsage()
{
	printf("Records a video with the back camera, encoded in H.264, into an MP4 file or streamed over TCP.\n");
	printf("Usage: wp81vidcam [options] [output.mp4]\n");
	printf("  -h            Show this help\n");
	printf("  -v            Verbose: print each step and the formats\n");
	printf("  -l            List the video resolutions and frame rates (for -s and -r), and exit\n");
	printf("  -s <w>x<h>    Video resolution, e.g. 640x480 (default %ux%u if available, else the largest)\n", DEFAULT_WIDTH, DEFAULT_HEIGHT);
	printf("  -r <fps>      Frame rate, e.g. 15 (default: the highest of the resolution)\n");
	printf("  -q <quality>  Encoding profile: auto (default: the resolution of the camera), 1080p, 720p, wvga,\n");
	printf("                ntsc, pal, vga, qvga\n");
	printf("  -b <kbps>     H.264 bitrate in kbit/s (default: the one of the profile)\n");
	printf("  -t <seconds>  Duration (default: until Ctrl+C or Enter)\n");
	printf("  -P            Preview: also run a preview stream (to Windows.Phone.Media.Capture.MediaCapturePreviewSink)\n");
	printf("                during the recording. Not needed on the Lumia 520: the record stream drives the auto\n");
	printf("                exposure/focus/white balance by itself (default: no preview)\n");
	printf("  -a            Audible: play the camera sounds when the recording starts and stops (default: no sound)\n");
	printf("  -p <port>     Network: listen on this TCP port and stream to the first client (no file):\n");
	printf("                - MPEG-TS over HTTP to an HTTP client, e.g. VLC: http://<phone>:<port>/\n");
	printf("                - raw H.264 to a client sending nothing, e.g.\n");
	printf("                  ffplay -fflags nobuffer -flags low_delay -framerate 30 -f h264 tcp://<phone>:<port>\n");
	printf("Default output: %s\n", DEFAULT_OUTPUT);
}

// Gets an activation factory directly from the DLL implementing the runtime class.
static HRESULT GetFactory(const char *dllPath, const wchar_t *className, REFIID iid, void **ppv)
{
	*ppv = nullptr;
	HMODULE hModule = win32Api.LoadLibraryA(dllPath);
	if (hModule == NULL)
	{
		DWORD err = GetLastError();
		printf("LoadLibraryA(%s) failed 0x%08lX\n", dllPath, err);
		return HRESULT_FROM_WIN32(err);
	}

	typedef HRESULT(WINAPI *DllGetActivationFactoryFn)(HSTRING, IActivationFactory **);
	DllGetActivationFactoryFn fn = (DllGetActivationFactoryFn)GetProcAddress(hModule, "DllGetActivationFactory");
	if (fn == NULL)
	{
		DWORD err = GetLastError();
		printf("GetProcAddress(DllGetActivationFactory) in %s failed 0x%08lX\n", dllPath, err);
		return HRESULT_FROM_WIN32(err);
	}

	HStr name(className);
	ComPtr<IActivationFactory> factory;
	HRESULT hr = fn(name.h, &factory);
	if (FAILED(hr))
	{
		printf("DllGetActivationFactory(%ls) failed 0x%08lX\n", className, (unsigned long)hr);
		return hr;
	}
	hr = factory->QueryInterface(iid, ppv);
	if (FAILED(hr))
	{
		printf("QueryInterface on the factory of %ls failed 0x%08lX\n", className, (unsigned long)hr);
	}
	return hr;
}

// Creates an instance of a runtime class having a default constructor.
static HRESULT ActivateInstance(const char *dllPath, const wchar_t *className, REFIID iid, void **ppv)
{
	ComPtr<IActivationFactory> factory;
	HRESULT hr = GetFactory(dllPath, className, __uuidof(IActivationFactory), (void **)factory.GetAddressOf());
	if (FAILED(hr)) return hr;

	ComPtr<IInspectable> instance;
	hr = factory->ActivateInstance(&instance);
	if (FAILED(hr))
	{
		printf("ActivateInstance(%ls) failed 0x%08lX\n", className, (unsigned long)hr);
		return hr;
	}
	hr = instance->QueryInterface(iid, ppv);
	if (FAILED(hr))
	{
		printf("QueryInterface on %ls failed 0x%08lX\n", className, (unsigned long)hr);
	}
	return hr;
}

static HRESULT WaitAction(WF::IAsyncAction *action, const char *what)
{
	ComPtr<WF::IAsyncInfo> info;
	HRESULT hr = action->QueryInterface(__uuidof(WF::IAsyncInfo), (void **)info.GetAddressOf());
	if (FAILED(hr)) return hr;

	// AsyncStatus: 0 Started, 1 Completed, 2 Canceled, 3 Error
	DWORD elapsed = 0;
	for (;;)
	{
		AsyncStatus status;
		hr = info->get_Status(&status);
		if (FAILED(hr)) return hr;

		int s = (int)status;
		if (s == 1)
		{
			return action->GetResults();
		}
		if (s == 2)
		{
			printf("%s was canceled\n", what);
			return E_ABORT;
		}
		if (s == 3)
		{
			HRESULT errorCode = E_FAIL;
			info->get_ErrorCode(&errorCode);
			return errorCode;
		}
		if (elapsed >= asyncTimeoutMs)
		{
			printf("%s timed out after %lu ms\n", what, elapsed);
			info->Cancel();
			return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
		}
		Sleep(10);
		elapsed += 10;
	}
}

// ---------------------------------------------------------------------------------------------------
// Camera sounds
//
// The capture engine (MFCaptureEngine.dll) plays a sound when a recording starts (CoreMmRes.dll resource 0xC30,
// DoStartRecord) and stops (0xC31, DoStopRecord). MediaCaptureServer::_Initialize (WINDOWS.MEDIA.DLL) creates the
// engine and initializes it with an attribute store holding MF_CAPTURE_ENGINE_CAMERA_REGIONAL_SOUND_LEVEL. With a
// custom VideoSource it sets MF_CAPTURE_ENGINE_CUSTOM_CAMERA_SOUND = 1 instead: the application plays its own
// sounds, and the engine none (CCameraSoundPlayer flag bit 0 cleared). So IMFCaptureEngine::Initialize is hooked
// (vtable patch, shared by all the engine instances) to add MF_CAPTURE_ENGINE_CUSTOM_CAMERA_SOUND = 1.
// Same technique as the shutter sound of wp81camdump.

// {efce38d3-8914-4674-a7df-ae1b3d654b8a} (same value used by WINDOWS.MEDIA.DLL for both CLSIDs)
static const GUID CLSID_MFCaptureEngineClassFactory_ =
	{ 0xefce38d3, 0x8914, 0x4674, { 0xa7, 0xdf, 0xae, 0x1b, 0x3d, 0x65, 0x4b, 0x8a } };
static const GUID CLSID_MFCaptureEngine_ =
	{ 0xefce38d3, 0x8914, 0x4674, { 0xa7, 0xdf, 0xae, 0x1b, 0x3d, 0x65, 0x4b, 0x8a } };
// IMFCaptureEngineClassFactory {8f02d140-56fc-4302-a705-3a97c78be779}
static const GUID IID_IMFCaptureEngineClassFactory_ =
	{ 0x8f02d140, 0x56fc, 0x4302, { 0xa7, 0x05, 0x3a, 0x97, 0xc7, 0x8b, 0xe7, 0x79 } };
// IMFCaptureEngine {a6bba433-176b-48b2-b375-53aa03473207}
static const GUID IID_IMFCaptureEngine_ =
	{ 0xa6bba433, 0x176b, 0x48b2, { 0xb3, 0x75, 0x53, 0xaa, 0x03, 0x47, 0x32, 0x07 } };
// MF_CAPTURE_ENGINE_CUSTOM_CAMERA_SOUND {e7e745df-6d9b-4cc3-a3b6-7dded4f61272}
static const GUID MF_CAPTURE_ENGINE_CUSTOM_CAMERA_SOUND_ =
	{ 0xe7e745df, 0x6d9b, 0x4cc3, { 0xa3, 0xb6, 0x7d, 0xde, 0xd4, 0xf6, 0x12, 0x72 } };

// IMFCaptureEngineClassFactory (not in the Windows Phone 8.1 SDK)
MIDL_INTERFACE("8f02d140-56fc-4302-a705-3a97c78be779")
IMFCaptureEngineClassFactory_ : public IUnknown
{
public:
	virtual HRESULT STDMETHODCALLTYPE CreateInstance(REFCLSID clsid, REFIID riid, LPVOID *ppvObject) = 0;
};

// IMFCaptureEngine::Initialize(IMFCaptureEngineOnEventCallback *, IMFAttributes *, IUnknown *audioSource, IUnknown *videoSource)
// is the 4th entry of the vtable (after the IUnknown methods).
#define CAPTURE_ENGINE_INITIALIZE_INDEX 3
typedef HRESULT(STDMETHODCALLTYPE *CaptureEngineInitializeFn)(IUnknown *engine, IUnknown *eventCallback,
	IMFAttributes *attributes, IUnknown *audioSource, IUnknown *videoSource);
static CaptureEngineInitializeFn realCaptureEngineInitialize = nullptr;
static IUnknown *hookedEngine = nullptr; // Kept alive: pins the DLL holding the patched vtable

static HRESULT STDMETHODCALLTYPE HookCaptureEngineInitialize(IUnknown *engine, IUnknown *eventCallback,
	IMFAttributes *attributes, IUnknown *audioSource, IUnknown *videoSource)
{
	if (attributes != nullptr)
	{
		HRESULT hr = attributes->SetUINT32(MF_CAPTURE_ENGINE_CUSTOM_CAMERA_SOUND_, TRUE);
		if (FAILED(hr)) printf("Warning: cannot disable the camera sounds 0x%08lX\n", (unsigned long)hr);
		else if (verbose) printf("IMFCaptureEngine::Initialize: MF_CAPTURE_ENGINE_CUSTOM_CAMERA_SOUND set (no sounds)\n");
	}
	else
	{
		printf("Warning: IMFCaptureEngine::Initialize without attributes, the camera sounds stay enabled\n");
	}
	return realCaptureEngineInitialize(engine, eventCallback, attributes, audioSource, videoSource);
}

// Hooks IMFCaptureEngine::Initialize, before MediaCapture creates and initializes its engine.
static HRESULT MuteCameraSounds()
{
	// CoCreateInstance fails with REGDB_E_CLASSNOTREG (no app identity): the class object is obtained directly
	// from the DLL. It's the DLL registered for the CLSID, so the module (and the vtable patched below) is the
	// one used by WINDOWS.MEDIA.DLL.
	HMODULE hModule = win32Api.LoadLibraryA(MFCAPTUREENGINE_DLL);
	if (hModule == NULL)
	{
		DWORD err = GetLastError();
		printf("LoadLibraryA(%s) failed 0x%08lX\n", MFCAPTUREENGINE_DLL, err);
		return HRESULT_FROM_WIN32(err);
	}

	typedef HRESULT(STDAPICALLTYPE *DllGetClassObjectFn)(REFCLSID, REFIID, LPVOID *);
	DllGetClassObjectFn getClassObject = (DllGetClassObjectFn)GetProcAddress(hModule, "DllGetClassObject");
	if (getClassObject == NULL)
	{
		DWORD err = GetLastError();
		printf("GetProcAddress(DllGetClassObject) in %s failed 0x%08lX\n", MFCAPTUREENGINE_DLL, err);
		return HRESULT_FROM_WIN32(err);
	}

	ComPtr<IClassFactory> classFactory;
	HRESULT hr = getClassObject(CLSID_MFCaptureEngineClassFactory_, __uuidof(IClassFactory), (void **)classFactory.GetAddressOf());
	CHECK(hr, "DllGetClassObject(MFCaptureEngineClassFactory)");

	ComPtr<IMFCaptureEngineClassFactory_> factory;
	hr = classFactory->CreateInstance(nullptr, IID_IMFCaptureEngineClassFactory_, (void **)factory.GetAddressOf());
	CHECK(hr, "IClassFactory::CreateInstance(MFCaptureEngineClassFactory)");

	ComPtr<IUnknown> engine;
	hr = factory->CreateInstance(CLSID_MFCaptureEngine_, IID_IMFCaptureEngine_, (void **)engine.GetAddressOf());
	CHECK(hr, "IMFCaptureEngineClassFactory::CreateInstance");

	void **vtable = *(void ***)engine.Get();
	void **entry = &vtable[CAPTURE_ENGINE_INITIALIZE_INDEX];
	if (*entry != (void *)&HookCaptureEngineInitialize)
	{
		DWORD oldProtect;
		if (!VirtualProtect(entry, sizeof(void *), PAGE_READWRITE, &oldProtect))
		{
			DWORD err = GetLastError();
			printf("VirtualProtect(IMFCaptureEngine vtable) failed 0x%08lX\n", err);
			return HRESULT_FROM_WIN32(err);
		}
		realCaptureEngineInitialize = (CaptureEngineInitializeFn)*entry;
		*entry = (void *)&HookCaptureEngineInitialize;
		VirtualProtect(entry, sizeof(void *), oldProtect, &oldProtect);
	}
	if (verbose) printf("IMFCaptureEngine::Initialize hooked\n");

	hookedEngine = engine.Detach();
	return S_OK;
}

// ---------------------------------------------------------------------------------------------------
// H.264 encoder of the Lumia 520 (QcVidEncmftH2648930.dll, CQCVideoEncoderMft, hardware MFT)
//
// Latency: the encoder doesn't copy the capture time to its output samples. IMFTransform::ProcessInput is hooked
// to note when each frame enters the encoder (and its capture time, set by the camera source); the sink finds
// the frame again by its sample time.
// Same technique as the capture engine: an instance is created to reach the vtable (shared by all the
// instances, the module is the one loaded by the capture engine), and kept alive to pin the DLL.
// Note: the encoder has a low-latency mode (MF_LOW_LATENCY read from its attributes in OnBeginStreaming, given to
// the hardware), measured useless on the Lumia 520: 17 ms per frame with or without it (no B-frames, no lookahead).

#define QCVIDENC_DLL "C:\\Windows\\System32\\QcVidEncmftH2648930.dll"
// CQCVideoEncoderMft {7790ee16-08e3-426d-aada-f96774308ea1} (DllGetClassObject of the DLL)
static const GUID CLSID_QcVideoEncoderMft_ =
	{ 0x7790ee16, 0x08e3, 0x426d, { 0xaa, 0xda, 0xf9, 0x67, 0x74, 0x30, 0x8e, 0xa1 } };
// IMFTransform {bf94c121-5b05-4e6f-8000-ba598961414d}
static const GUID IID_IMFTransform_ =
	{ 0xbf94c121, 0x5b05, 0x4e6f, { 0x80, 0x00, 0xba, 0x59, 0x89, 0x61, 0x41, 0x4d } };
// MFSampleExtension_DeviceTimestamp {8f3e35e7-2dcd-4887-8622-2a58baa652b0}: capture time (QPC, 100 ns)
static const GUID MFSampleExtension_DeviceTimestamp_ =
	{ 0x8f3e35e7, 0x2dcd, 0x4887, { 0x86, 0x22, 0x2a, 0x58, 0xba, 0xa6, 0x52, 0xb0 } };

// IMFTransform::ProcessInput: vtable entry 24 (after the IUnknown methods: GetStreamLimits = 3)
#define MFT_PROCESS_INPUT_INDEX 24
typedef HRESULT(STDMETHODCALLTYPE *MftProcessInputFn)(IUnknown *mft, DWORD streamId, IMFSample *sample, DWORD flags);
static MftProcessInputFn realMftProcessInput = nullptr;
static IUnknown *hookedEncoder = nullptr; // Kept alive: pins the DLL holding the patched vtable

static HRESULT STDMETHODCALLTYPE HookMftProcessInput(IUnknown *mft, DWORD streamId, IMFSample *sample, DWORD flags)
{
	LONGLONG inputTime = H264SinkQpcNow();
	LONGLONG sampleTime = 0, captureTime = 0;
	BOOL haveTime = sample != nullptr && SUCCEEDED(sample->GetSampleTime(&sampleTime));
	if (haveTime && FAILED(sample->GetUINT64(MFSampleExtension_DeviceTimestamp_, (UINT64 *)&captureTime))) captureTime = 0;
	HRESULT hr = realMftProcessInput(mft, streamId, sample, flags);
	// Only the accepted samples (a refused one comes again later)
	if (haveTime && SUCCEEDED(hr)) H264SinkNoteEncoderInput(sampleTime, inputTime, captureTime);
	return hr;
}

// Hooks IMFTransform::ProcessInput of the encoder, before MediaCapture creates it.
static HRESULT HookEncoder()
{
	HMODULE hModule = win32Api.LoadLibraryA(QCVIDENC_DLL);
	if (hModule == NULL)
	{
		DWORD err = GetLastError();
		printf("LoadLibraryA(%s) failed 0x%08lX\n", QCVIDENC_DLL, err);
		return HRESULT_FROM_WIN32(err);
	}
	typedef HRESULT(STDAPICALLTYPE *DllGetClassObjectFn)(REFCLSID, REFIID, LPVOID *);
	DllGetClassObjectFn getClassObject = (DllGetClassObjectFn)GetProcAddress(hModule, "DllGetClassObject");
	if (getClassObject == NULL)
	{
		DWORD err = GetLastError();
		printf("GetProcAddress(DllGetClassObject) in %s failed 0x%08lX\n", QCVIDENC_DLL, err);
		return HRESULT_FROM_WIN32(err);
	}

	ComPtr<IClassFactory> classFactory;
	HRESULT hr = getClassObject(CLSID_QcVideoEncoderMft_, __uuidof(IClassFactory), (void **)classFactory.GetAddressOf());
	CHECK(hr, "DllGetClassObject(QcVideoEncoderMft)");
	ComPtr<IUnknown> encoder;
	hr = classFactory->CreateInstance(nullptr, IID_IMFTransform_, (void **)encoder.GetAddressOf());
	CHECK(hr, "IClassFactory::CreateInstance(QcVideoEncoderMft)");

	void **vtable = *(void ***)encoder.Get();
	void **entry = &vtable[MFT_PROCESS_INPUT_INDEX];
	if (*entry != (void *)&HookMftProcessInput)
	{
		DWORD oldProtect;
		if (!VirtualProtect(entry, sizeof(void *), PAGE_READWRITE, &oldProtect))
		{
			DWORD err = GetLastError();
			printf("VirtualProtect(encoder vtable) failed 0x%08lX\n", err);
			return HRESULT_FROM_WIN32(err);
		}
		realMftProcessInput = (MftProcessInputFn)*entry;
		*entry = (void *)&HookMftProcessInput;
		VirtualProtect(entry, sizeof(void *), oldProtect, &oldProtect);
	}
	if (verbose) printf("Encoder IMFTransform::ProcessInput hooked\n");

	hookedEncoder = encoder.Detach();
	return S_OK;
}

// ---------------------------------------------------------------------------------------------------
// Formats

struct VideoFormat
{
	UINT32 width, height, fpsNum, fpsDen;
	ComPtr<WMP::IMediaEncodingProperties> props;
	double Fps() const { return fpsDen ? (double)fpsNum / fpsDen : 0; }
};

static void GetVideoFormat(WMP::IMediaEncodingProperties *props, VideoFormat *format)
{
	format->width = format->height = format->fpsNum = format->fpsDen = 0;
	format->props = props;
	ComPtr<WMP::IVideoEncodingProperties> video;
	if (FAILED(props->QueryInterface(__uuidof(WMP::IVideoEncodingProperties), (void **)video.GetAddressOf()))) return;
	video->get_Width(&format->width);
	video->get_Height(&format->height);
	ComPtr<WMP::IMediaRatio> rate;
	if (SUCCEEDED(video->get_FrameRate(&rate)) && rate)
	{
		rate->get_Numerator(&format->fpsNum);
		rate->get_Denominator(&format->fpsDen);
	}
}

static BOOL SameAspectRatio(UINT32 w1, UINT32 h1, UINT32 w2, UINT32 h2)
{
	// Tolerance of 2%
	UINT64 a = (UINT64)w1 * h2;
	UINT64 b = (UINT64)w2 * h1;
	UINT64 diff = a > b ? a - b : b - a;
	return diff * 50 <= (a > b ? a : b);
}

// Reads the available formats of a stream (at most maxCount)
static HRESULT GetFormats(WMD::IMediaDeviceController *controller, WMC::MediaStreamType streamType,
	VideoFormat *formats, UINT32 maxCount, UINT32 *count)
{
	*count = 0;
	ComPtr<WFC::IVectorView<WMP::IMediaEncodingProperties *>> list;
	HRESULT hr = controller->GetAvailableMediaStreamProperties(streamType, &list);
	CHECK(hr, "GetAvailableMediaStreamProperties");
	unsigned int size = 0;
	hr = list->get_Size(&size);
	CHECK(hr, "IVectorView::get_Size");
	for (unsigned int i = 0; i < size && *count < maxCount; i++)
	{
		ComPtr<WMP::IMediaEncodingProperties> props;
		if (FAILED(list->GetAt(i, &props))) continue;
		GetVideoFormat(props.Get(), &formats[*count]);
		if (formats[*count].width == 0) continue;
		if (verbose)
		{
			HStr subtype;
			props->get_Subtype(&subtype);
			printf("  format %u: %ux%u %.2f fps %ls\n", i, formats[*count].width, formats[*count].height,
				formats[*count].Fps(), subtype.c_str());
		}
		(*count)++;
	}
	return S_OK;
}

#define MAX_FORMATS 128

// At file scope: a function-local static with a constructor needs the thread-safe init of a newer runtime
// Its media types must be released before the camera is closed and Media Foundation is shut down
// (released by the atexit destructor instead, they crash in MFPlat.dll)
static VideoFormat formatBuffer[MAX_FORMATS];

static void ReleaseFormats()
{
	for (int i = 0; i < MAX_FORMATS; i++) formatBuffer[i].props.Reset();
}

// -l: the video record resolutions and their frame rates
static void PrintVideoFormats(WMD::IMediaDeviceController *controller)
{
	VideoFormat *formats = formatBuffer;
	UINT32 count = 0;
	if (FAILED(GetFormats(controller, WMC::MediaStreamType_VideoRecord, formats, MAX_FORMATS, &count)) || count == 0)
	{
		printf("Cannot list the video resolutions\n");
		return;
	}
	printf("Video resolutions (-s <width>x<height>) and frame rates (-r <fps>):\n");
	BOOL printed[MAX_FORMATS] = {};
	for (UINT32 pass = 0; pass < count; pass++)
	{
		// Smallest resolution first
		int best = -1;
		for (UINT32 i = 0; i < count; i++)
		{
			if (printed[i]) continue;
			if (best < 0 || (UINT64)formats[i].width * formats[i].height < (UINT64)formats[best].width * formats[best].height) best = (int)i;
		}
		if (best < 0) break;
		printf("  %ux%u:", formats[best].width, formats[best].height);
		double seen[MAX_FORMATS];
		int seenCount = 0;
		for (UINT32 i = 0; i < count; i++)
		{
			if (formats[i].width != formats[best].width || formats[i].height != formats[best].height) continue;
			printed[i] = TRUE;
			double fps = formats[i].Fps();
			BOOL dup = FALSE;
			for (int j = 0; j < seenCount; j++) dup |= seen[j] == fps;
			if (dup) continue;
			seen[seenCount++] = fps;
			printf(" %.4g", fps);
		}
		printf(" fps\n");
	}
}

// Selects the video record format: the requested resolution (or 1280x720, or the largest), at the requested
// frame rate (or the highest one).
static HRESULT SelectRecordFormat(WMD::IMediaDeviceController *controller, UINT32 width, UINT32 height, double fps,
	VideoFormat *selected)
{
	VideoFormat *formats = formatBuffer;
	UINT32 count = 0;
	HRESULT hr = GetFormats(controller, WMC::MediaStreamType_VideoRecord, formats, MAX_FORMATS, &count);
	if (FAILED(hr)) return hr;
	if (count == 0)
	{
		printf("No video resolution available\n");
		return E_FAIL;
	}

	if (width == 0)
	{
		// Default: 1280x720 if available, else the largest
		UINT64 largest = 0;
		for (UINT32 i = 0; i < count; i++)
		{
			if (formats[i].width == DEFAULT_WIDTH && formats[i].height == DEFAULT_HEIGHT)
			{
				width = DEFAULT_WIDTH;
				height = DEFAULT_HEIGHT;
				break;
			}
			UINT64 pixels = (UINT64)formats[i].width * formats[i].height;
			if (pixels > largest)
			{
				largest = pixels;
				width = formats[i].width;
				height = formats[i].height;
			}
		}
	}

	int best = -1;
	for (UINT32 i = 0; i < count; i++)
	{
		if (formats[i].width != width || formats[i].height != height) continue;
		double f = formats[i].Fps();
		if (fps > 0)
		{
			// The closest frame rate
			double d = f > fps ? f - fps : fps - f;
			double bd = best < 0 ? 1e9 : (formats[best].Fps() > fps ? formats[best].Fps() - fps : fps - formats[best].Fps());
			if (d < bd) best = (int)i;
		}
		else if (best < 0 || f > formats[best].Fps())
		{
			best = (int)i;
		}
	}
	if (best < 0)
	{
		printf("No video resolution %ux%u (wp81vidcam -l lists them)\n", width, height);
		return E_FAIL;
	}
	if (fps > 0 && (formats[best].Fps() - fps > 0.5 || fps - formats[best].Fps() > 0.5))
	{
		printf("Warning: no %.4g fps at %ux%u, using %.4g fps\n", fps, width, height, formats[best].Fps());
	}

	*selected = formats[best];
	printf("Video: %ux%u %.4g fps\n", selected->width, selected->height, selected->Fps());

	ComPtr<WF::IAsyncAction> action;
	hr = controller->SetMediaStreamPropertiesAsync(WMC::MediaStreamType_VideoRecord, selected->props.Get(), &action);
	CHECK(hr, "SetMediaStreamPropertiesAsync(VideoRecord)");
	hr = WaitAction(action.Get(), "SetMediaStreamPropertiesAsync(VideoRecord)");
	CHECK(hr, "SetMediaStreamPropertiesAsync(VideoRecord) completion");
	return S_OK;
}

// ---------------------------------------------------------------------------------------------------
// Preview

// Starts a preview to the preview sink of VideoSink_RT.dll, so the camera streams and the 3A algorithms
// (exposure, focus, white balance) run without any UI. The preview uses the largest resolution with the
// aspect ratio of the video (the sensor keeps the field of view of the preview), unless the driver says
// that the preview and record streams are the same stream.
static HRESULT StartPreview(WMC::IMediaCapture *capture, WMD::IMediaDeviceController *controller, const VideoFormat &video)
{
	WMC::VideoDeviceCharacteristic characteristic = WMC::VideoDeviceCharacteristic_AllStreamsIndependent;
	ComPtr<WMC::IMediaCaptureSettings> captureSettings;
	if (SUCCEEDED(capture->get_MediaCaptureSettings(&captureSettings)))
	{
		captureSettings->get_VideoDeviceCharacteristic(&characteristic);
	}
	if (verbose) printf("  video device characteristic: %d\n", (int)characteristic);
	BOOL identical = characteristic == WMC::VideoDeviceCharacteristic_PreviewRecordStreamsIdentical ||
		characteristic == WMC::VideoDeviceCharacteristic_AllStreamsIdentical;

	HRESULT hr;
	if (!identical)
	{
		VideoFormat *formats = formatBuffer;
		UINT32 count = 0;
		hr = GetFormats(controller, WMC::MediaStreamType_VideoPreview, formats, MAX_FORMATS, &count);
		if (FAILED(hr)) return hr;
		int best = -1;
		for (UINT32 i = 0; i < count; i++)
		{
			if (!SameAspectRatio(formats[i].width, formats[i].height, video.width, video.height)) continue;
			// The largest one not larger than the video, at the highest frame rate
			if ((UINT64)formats[i].width * formats[i].height > (UINT64)video.width * video.height) continue;
			if (best < 0) { best = (int)i; continue; }
			UINT64 p = (UINT64)formats[i].width * formats[i].height, bp = (UINT64)formats[best].width * formats[best].height;
			if (p > bp || (p == bp && formats[i].Fps() > formats[best].Fps())) best = (int)i;
		}
		if (best < 0)
		{
			printf("Warning: no preview resolution with the aspect ratio of the video (%ux%u)\n", video.width, video.height);
		}
		else
		{
			if (verbose) printf("  preview: %ux%u %.4g fps\n", formats[best].width, formats[best].height, formats[best].Fps());
			ComPtr<WF::IAsyncAction> action;
			hr = controller->SetMediaStreamPropertiesAsync(WMC::MediaStreamType_VideoPreview, formats[best].props.Get(), &action);
			CHECK(hr, "SetMediaStreamPropertiesAsync(VideoPreview)");
			hr = WaitAction(action.Get(), "SetMediaStreamPropertiesAsync(VideoPreview)");
			CHECK(hr, "SetMediaStreamPropertiesAsync(VideoPreview) completion");
		}
	}

	ComPtr<WMP::IMediaEncodingProperties> previewProps;
	hr = controller->GetMediaStreamProperties(WMC::MediaStreamType_VideoPreview, &previewProps);
	CHECK(hr, "GetMediaStreamProperties(VideoPreview)");
	ComPtr<WMP::IVideoEncodingProperties> previewVideo;
	hr = previewProps.As(&previewVideo);
	CHECK(hr, "QueryInterface(IVideoEncodingProperties)");

	ComPtr<WMP::IMediaEncodingProfile> profile;
	hr = ActivateInstance(WINDOWS_MEDIA_DLL, L"Windows.Media.MediaProperties.MediaEncodingProfile",
		__uuidof(WMP::IMediaEncodingProfile), (void **)profile.GetAddressOf());
	CHECK(hr, "Activate MediaEncodingProfile");
	hr = profile->put_Video(previewVideo.Get());
	CHECK(hr, "MediaEncodingProfile::put_Video");

	ComPtr<WM::IMediaExtension> sink;
	hr = ActivateInstance(VIDEOSINK_RT_DLL, L"Windows.Phone.Media.Capture.MediaCapturePreviewSink",
		__uuidof(WM::IMediaExtension), (void **)sink.GetAddressOf());
	CHECK(hr, "Activate MediaCapturePreviewSink");

	ComPtr<WMC::IMediaCaptureVideoPreview> preview;
	hr = capture->QueryInterface(__uuidof(WMC::IMediaCaptureVideoPreview), (void **)preview.GetAddressOf());
	CHECK(hr, "QueryInterface(IMediaCaptureVideoPreview)");

	ComPtr<WF::IAsyncAction> action;
	hr = preview->StartPreviewToCustomSinkAsync(profile.Get(), sink.Get(), &action);
	CHECK(hr, "StartPreviewToCustomSinkAsync");
	hr = WaitAction(action.Get(), "StartPreviewToCustomSinkAsync");
	CHECK(hr, "StartPreviewToCustomSinkAsync completion");
	return S_OK;
}

static HRESULT StopPreview(WMC::IMediaCapture *capture)
{
	ComPtr<WMC::IMediaCaptureVideoPreview> preview;
	HRESULT hr = capture->QueryInterface(__uuidof(WMC::IMediaCaptureVideoPreview), (void **)preview.GetAddressOf());
	CHECK(hr, "QueryInterface(IMediaCaptureVideoPreview)");

	ComPtr<WF::IAsyncAction> action;
	hr = preview->StopPreviewAsync(&action);
	CHECK(hr, "StopPreviewAsync");
	hr = WaitAction(action.Get(), "StopPreviewAsync");
	CHECK(hr, "StopPreviewAsync completion");
	return S_OK;
}

// ---------------------------------------------------------------------------------------------------
// Encoding profile

// MP4 profile: H.264 video, no audio. With the "auto" quality the video properties are the ones of the
// selected camera format.
static HRESULT CreateProfile(WMP::VideoEncodingQuality quality, const VideoFormat &video, UINT32 bitrateKbps,
	WMP::IMediaEncodingProfile **result)
{
	ComPtr<WMP::IMediaEncodingProfileStatics> statics;
	HRESULT hr = GetFactory(WINDOWS_MEDIA_DLL, L"Windows.Media.MediaProperties.MediaEncodingProfile",
		__uuidof(WMP::IMediaEncodingProfileStatics), (void **)statics.GetAddressOf());
	CHECK(hr, "Get MediaEncodingProfile statics");

	// A profile created with VideoEncodingQuality_Auto ignores the bitrate when recording to a file (seen on the
	// Lumia 520: ~9.5 Mbit/s for 720p whatever the bitrate). So "auto" starts from a fixed quality, and gets the
	// size and frame rate of the camera format below.
	ComPtr<WMP::IMediaEncodingProfile> profile;
	hr = statics->CreateMp4(quality == WMP::VideoEncodingQuality_Auto ? WMP::VideoEncodingQuality_HD720p : quality, &profile);
	CHECK(hr, "MediaEncodingProfile::CreateMp4");

	// Video only
	hr = profile->put_Audio(nullptr);
	CHECK(hr, "MediaEncodingProfile::put_Audio(null)");

	ComPtr<WMP::IVideoEncodingProperties> props;
	hr = profile->get_Video(&props);
	CHECK(hr, "MediaEncodingProfile::get_Video");

	if (quality == WMP::VideoEncodingQuality_Auto)
	{
		props->put_Width(video.width);
		props->put_Height(video.height);
		ComPtr<WMP::IMediaRatio> rate;
		if (SUCCEEDED(props->get_FrameRate(&rate)) && rate && video.fpsDen != 0)
		{
			rate->put_Numerator(video.fpsNum);
			rate->put_Denominator(video.fpsDen);
		}
	}

	UINT32 bitrate = 0;
	props->get_Bitrate(&bitrate);
	if (bitrateKbps != 0)
	{
		bitrate = bitrateKbps * 1000;
	}
	else if (bitrate == 0 || quality == WMP::VideoEncodingQuality_Auto)
	{
		// About 0.1 bit per pixel: 720p30 -> 2.8 Mbit/s
		UINT32 fps = video.fpsDen ? (video.fpsNum + video.fpsDen / 2) / video.fpsDen : 30;
		bitrate = (UINT32)((UINT64)video.width * video.height * fps / 10);
	}
	hr = props->put_Bitrate(bitrate);
	CHECK(hr, "VideoEncodingProperties::put_Bitrate");

	UINT32 width = 0, height = 0, num = 0, den = 0;
	props->get_Width(&width);
	props->get_Height(&height);
	ComPtr<WMP::IMediaRatio> rate;
	if (SUCCEEDED(props->get_FrameRate(&rate)) && rate)
	{
		rate->get_Numerator(&num);
		rate->get_Denominator(&den);
	}
	HStr subtype;
	ComPtr<WMP::IMediaEncodingProperties> baseProps;
	if (SUCCEEDED(props.As(&baseProps))) baseProps->get_Subtype(&subtype);
	printf("Encoding: %ls %ux%u %.4g fps %u kbit/s\n", subtype.c_str(), width, height, den ? (double)num / den : 0.0, bitrate / 1000);

	*result = profile.Detach();
	return S_OK;
}

// ---------------------------------------------------------------------------------------------------
// Stop conditions

static BOOL WINAPI CtrlHandler(DWORD ctrlType)
{
	// First Ctrl+C: stop the recording cleanly (the MP4 is finalized). Second one: default handler (exit).
	if (InterlockedExchange(&stopRequested, 1) != 0) return FALSE;
	return TRUE;
}

// Stops when a line is typed (Enter). End of file (no console input) is ignored.
static DWORD WINAPI StdinThread(LPVOID)
{
	for (;;)
	{
		int c = fgetc(stdin);
		if (c == EOF) return 0;
		// 0x03: Ctrl+C passed as a character by a shell that doesn't translate it
		if (c == '\n' || c == '\r' || c == 'q' || c == 0x03)
		{
			InterlockedExchange(&stopRequested, 1);
			return 0;
		}
	}
}

// Waits until a stop is requested or the duration elapses, printing the progress once per second.
static void WaitForStop(DWORD durationMs, WSS::IRandomAccessStream *fileStream)
{
	DWORD start = GetTickCount();
	DWORD lastPrint = 0;
	for (;;)
	{
		DWORD elapsed = GetTickCount() - start;
		if (stopRequested) break;
		if (durationMs != 0 && elapsed >= durationMs) break;
		if (elapsed - lastPrint >= 1000 || lastPrint == 0)
		{
			lastPrint = elapsed ? elapsed : 1;
			if (fileStream)
			{
				UINT64 size = 0;
				fileStream->get_Size(&size);
				printf("\r  %lu s  %llu KB   ", elapsed / 1000, size / 1024);
			}
			else
			{
				// Kept under 80 columns: the line is rewritten with \r
				printf("\r  %lu s  %ld frames  %llu KB", elapsed / 1000, h264SinkStats.frames,
					TcpServer::BytesSent() / 1024);
				// Latency over the last second: capture -> encoder input (avg), encoder input -> encoded
				// (min/avg/max), encoder input -> sent (avg/max)
				H264SinkLatency latency;
				H264SinkTakeLatency(&latency);
				if (latency.cameraCount > 0) printf("  cam %lld", latency.cameraSum / latency.cameraCount / 10000);
				if (latency.count > 0)
				{
					printf("  enc %lld/%lld/%lld  sent %lld/%lld ms",
						latency.encodedMin / 10000, latency.encodedSum / latency.count / 10000, latency.encodedMax / 10000,
						latency.sentSum / latency.count / 10000, latency.sentMax / 10000);
				}
				printf("   ");
			}
		}
		Sleep(50);
	}
	printf("\n");
}

static HRESULT StopRecord(WMC::IMediaCapture *capture)
{
	printf("Stopping...\n");
	ComPtr<WF::IAsyncAction> action;
	HRESULT hr = capture->StopRecordAsync(&action);
	CHECK(hr, "StopRecordAsync");
	hr = WaitAction(action.Get(), "StopRecordAsync");
	CHECK(hr, "StopRecordAsync completion");
	return S_OK;
}

// ---------------------------------------------------------------------------------------------------
// Recording

static HRESULT RecordToFile(WMC::IMediaCapture *capture, WMP::IMediaEncodingProfile *profile, const wchar_t *outputPath,
	DWORD durationMs)
{
	// CreateRandomAccessStreamOnFile only opens an existing file, and doesn't truncate it:
	// create (or truncate) the file first.
	HANDLE hFile = CreateFile2(outputPath, GENERIC_WRITE, 0, CREATE_ALWAYS, NULL);
	if (hFile == INVALID_HANDLE_VALUE)
	{
		DWORD err = GetLastError();
		printf("CreateFile2(%ls) failed 0x%08lX\n", outputPath, err);
		return HRESULT_FROM_WIN32(err);
	}
	CloseHandle(hFile);

	// Resolved at runtime from SHCORE.DLL rather than through the api-ms-win-shcore-stream-winrt api set.
	HMODULE hShcore = win32Api.LoadLibraryA("C:\\Windows\\System32\\SHCORE.DLL");
	decltype(&::CreateRandomAccessStreamOnFile) pCreateRandomAccessStreamOnFile = hShcore == NULL ? nullptr :
		reinterpret_cast<decltype(&::CreateRandomAccessStreamOnFile)>(GetProcAddress(hShcore, "CreateRandomAccessStreamOnFile"));
	if (pCreateRandomAccessStreamOnFile == nullptr)
	{
		DWORD err = GetLastError();
		printf("Cannot find CreateRandomAccessStreamOnFile in SHCORE.DLL 0x%08lX\n", err);
		return HRESULT_FROM_WIN32(err);
	}

	// Read/write: the MP4 sink goes back to the start of the file to write the moov box at the end
	ComPtr<WSS::IRandomAccessStream> stream;
	HRESULT hr = pCreateRandomAccessStreamOnFile(outputPath, 1 /* FileAccessMode_ReadWrite */,
		__uuidof(WSS::IRandomAccessStream), (void **)stream.GetAddressOf());
	if (FAILED(hr))
	{
		printf("CreateRandomAccessStreamOnFile(%ls) failed 0x%08lX\n", outputPath, (unsigned long)hr);
		return hr;
	}
	if (verbose) printf("CreateRandomAccessStreamOnFile OK\n");

	ComPtr<WF::IAsyncAction> action;
	hr = capture->StartRecordToStreamAsync(profile, stream.Get(), &action);
	if (SUCCEEDED(hr)) hr = WaitAction(action.Get(), "StartRecordToStreamAsync");
	if (FAILED(hr))
	{
		printf("StartRecordToStreamAsync failed 0x%08lX\n", (unsigned long)hr);
	}
	else
	{
		printf("Recording to %ls (Enter or Ctrl+C to stop)\n", outputPath);
		WaitForStop(durationMs, stream.Get());
		hr = StopRecord(capture);
	}

	UINT64 size = 0;
	stream->get_Size(&size);
	ComPtr<WF::IClosable> closable;
	if (SUCCEEDED(stream.As(&closable))) closable->Close();
	if (SUCCEEDED(hr)) printf("Saved %ls (%llu KB)\n", outputPath, size / 1024);
	return hr;
}

// One access unit: in MPEG-TS for an HTTP client (timestamps: the player follows the clock of the phone),
// in Annex-B for a raw client, with its access unit delimiter (AUD) moved after it: a parser finds the end of
// a frame at the start of the next access unit, so the delimiter sent at once ends the frame without waiting
// 1/30 s for the next one. The stream stays the same (each AUD still precedes its frame).
static BOOL SendToClient(const BYTE *data, DWORD size, LONGLONG time100ns, BOOL keyFrame)
{
	if (!TcpServer::IsHttp())
	{
		// Leading AUD (00 00 00 01 09 xx, or 00 00 01 09 xx) of the encoder: removed
		DWORD skip = 0;
		if (size >= 6 && data[0] == 0 && data[1] == 0 && data[2] == 0 && data[3] == 1 && (data[4] & 0x1F) == 9) skip = 6;
		else if (size >= 5 && data[0] == 0 && data[1] == 0 && data[2] == 1 && (data[3] & 0x1F) == 9) skip = 5;
		// AUD of the next frame, primary_pic_type 7 (any slice type)
		static const BYTE aud[6] = { 0, 0, 0, 1, 0x09, 0xF0 };
		return TcpServer::Send(data + skip, size - skip) && TcpServer::Send(aud, sizeof(aud));
	}
	const BYTE *packets;
	DWORD packetsSize;
	TsMuxer::MuxFrame(data, size, time100ns, keyFrame, &packets, &packetsSize);
	return TcpServer::Send(packets, packetsSize);
}

static HRESULT RecordToNetwork(WMC::IMediaCapture *capture, WMP::IMediaEncodingProfile *profile, DWORD durationMs)
{
	// The encoding of the profile, offered by the sink as its media type
	H264SinkFormat format = {};
	ComPtr<WMP::IVideoEncodingProperties> props;
	HRESULT hr = profile->get_Video(&props);
	CHECK(hr, "MediaEncodingProfile::get_Video");
	props->get_Width(&format.width);
	props->get_Height(&format.height);
	props->get_Bitrate(&format.bitrate);
	ComPtr<WMP::IMediaRatio> rate;
	if (SUCCEEDED(props->get_FrameRate(&rate)) && rate)
	{
		rate->get_Numerator(&format.fpsNum);
		rate->get_Denominator(&format.fpsDen);
	}

	ComPtr<WM::IMediaExtension> sink;
	TsMuxer::Reset();
	hr = CreateH264Sink(SendToClient, format, sink.GetAddressOf());
	CHECK(hr, "Create H264Sink");

	ComPtr<WF::IAsyncAction> action;
	hr = capture->StartRecordToCustomSinkAsync(profile, sink.Get(), &action);
	if (SUCCEEDED(hr)) hr = WaitAction(action.Get(), "StartRecordToCustomSinkAsync");
	if (FAILED(hr))
	{
		printf("StartRecordToCustomSinkAsync failed 0x%08lX\n", (unsigned long)hr);
		return hr;
	}
	printf("Streaming (Enter or Ctrl+C to stop)\n");
	WaitForStop(durationMs, nullptr);
	hr = StopRecord(capture);
	printf("Sent %ld frames, %llu KB\n", h264SinkStats.frames, TcpServer::BytesSent() / 1024);
	if (h264SinkStats.droppedBeforeKeyFrame) printf("  (%ld frames skipped before the first keyframe)\n", h264SinkStats.droppedBeforeKeyFrame);
	return hr;
}

static HRESULT RecordVideo(const wchar_t *outputPath, USHORT port, BOOL usePreview, BOOL listFormats,
	UINT32 width, UINT32 height, double fps, WMP::VideoEncodingQuality quality, UINT32 bitrateKbps, DWORD durationMs)
{
	// MediaCapture, video only: no microphone
	ComPtr<WMC::IMediaCapture> capture;
	HRESULT hr = ActivateInstance(WINDOWS_MEDIA_DLL, RuntimeClass_Windows_Media_Capture_MediaCapture,
		__uuidof(WMC::IMediaCapture), (void **)capture.GetAddressOf());
	CHECK(hr, "Activate MediaCapture");

	ComPtr<WMC::IMediaCaptureInitializationSettings> settings;
	hr = ActivateInstance(WINDOWS_MEDIA_DLL, RuntimeClass_Windows_Media_Capture_MediaCaptureInitializationSettings,
		__uuidof(WMC::IMediaCaptureInitializationSettings), (void **)settings.GetAddressOf());
	CHECK(hr, "Activate MediaCaptureInitializationSettings");
	hr = settings->put_StreamingCaptureMode(WMC::StreamingCaptureMode_Video);
	CHECK(hr, "put_StreamingCaptureMode(Video)");

	// The camera resource is acquired here; the default video device is the back camera
	ComPtr<WF::IAsyncAction> action;
	hr = capture->InitializeWithSettingsAsync(settings.Get(), &action);
	CHECK(hr, "InitializeWithSettingsAsync");
	hr = WaitAction(action.Get(), "InitializeWithSettingsAsync");
	CHECK(hr, "InitializeWithSettingsAsync completion");

	if (verbose)
	{
		ComPtr<WMC::IMediaCaptureSettings> captureSettings;
		if (SUCCEEDED(capture->get_MediaCaptureSettings(&captureSettings)))
		{
			HStr deviceId;
			captureSettings->get_VideoDeviceId(&deviceId);
			printf("  video device: %ls\n", deviceId.c_str());
		}
	}

	ComPtr<WMD::IVideoDeviceController> videoController;
	ComPtr<WMD::IMediaDeviceController> controller;
	hr = capture->get_VideoDeviceController(&videoController);
	if (SUCCEEDED(hr)) hr = videoController.As(&controller);
	if (FAILED(hr)) printf("Cannot get the video device controller 0x%08lX\n", (unsigned long)hr);

	BOOL previewStarted = FALSE;
	if (SUCCEEDED(hr))
	{
		if (listFormats)
		{
			PrintVideoFormats(controller.Get());
		}
		else
		{
			VideoFormat video;
			hr = SelectRecordFormat(controller.Get(), width, height, fps, &video);
			if (SUCCEEDED(hr) && usePreview)
			{
				hr = StartPreview(capture.Get(), controller.Get(), video);
				previewStarted = SUCCEEDED(hr);
			}
			ComPtr<WMP::IMediaEncodingProfile> profile;
			if (SUCCEEDED(hr)) hr = CreateProfile(quality, video, bitrateKbps, &profile);
			if (SUCCEEDED(hr) && !stopRequested)
			{
				hr = port != 0 ? RecordToNetwork(capture.Get(), profile.Get(), durationMs)
					: RecordToFile(capture.Get(), profile.Get(), outputPath, durationMs);
			}
		}
	}

	ReleaseFormats();
	if (previewStarted) StopPreview(capture.Get());

	// Release the camera
	ComPtr<WF::IClosable> closable;
	if (SUCCEEDED(capture.As(&closable))) closable->Close();
	return hr;
}

// ---------------------------------------------------------------------------------------------------

// Prints the exceptions that usually kill the process (code, address, module + offset), to find a crash in IDA.
static LONG CALLBACK CrashReporter(EXCEPTION_POINTERS *info)
{
	DWORD code = info->ExceptionRecord->ExceptionCode;
	if (code == 0xE06D7363 /* C++ */ || code == 0x406D1388 /* thread name */ || code == 0x40010006 /* debug string */ ||
		code == 0x4001000A || code == 0x000006BA /* RPC */ || code == 0x80000003 /* breakpoint */ ||
		code == 0x40010005 /* Ctrl+C */ || code == 0x40010008 /* Ctrl+Break */)
	{
		return EXCEPTION_CONTINUE_SEARCH;
	}
	void *address = info->ExceptionRecord->ExceptionAddress;
	HMODULE module = NULL;
	char name[MAX_PATH] = "?";
	if (GetModuleHandleExW(4 /* FROM_ADDRESS */ | 2 /* UNCHANGED_REFCOUNT */, (LPCWSTR)address, &module))
	{
		GetModuleFileNameA(module, name, MAX_PATH);
	}
	printf("Exception 0x%08lX at %p (%s+0x%lX), thread %lu", code, address, name,
		(unsigned long)((BYTE *)address - (BYTE *)module), GetCurrentThreadId());
	if (code == EXCEPTION_ACCESS_VIOLATION && info->ExceptionRecord->NumberParameters >= 2)
	{
		printf(", %s %p", info->ExceptionRecord->ExceptionInformation[0] ? "writing" : "reading",
			(void *)info->ExceptionRecord->ExceptionInformation[1]);
	}
	printf("\n");
	// LR and the stack words that point into a module: probable callers
	DWORD_PTR candidates[1 + 96];
	int n = 0;
	candidates[n++] = info->ContextRecord->Lr;
	DWORD_PTR *sp = (DWORD_PTR *)info->ContextRecord->Sp;
	for (int i = 0; i < 96; i++) candidates[n++] = sp[i];
	int printed = 0;
	for (int i = 0; i < n && printed < 16; i++)
	{
		HMODULE m = NULL;
		if (!GetModuleHandleExW(4 | 2, (LPCWSTR)candidates[i], &m) || m == NULL) continue;
		char mn[MAX_PATH] = "?";
		GetModuleFileNameA(m, mn, MAX_PATH);
		const char *shortName = strrchr(mn, '\\');
		printf("  %s %p %s+0x%lX\n", i == 0 ? "LR" : "sp", (void *)candidates[i], shortName ? shortName + 1 : mn,
			(unsigned long)(candidates[i] - (DWORD_PTR)m));
		printed++;
	}
	return EXCEPTION_CONTINUE_SEARCH;
}

static BOOL ParseQuality(const char *text, WMP::VideoEncodingQuality *quality)
{
	static const struct { const char *name; WMP::VideoEncodingQuality quality; } names[] = {
		{ "auto", WMP::VideoEncodingQuality_Auto }, { "1080p", WMP::VideoEncodingQuality_HD1080p },
		{ "720p", WMP::VideoEncodingQuality_HD720p }, { "wvga", WMP::VideoEncodingQuality_Wvga },
		{ "ntsc", WMP::VideoEncodingQuality_Ntsc }, { "pal", WMP::VideoEncodingQuality_Pal },
		{ "vga", WMP::VideoEncodingQuality_Vga }, { "qvga", WMP::VideoEncodingQuality_Qvga },
	};
	for (size_t i = 0; i < ARRAYSIZE(names); i++)
	{
		if (_stricmp(text, names[i].name) == 0)
		{
			*quality = names[i].quality;
			return TRUE;
		}
	}
	return FALSE;
}

int main(int argc, char *argv[])
{
	AddVectoredExceptionHandler(1, CrashReporter);

	// Unbuffered: nothing lost when the output is a pipe (telnet/ssh) and the process dies
	setvbuf(stdout, NULL, _IONBF, 0);

	const char *output = nullptr;
	// No preview by default: unlike a photo (black without a preview on the Lumia 520), a recording gets the same
	// exposure, focus and white balance without it (measured: same frames, same brightness)
	BOOL usePreview = FALSE;
	BOOL listFormats = FALSE;
	BOOL sounds = FALSE;
	UINT32 width = 0, height = 0; // 0: default
	double fps = 0;               // 0: the highest
	WMP::VideoEncodingQuality quality = WMP::VideoEncodingQuality_Auto;
	UINT32 bitrateKbps = 0;
	DWORD durationMs = 0;         // 0: until stopped
	USHORT port = 0;              // 0: file

	for (int i = 1; i < argc; i++)
	{
		if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0)
		{
			PrintUsage();
			return EXIT_SUCCESS;
		}
		else if (strcmp(argv[i], "-v") == 0)
		{
			verbose = TRUE;
		}
		else if (strcmp(argv[i], "-a") == 0)
		{
			sounds = TRUE;
		}
		else if (strcmp(argv[i], "-P") == 0)
		{
			usePreview = TRUE;
		}
		else if (strcmp(argv[i], "-l") == 0)
		{
			listFormats = TRUE;
		}
		else if (strcmp(argv[i], "-s") == 0 && i + 1 < argc)
		{
			if (sscanf_s(argv[++i], "%ux%u", &width, &height) != 2 || width == 0 || height == 0)
			{
				printf("Invalid -s %s (expected <width>x<height>, e.g. 640x480)\n", argv[i]);
				return EXIT_FAILURE;
			}
		}
		else if (strcmp(argv[i], "-r") == 0 && i + 1 < argc)
		{
			fps = atof(argv[++i]);
			if (fps <= 0 || fps > 1000)
			{
				printf("Invalid -r %s (expected a frame rate, e.g. 30)\n", argv[i]);
				return EXIT_FAILURE;
			}
		}
		else if (strcmp(argv[i], "-q") == 0 && i + 1 < argc)
		{
			if (!ParseQuality(argv[++i], &quality))
			{
				printf("Invalid -q %s (expected auto, 1080p, 720p, wvga, ntsc, pal, vga or qvga)\n", argv[i]);
				return EXIT_FAILURE;
			}
		}
		else if (strcmp(argv[i], "-b") == 0 && i + 1 < argc)
		{
			bitrateKbps = (UINT32)strtoul(argv[++i], NULL, 10);
			if (bitrateKbps == 0 || bitrateKbps > 100000)
			{
				printf("Invalid -b %s (expected kbit/s, e.g. 2000)\n", argv[i]);
				return EXIT_FAILURE;
			}
		}
		else if (strcmp(argv[i], "-t") == 0 && i + 1 < argc)
		{
			double seconds = atof(argv[++i]);
			if (seconds <= 0 || seconds > 86400)
			{
				printf("Invalid -t %s (expected seconds)\n", argv[i]);
				return EXIT_FAILURE;
			}
			durationMs = (DWORD)(seconds * 1000);
		}
		else if (strcmp(argv[i], "-p") == 0 && i + 1 < argc)
		{
			unsigned long value = strtoul(argv[++i], NULL, 10);
			if (value == 0 || value > 65535)
			{
				printf("Invalid -p %s (expected a TCP port, e.g. 5000)\n", argv[i]);
				return EXIT_FAILURE;
			}
			port = (USHORT)value;
		}
		else if (argv[i][0] == '-')
		{
			printf("Unknown option %s\n", argv[i]);
			PrintUsage();
			return EXIT_FAILURE;
		}
		else
		{
			output = argv[i];
		}
	}

	if (output != nullptr && port != 0)
	{
		printf("-p streams over the network: no output file\n");
		return EXIT_FAILURE;
	}
	if (output == nullptr) output = DEFAULT_OUTPUT;

	wchar_t outputPath[MAX_PATH];
	if (MultiByteToWideChar(CP_ACP, 0, output, -1, outputPath, MAX_PATH) == 0)
	{
		printf("Invalid output path %s\n", output);
		return EXIT_FAILURE;
	}

	SetConsoleCtrlHandler(CtrlHandler, TRUE);

	HRESULT hr = RoInitialize(RO_INIT_MULTITHREADED);
	if (FAILED(hr))
	{
		printf("RoInitialize failed 0x%08lX\n", (unsigned long)hr);
		return EXIT_FAILURE;
	}
	// MediaCapture starts Media Foundation itself; this is for the event queues of the custom sink
	MFStartup(MF_VERSION, MFSTARTUP_LITE);

	// Stop on Enter / Ctrl+C from the start, including while waiting for a network client. Over ssh (wp81Sshd)
	// Ctrl+C doesn't raise a console control event: the shell sends an empty line to stdin instead.
	if (!listFormats)
	{
		HANDLE thread = CreateThread(nullptr, 0, StdinThread, nullptr, 0, nullptr);
		if (thread) CloseHandle(thread);
	}

	// Network: wait for the client before opening the camera, so the camera isn't held while waiting
	// and the stream starts with a keyframe for that client
	if (port != 0 && !listFormats)
	{
		hr = TcpServer::Listen(port);
		if (SUCCEEDED(hr) && !TcpServer::Accept())
		{
			if (stopRequested) printf("Stopped before a client connected\n");
			hr = E_ABORT;
		}
	}

	if (SUCCEEDED(hr))
	{
		// Before MediaCapture creates and initializes its capture engine
		if (!sounds && FAILED(MuteCameraSounds())) printf("Warning: the camera sounds stay enabled\n");
		// Encoder: the latency measurement (network)
		if (port != 0 && !listFormats && FAILED(HookEncoder()))
		{
			printf("Warning: encoder not hooked (other phone than the Lumia 520?): latency not measured\n");
		}
		hr = RecordVideo(outputPath, listFormats ? 0 : port, usePreview, listFormats, width, height, fps, quality,
			bitrateKbps, durationMs);
	}

	TcpServer::Close();
	MFShutdown();
	RoUninitialize();
	return SUCCEEDED(hr) ? EXIT_SUCCESS : EXIT_FAILURE;
}
