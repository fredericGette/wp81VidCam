#pragma once

// One-client TCP server: the phone listens, the PC connects (ffplay -f h264 tcp://<phone>:<port>).
namespace TcpServer
{
	// WSAStartup + listen on 0.0.0.0:<port>, prints the addresses of the phone
	HRESULT Listen(USHORT port);
	// Waits for a client, returns FALSE when a stop is requested first.
	// A client sending an HTTP request (VLC, browser...) gets an HTTP response, then MPEG-TS (IsHttp() TRUE);
	// a client sending nothing (ffplay tcp://...) gets the raw H.264 stream.
	BOOL Accept();
	BOOL IsHttp();
	// Sends all the bytes (blocking). On error (client gone) sets stopRequested and returns FALSE
	BOOL Send(const BYTE *data, DWORD size);
	// Bytes sent since Accept
	UINT64 BytesSent();
	void Close();
}
