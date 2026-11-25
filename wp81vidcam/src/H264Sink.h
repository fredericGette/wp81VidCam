#pragma once

// Custom media sink for MediaCapture::StartRecordToCustomSinkAsync.
// MediaCapture puts the H.264 encoder of the profile in front of it, so the sink receives the compressed
// samples. They are given to a writer callback (the TCP connection) one access unit at a time, in Annex-B
// (start codes, SPS/PPS before each keyframe), with the sample time (100 ns units).

typedef BOOL(*H264Writer)(const BYTE *data, DWORD size, LONGLONG time100ns, BOOL keyFrame);

// The encoding of the profile: the stream sink offers it as its media type, MediaCapture configures
// the H.264 encoder from it
struct H264SinkFormat
{
	UINT32 width, height, fpsNum, fpsDen, bitrate;
};

// Creates the sink. The returned object is the IMediaExtension given to StartRecordToCustomSinkAsync
// (it also implements IMFMediaSink).
HRESULT CreateH264Sink(H264Writer writer, const H264SinkFormat &format, ABI::Windows::Media::IMediaExtension **sink);

// Statistics of the running sink
struct H264SinkStats
{
	volatile LONG frames;
	volatile LONG keyFrames;
	volatile LONG droppedBeforeKeyFrame;
};
extern H264SinkStats h264SinkStats;
