#pragma once

// Minimal MPEG-2 transport stream muxer for one H.264 video stream (no B-frames: PTS = DTS).
// The timestamps let a player (VLC...) follow the clock of the phone: no drift, no growing delay,
// unlike a raw H.264 stream where the player must guess the frame rate.
namespace TsMuxer
{
	// Starts a new stream (continuity counters, time origin)
	void Reset();
	// Muxes one access unit (Annex-B) taken at time100ns (sample time, 100 ns units).
	// PAT/PMT are written before each keyframe. Returns the TS packets in *out (valid until the next call).
	void MuxFrame(const BYTE *data, DWORD size, LONGLONG time100ns, BOOL keyFrame, const BYTE **out, DWORD *outSize);
}
