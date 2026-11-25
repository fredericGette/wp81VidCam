// Minimal MPEG-2 transport stream muxer (ISO/IEC 13818-1) for one H.264 video stream.
// PAT (PID 0) -> PMT (PID 0x1000) -> video PID 0x100, stream type 0x1B (H.264), PCR on the video PID.
// One PES packet per access unit, with a PTS (PTS = DTS: the encoder of the phone doesn't use B-frames).

#include "stdafx.h"
#include "TsMuxer.h"

#define TS_PACKET 188
#define PID_PMT 0x1000
#define PID_VIDEO 0x100
// The PCR runs this much behind the PTS: the decoding margin of the player (90 kHz units, 100 ms)
#define PCR_MARGIN 9000

static BYTE continuityPat = 0, continuityPmt = 0, continuityVideo = 0;
static LONGLONG timeOrigin = -1;
static BYTE *buffer = nullptr;
static DWORD bufferSize = 0, bufferUsed = 0;

static DWORD Crc32(const BYTE *p, DWORD size)
{
	// CRC-32/MPEG-2: polynomial 0x04C11DB7, no reflection, initial value 0xFFFFFFFF
	DWORD crc = 0xFFFFFFFF;
	for (DWORD i = 0; i < size; i++)
	{
		crc ^= (DWORD)p[i] << 24;
		for (int b = 0; b < 8; b++) crc = (crc & 0x80000000) ? (crc << 1) ^ 0x04C11DB7 : crc << 1;
	}
	return crc;
}

static BYTE *NewPacket()
{
	if (bufferUsed + TS_PACKET > bufferSize)
	{
		DWORD newSize = bufferSize ? bufferSize * 2 : 256 * 1024;
		BYTE *p = (BYTE *)realloc(buffer, newSize);
		if (p == nullptr) return nullptr;
		buffer = p;
		bufferSize = newSize;
	}
	BYTE *packet = buffer + bufferUsed;
	bufferUsed += TS_PACKET;
	return packet;
}

// A section (PAT or PMT) in one packet
static void WriteSection(USHORT pid, BYTE *continuity, const BYTE *section, DWORD sectionSize)
{
	BYTE *p = NewPacket();
	if (p == nullptr) return;
	p[0] = 0x47;
	p[1] = 0x40 | (BYTE)(pid >> 8); // payload_unit_start_indicator
	p[2] = (BYTE)pid;
	p[3] = 0x10 | (*continuity & 0x0F); // payload only
	*continuity = (*continuity + 1) & 0x0F;
	p[4] = 0; // pointer_field
	memcpy(p + 5, section, sectionSize);
	DWORD crc = Crc32(section, sectionSize);
	BYTE *c = p + 5 + sectionSize;
	c[0] = (BYTE)(crc >> 24); c[1] = (BYTE)(crc >> 16); c[2] = (BYTE)(crc >> 8); c[3] = (BYTE)crc;
	memset(c + 4, 0xFF, TS_PACKET - (5 + sectionSize + 4));
}

static void WritePatPmt()
{
	static const BYTE pat[] = {
		0x00,                   // table_id: program_association_section
		0xB0, 0x0D,             // section_syntax_indicator, section_length 13
		0x00, 0x01,             // transport_stream_id
		0xC1, 0x00, 0x00,       // version 0, current_next_indicator, section 0 of 0
		0x00, 0x01,             // program_number 1
		0xE0 | (PID_PMT >> 8), PID_PMT & 0xFF,
	};
	WriteSection(0, &continuityPat, pat, sizeof(pat));

	static const BYTE pmt[] = {
		0x02,                   // table_id: TS_program_map_section
		0xB0, 0x12,             // section_length 18
		0x00, 0x01,             // program_number 1
		0xC1, 0x00, 0x00,
		0xE0 | (PID_VIDEO >> 8), PID_VIDEO & 0xFF, // PCR_PID
		0xF0, 0x00,             // program_info_length 0
		0x1B,                   // stream_type: H.264
		0xE0 | (PID_VIDEO >> 8), PID_VIDEO & 0xFF,
		0xF0, 0x00,             // ES_info_length 0
	};
	WriteSection(PID_PMT, &continuityPmt, pmt, sizeof(pmt));
}

static void WriteTimestamp(BYTE *p, BYTE prefix, ULONGLONG ts)
{
	p[0] = (BYTE)(prefix << 4 | ((ts >> 29) & 0x0E) | 1);
	p[1] = (BYTE)(ts >> 22);
	p[2] = (BYTE)(((ts >> 14) & 0xFE) | 1);
	p[3] = (BYTE)(ts >> 7);
	p[4] = (BYTE)(((ts << 1) & 0xFE) | 1);
}

void TsMuxer::Reset()
{
	continuityPat = continuityPmt = continuityVideo = 0;
	timeOrigin = -1;
}

void TsMuxer::MuxFrame(const BYTE *data, DWORD size, LONGLONG time100ns, BOOL keyFrame, const BYTE **out, DWORD *outSize)
{
	bufferUsed = 0;
	if (timeOrigin < 0) timeOrigin = time100ns;
	// 90 kHz, starting at 1 s (so that PCR = PTS - margin stays positive), 33 bits
	ULONGLONG pts = ((ULONGLONG)((time100ns - timeOrigin) * 9 / 1000) + 90000) & 0x1FFFFFFFFULL;
	ULONGLONG pcr = (pts - PCR_MARGIN) & 0x1FFFFFFFFULL;

	if (keyFrame) WritePatPmt();

	// PES header: no length (0, allowed for video), PTS only
	BYTE pes[14] = { 0x00, 0x00, 0x01, 0xE0, 0x00, 0x00, 0x80, 0x80, 0x05 };
	WriteTimestamp(pes + 9, 0x2, pts);

	DWORD pos = 0;          // position in data
	BOOL first = TRUE;
	while (first || pos < size)
	{
		BYTE *p = NewPacket();
		if (p == nullptr) break;
		p[0] = 0x47;
		p[1] = (first ? 0x40 : 0x00) | (BYTE)(PID_VIDEO >> 8);
		p[2] = (BYTE)PID_VIDEO;

		DWORD header = 4;
		DWORD adaptation = 0; // adaptation field size, length byte included
		BYTE adaptationFlags = 0;
		if (first)
		{
			// PCR in the first packet of each frame; random_access_indicator on keyframes
			adaptation = 8;
			adaptationFlags = 0x10 | (keyFrame ? 0x40 : 0x00);
		}
		DWORD pesHeader = first ? sizeof(pes) : 0;
		DWORD room = TS_PACKET - header - adaptation - pesHeader;
		DWORD chunk = size - pos < room ? size - pos : room;
		// Stuffing in the adaptation field when the payload doesn't fill the packet
		DWORD stuffing = room - chunk;
		if (stuffing > 0 && adaptation == 0)
		{
			adaptation = 1; // length byte only
			stuffing--;
			if (stuffing > 0) { adaptation = 2; stuffing--; } // + flags byte
		}
		adaptation += stuffing;

		p[3] = (BYTE)((adaptation ? 0x30 : 0x10) | (continuityVideo & 0x0F));
		continuityVideo = (continuityVideo + 1) & 0x0F;
		BYTE *q = p + 4;
		if (adaptation)
		{
			q[0] = (BYTE)(adaptation - 1);
			if (adaptation > 1)
			{
				q[1] = adaptationFlags;
				BYTE *r = q + 2;
				if (adaptationFlags & 0x10)
				{
					// PCR base (33 bits), 6 reserved bits, extension 0
					r[0] = (BYTE)(pcr >> 25);
					r[1] = (BYTE)(pcr >> 17);
					r[2] = (BYTE)(pcr >> 9);
					r[3] = (BYTE)(pcr >> 1);
					r[4] = (BYTE)(((pcr & 1) << 7) | 0x7E);
					r[5] = 0;
					r += 6;
				}
				memset(r, 0xFF, q + adaptation - r);
			}
			q += adaptation;
		}
		if (first)
		{
			memcpy(q, pes, sizeof(pes));
			q += sizeof(pes);
		}
		memcpy(q, data + pos, chunk);
		pos += chunk;
		first = FALSE;
	}
	*out = buffer;
	*outSize = bufferUsed;
}
