// TCP server streaming the H.264 elementary stream to one client.

#include "stdafx.h"
#include "TcpServer.h"

static SOCKET listenSocket = INVALID_SOCKET;
static SOCKET clientSocket = INVALID_SOCKET;
static volatile LONG clientGone = 0;
static UINT64 bytesSent = 0;
static USHORT listenPort = 0;
static CRITICAL_SECTION sendLock;
static BOOL started = FALSE;
static BOOL httpClient = FALSE;

// HTTP clients send their request at once; raw clients (ffplay tcp://, nc) send nothing.
// Waits up to 500 ms for "GET "/"HEAD", reads the request up to the empty line, answers with the headers
// of an endless MPEG-TS stream.
static BOOL DetectHttp(SOCKET s)
{
	char request[4096];
	int used = 0;
	DWORD start = GetTickCount();
	DWORD timeout = 500;
	while (used < (int)sizeof(request) - 1)
	{
		fd_set readSet;
		FD_ZERO(&readSet);
		FD_SET(s, &readSet);
		DWORD elapsed = GetTickCount() - start;
		if (elapsed >= timeout) break;
		timeval tv = { 0, (long)(timeout - elapsed) * 1000 };
		if (select(0, &readSet, nullptr, nullptr, &tv) <= 0) break;
		int n = recv(s, request + used, sizeof(request) - 1 - used, 0);
		if (n <= 0) break;
		used += n;
		request[used] = 0;
		if (used >= 4 && strncmp(request, "GET ", 4) != 0 && strncmp(request, "HEAD", 4) != 0) return FALSE;
		if (strstr(request, "\r\n\r\n") || strstr(request, "\n\n")) break;
		timeout = 2000; // the rest of the request
	}
	if (used < 4) return FALSE;

	if (verbose)
	{
		char *eol = strpbrk(request, "\r\n");
		if (eol) *eol = 0;
		printf("HTTP request: %s\n", request);
	}
	static const char response[] =
		"HTTP/1.0 200 OK\r\n"
		"Content-Type: video/mp2t\r\n"
		"Cache-Control: no-cache\r\n"
		"Connection: close\r\n"
		"\r\n";
	send(s, response, sizeof(response) - 1, 0);
	return TRUE;
}

static void PrintAddresses()
{
	char hostName[256];
	if (gethostname(hostName, sizeof(hostName)) != 0) return;

	ADDRINFOA hints = {};
	hints.ai_family = AF_INET;
	ADDRINFOA *result = nullptr;
	if (getaddrinfo(hostName, nullptr, &hints, &result) != 0) return;
	for (ADDRINFOA *ai = result; ai != nullptr; ai = ai->ai_next)
	{
		const BYTE *a = (const BYTE *)&((sockaddr_in *)ai->ai_addr)->sin_addr;
		if (a[0] == 127) continue;
		printf("  VLC (MPEG-TS):  http://%u.%u.%u.%u:%u/\n", a[0], a[1], a[2], a[3], listenPort);
		printf("  ffplay (raw):   ffplay -fflags nobuffer -flags low_delay -framerate 30 -f h264 tcp://%u.%u.%u.%u:%u\n",
			a[0], a[1], a[2], a[3], listenPort);
	}
	freeaddrinfo(result);
}

HRESULT TcpServer::Listen(USHORT port)
{
	WSADATA wsa;
	int err = WSAStartup(MAKEWORD(2, 2), &wsa);
	if (err != 0)
	{
		printf("WSAStartup failed %d\n", err);
		return HRESULT_FROM_WIN32(err);
	}
	InitializeCriticalSectionEx(&sendLock, 0, 0);
	started = TRUE;

	listenSocket = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	if (listenSocket == INVALID_SOCKET)
	{
		err = WSAGetLastError();
		printf("socket failed %d\n", err);
		return HRESULT_FROM_WIN32(err);
	}
	BOOL reuse = TRUE;
	setsockopt(listenSocket, SOL_SOCKET, SO_REUSEADDR, (const char *)&reuse, sizeof(reuse));

	sockaddr_in addr = {};
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_ANY);
	addr.sin_port = htons(port);
	if (bind(listenSocket, (sockaddr *)&addr, sizeof(addr)) != 0 || listen(listenSocket, 1) != 0)
	{
		err = WSAGetLastError();
		printf("bind/listen on port %u failed %d\n", port, err);
		return HRESULT_FROM_WIN32(err);
	}
	listenPort = port;
	printf("Waiting for a client on TCP port %u, e.g. on the PC:\n", port);
	PrintAddresses();
	return S_OK;
}

BOOL TcpServer::Accept()
{
	// select with a timeout, so that Ctrl+C can interrupt the wait
	while (!stopRequested)
	{
		fd_set readSet;
		FD_ZERO(&readSet);
		FD_SET(listenSocket, &readSet);
		timeval timeout = { 0, 200000 };
		int n = select(0, &readSet, nullptr, nullptr, &timeout);
		if (n == SOCKET_ERROR)
		{
			printf("select failed %d\n", WSAGetLastError());
			return FALSE;
		}
		if (n == 0) continue;

		sockaddr_in peer = {};
		int peerSize = sizeof(peer);
		SOCKET s = accept(listenSocket, (sockaddr *)&peer, &peerSize);
		if (s == INVALID_SOCKET)
		{
			printf("accept failed %d\n", WSAGetLastError());
			return FALSE;
		}
		BOOL noDelay = TRUE;
		setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&noDelay, sizeof(noDelay));
		const BYTE *a = (const BYTE *)&peer.sin_addr;
		httpClient = DetectHttp(s);
		printf("Client %u.%u.%u.%u:%u connected (%s)\n", a[0], a[1], a[2], a[3], ntohs(peer.sin_port),
			httpClient ? "HTTP, MPEG-TS" : "raw H.264");

		// One client: no more connections
		closesocket(listenSocket);
		listenSocket = INVALID_SOCKET;
		clientSocket = s;
		bytesSent = 0;
		clientGone = 0;
		return TRUE;
	}
	return FALSE;
}

BOOL TcpServer::Send(const BYTE *data, DWORD size)
{
	if (clientGone || clientSocket == INVALID_SOCKET) return FALSE;
	EnterCriticalSection(&sendLock);
	BOOL ok = TRUE;
	while (size > 0)
	{
		int n = send(clientSocket, (const char *)data, size > 0x10000 ? 0x10000 : (int)size, 0);
		if (n <= 0)
		{
			int err = WSAGetLastError();
			if (InterlockedExchange(&clientGone, 1) == 0)
			{
				printf("\nThe client disconnected (send error %d)\n", err);
			}
			InterlockedExchange(&stopRequested, 1);
			ok = FALSE;
			break;
		}
		data += n;
		size -= (DWORD)n;
		bytesSent += (UINT64)n;
	}
	LeaveCriticalSection(&sendLock);
	return ok;
}

BOOL TcpServer::IsHttp()
{
	return httpClient;
}

UINT64 TcpServer::BytesSent()
{
	return bytesSent;
}

void TcpServer::Close()
{
	if (!started) return;
	if (clientSocket != INVALID_SOCKET)
	{
		EnterCriticalSection(&sendLock);
		shutdown(clientSocket, SD_SEND);
		closesocket(clientSocket);
		clientSocket = INVALID_SOCKET;
		LeaveCriticalSection(&sendLock);
	}
	if (listenSocket != INVALID_SOCKET)
	{
		closesocket(listenSocket);
		listenSocket = INVALID_SOCKET;
	}
	DeleteCriticalSection(&sendLock);
	WSACleanup();
	started = FALSE;
}
