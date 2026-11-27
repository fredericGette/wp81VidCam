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

// Latency of the samples, in 100 ns units (QPC). The encoder doesn't keep the capture time on its output samples:
// a hook of the encoder notes its input samples (H264SinkNoteEncoderInput), found again in the sink by sample time.
// - encoded: encoder input -> encoded sample in the sink (the encoder)
// - sent: encoder input -> access unit given to the writer (blocking send() included)
// - camera: capture (MFSampleExtension_DeviceTimestamp of the input sample) -> encoder input, when the camera
//   source sets it (cameraCount samples)
struct H264SinkLatency
{
	LONG count;
	LONGLONG encodedMin, encodedSum, encodedMax;
	LONGLONG sentSum, sentMax;
	LONG cameraCount;
	LONGLONG cameraSum;
};

// QPC time in 100 ns units (the unit of MFSampleExtension_DeviceTimestamp)
LONGLONG H264SinkQpcNow();
// Called by the encoder hook for each input sample: sample time, H264SinkQpcNow() at the input, and the capture
// time (MFSampleExtension_DeviceTimestamp, 0 when the sample has none)
void H264SinkNoteEncoderInput(LONGLONG sampleTime, LONGLONG inputTime, LONGLONG captureTime);
// Returns the latency measured since the previous call, and resets it. count is 0 when no sample was measured
// (no presentation clock, or no sample).
void H264SinkTakeLatency(H264SinkLatency *latency);
