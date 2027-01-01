/*
** i_net.cpp
**
** Low-level networking code. Uses BSD sockets for UDP networking.
**
**---------------------------------------------------------------------------
**
** Copyright 1993-1996 by id Software, Inc.
** Copyright 1999-2016 Marisa Heit
** Copyright 2009-2016 Christoph Oelckers
** Copyright 2017-2025 GZDoom Maintainers and Contributors
** Copyright 2025-2026 UZDoom Maintainers and Contributors
**
** SPDX-License-Identifier: GPL-3.0-or-later
**
**---------------------------------------------------------------------------
**
** Code written prior to 2026 is also licensed under:
**
** SPDX-License-Identifier: LicenseRef-Doom-Source-License
**
**---------------------------------------------------------------------------
**
*/

#include <stdlib.h>
#include <string.h>

/* [Petteri] Use Winsock if compiling for Win32: */
/* [Petteri] Use Winsock if compiling for Win32: */
#ifdef _WIN32
#	define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#	define NOMINMAX
#endif
#	include <windows.h>
#	include <winsock.h>
typedef int socklen_t;
#else
#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>
#ifdef __sun
#include <fcntl.h>
#endif
#ifdef __linux__
#include <linux/errqueue.h>
#endif
#endif

#include <steam/steam_api.h>

#include "c_cvars.h"
#include "cmdlib.h"
#include "engineerrors.h"
#include "filesystem.h"
#include "i_interface.h"
#include "i_net.h"
#include "m_argv.h"
#include "m_crc32.h"
#include "m_random.h"
#include "printf.h"
#include "version.h"
#include "widgets/netstartwindow.h"

#include "base64.h"

/* [Petteri] Get more portable: */
#ifndef _WIN32
typedef int SOCKET;
#define SOCKET_ERROR      -1
#define INVALID_SOCKET    -1
#define closesocket       close
#define ioctlsocket       ioctl
#define Sleep(x)          usleep(x * 1000)
#define WSAEWOULDBLOCK    EWOULDBLOCK
#define WSAECONNRESET     ECONNRESET
#define WSAGetLastError() errno
#endif

#ifndef IPPORT_USERRESERVED
#define IPPORT_USERRESERVED 5000
#endif

// #ifdef _WIN32
// #include "common/scripting/dap/GameEventEmit.h"
// typedef int socklen_t;
// const char *neterror(void);
// #else
// #define neterror() strerror(errno)
// #endif

extern bool steam_enabled;

// TODO: Remove noverification after optfile allows properly handling unverified files.
FARG(noverification, "Multiplayer",
     "Allows files over netgames to be mismatched; use with caution. Can only be set by the host.", "", "");
FARG(host, "Multiplayer", "Designates the machine as the host for a multiplayer game.", "x",
     "This machine will function as a host for a multiplayer game with x players (including this"
     " machine). It will wait for other machines to connect using the -join. parameter and then"
     " start the game when everyone is connected.");
FARG(join, "Multiplayer", "Connects to a multiplayer host.", "host's IP address[:host's port]",
     "Connect to a host for a multiplayer game.");
FARG(dup, "Multiplayer", "Send less player movement commands over the network.", "x",
     "Causes " GAMENAME " to transmit fewer player movement commands across the network. Valid"
     " values range from 1–9. For example, -dup 2 would cause " GAMENAME " to send half as many"
     " movements as normal.");
FARG(port, "Multiplayer", "Specifies an alternative IP port for a network game.", "x",
     "Specifies an alternate IP port for this machine to use during a network game. By default,"
     " port 5029 is used.");
FARG(netmode, "Multiplayer", "Selects the multiplayer transport.", "steam|udp",
     "Selects Steam networking (the default when available) or the legacy UDP client-server transport. Use"
     " -netmode udp together with -host or -join; UDP hosts must allow incoming traffic on the selected port.");

// As per http://support.microsoft.com/kb/q192599/ the standard
// size for network buffers is 8k.
constexpr size_t MaxTransmitSize    = 8000u;
constexpr size_t MinCompressionSize = 10u;
constexpr size_t MaxPasswordSize    = 256u;

enum ENetConnectType : uint8_t
{
	PRE_HEARTBEAT,     // Clients are keeping each other's connections alive
	PRE_CONNECT,       // Sent from guest to host for initial connection
	PRE_CONNECT_ACK,   // Sent from host to guest to confirm they've been connected
	PRE_DISCONNECT,    // Sent from host to guest when another guest leaves
	PRE_USER_INFO,     // Clients are sending each other user infos
	PRE_USER_INFO_ACK, // Clients are confirming sent user infos
	PRE_GAME_INFO,     // Sent from host to guest containing general game info
	PRE_GAME_INFO_ACK, // Sent from guest to host confirming game info was gotten
	PRE_GO,            // Sent from host to guest telling them to start the game

	PRE_FULL,               // Sent from host to guest if the lobby is full
	PRE_IN_PROGRESS,        // Sent from host to guest if the game has already started
	PRE_WRONG_PASSWORD,     // Sent from host to guest if their provided password was wrong
	PRE_VERIFICATION_ERROR, // Sent from host to guest if something failed during the verification step.
	PRE_KICKED,             // Sent from host to guest if the host kicked them from the game
	PRE_BANNED,             // Sent from host to guest if the host banned them from the game
};

enum EConnectionStatus
{
	CSTAT_NONE,       // Guest isn't connected
	CSTAT_CONNECTING, // Guest is trying to connect
	CSTAT_WAITING,    // Guest is waiting for game info
	CSTAT_READY,      // Guest is ready to start the game
};

// These need to be synced with the window backends so information about each
// client can be properly displayed.
enum EConnectionFlags : unsigned int
{
	CFL_NONE          = 0,
	CFL_CONSOLEPLAYER = 1,
	CFL_HOST          = 1 << 1,
};

struct FConnection
{
	EConnectionStatus Status       = CSTAT_NONE;
	uint64_t          SteamID      = {};
	uint64_t          InfoAck      = 0u;
	bool              bHasGameInfo = false;

	void Clear()
	{
		Status       = CSTAT_NONE;
		SteamID      = 0u;
		InfoAck      = 0u;
		bHasGameInfo = false;
	}
};

bool         netgame        = false;
bool         multiplayer    = false;
int          consoleplayer  = 0;
int          Net_Arbitrator = 0;
FClientStack NetworkClients = {};

uint8_t TicDup                = 1u;
int     MaxClients            = 1;
int     RemoteClient          = -1;
size_t  NetBufferLength       = 0u;
uint8_t NetBuffer[MAX_MSGLEN] = {};

static FRandom GameIDGen = {};
static uint8_t GameID[8] = {};
static u_short GamePort  = (IPPORT_USERRESERVED + 29);
// static SOCKET              MySocket                        = INVALID_SOCKET;
static FConnection      Connected[MAXPLAYERS]           = {};
static uint8_t          TransmitBuffer[MaxTransmitSize] = {};
static SOCKET           MySocket                        = INVALID_SOCKET;
static bool             UseUDP                           = false;
static TArray<uint64_t> BannedConnections               = {};
static TArray<uint64_t> SteamSessions                   = {};
static bool             bGameStarted                    = false;
static CSteamID         CurrentLobby                    = {};

CUSTOM_CVAR(String, net_password, "", CVAR_IGNORE)
{
	if (strlen(self) + 1 > MaxPasswordSize)
	{
		self = "";
		Printf(TEXTCOLOR_RED "Password cannot be greater than 255 characters\n");
	}
}

// Game-specific API
size_t             Net_SetEngineInfo(uint8_t *&stream);
FVerificationError Net_VerifyEngine(uint8_t *&stream, size_t &offset);
void               Net_SetupUserInfo();
const char        *Net_GetClientName(int client, unsigned int charLimit);
void               Net_SetUserInfo(int client, TArrayView<uint8_t> &stream);
void               Net_ReadUserInfo(int client, TArrayView<uint8_t> &stream);
void               Net_ReadGameInfo(TArrayView<uint8_t> &stream);
void               Net_SetGameInfo(TArrayView<uint8_t> &stream);

static uint64_t PackAddress(const sockaddr_in &address)
{
	return (static_cast<uint64_t>(ntohl(address.sin_addr.s_addr)) << 16) | ntohs(address.sin_port);
}

static sockaddr_in UnpackAddress(uint64_t identity)
{
	sockaddr_in address = {};
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(static_cast<uint32_t>(identity >> 16));
	address.sin_port = htons(static_cast<uint16_t>(identity));
	return address;
}

static SOCKET CreateUDPSocket()
{
	SOCKET socketHandle = socket(PF_INET, SOCK_DGRAM, IPPROTO_UDP);
	if (socketHandle == INVALID_SOCKET)
		I_FatalError("Couldn't create socket: %d", WSAGetLastError());
	return socketHandle;
}

static void BindToLocalPort(SOCKET socketHandle, u_short port)
{
	sockaddr_in address = {};
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_ANY);
	address.sin_port = htons(port);
	if (bind(socketHandle, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == SOCKET_ERROR)
		I_FatalError("Couldn't bind to port %u: %d", port, WSAGetLastError());
}

static uint64_t BuildAddress(const char *addrName)
{
	FString target = {};
	u_short port = GamePort;
	const char *portName = strrchr(addrName, ':');
	if (portName != nullptr)
	{
		target = FString(addrName, portName - addrName);
		const unsigned long conversion = strtoul(portName + 1, nullptr, 10);
		if (conversion == 0 || conversion > UINT16_MAX)
			Printf("Malformed port: %s (using %u)\n", portName + 1, GamePort);
		else
			port = static_cast<u_short>(conversion);
	}
	else
		target = addrName;

	sockaddr_in address = {};
	address.sin_family = AF_INET;
	address.sin_port = htons(port);
	address.sin_addr.s_addr = inet_addr(target.GetChars());
	if (address.sin_addr.s_addr == INADDR_NONE)
	{
		hostent *hostEntry = gethostbyname(target.GetChars());
		if (hostEntry == nullptr || hostEntry->h_addr_list[0] == nullptr)
			I_FatalError("Couldn't find host %s", target.GetChars());
		memcpy(&address.sin_addr, hostEntry->h_addr_list[0], sizeof(address.sin_addr));
	}
	return PackAddress(address);
}

// static SOCKET CreateUDPSocket()
// {
// 	SOCKET s = socket(PF_INET, SOCK_DGRAM, IPPROTO_UDP);
// 	if (s == INVALID_SOCKET)
// 		I_FatalError("Couldn't create socket: %s", neterror());

// 	return s;
// }

// static void BindToLocalPort(SOCKET s, u_short port)
// {
// 	sockaddr_in address     = {};
// 	address.sin_family      = AF_INET;
// 	address.sin_addr.s_addr = INADDR_ANY;
// 	address.sin_port        = htons(port);

// 	int v = bind(s, (sockaddr *)&address, sizeof(address));
// 	if (v == SOCKET_ERROR)
// 		I_FatalError("Couldn't bind to port: %s", neterror());
// }

// static void BuildAddress(sockaddr_in &address, const char *addrName)
// {
// 	FString     target   = {};
// 	u_short     port     = GamePort;
// 	const char *portName = strchr(addrName, ':');
// 	if (portName != nullptr)
// 	{
// 		target                 = FString(addrName, portName - addrName);
// 		u_short portConversion = atoi(portName + 1);
// 		if (!portConversion)
// 			Printf("Malformed port: %s (using %d)\n", portName + 1, GamePort);
// 		else
// 			port = portConversion;
// 	}
// 	else
// 	{
// 		target = addrName;
// 	}

// 	bool isNamed = false;
// 	for (size_t curChar = 0u; curChar < target.Len(); ++curChar)
// 	{
// 		char c = target[curChar];
// 		if ((c < '0' || c > '9') && c != '.')
// 		{
// 			isNamed = true;
// 			break;
// 		}
// 	}

// 	address.sin_family = AF_INET;
// 	address.sin_port   = htons(port);
// 	if (!isNamed)
// 	{
// 		address.sin_addr.s_addr = inet_addr(target.GetChars());
// 	}
// 	else
// 	{
// 		hostent *hostEntry = gethostbyname(target.GetChars());
// 		if (hostEntry == nullptr)
// 			I_FatalError("gethostbyname: Couldn't find %s\n%s", target.GetChars(), neterror());

// 		address.sin_addr.s_addr = *(int *)hostEntry->h_addr_list[0];
// 	}
// }

int netInitCount = 0;

void StartNetworkLean()
{
#ifdef _WIN32
	if (netInitCount++ == 0)
	{
		WSADATA data = {};
		if (WSAStartup(MAKEWORD(2, 2), &data) != 0)
			I_FatalError("Couldn't initialize Windows sockets");
	}
#else
	++netInitCount;
#endif
}

static void CloseNetworkLean()
{
	if (netInitCount == 0)
		return;
	netInitCount--;
#ifdef _WIN32
	if (netInitCount == 0)
		WSACleanup();
#endif
}

bool IsNetworkStartedLean()
{
	// #ifdef _WIN32
	// 	return netInitCount > 0 || DebugServer::RuntimeEvents::IsDebugServerRunning();
	// #else
	return netInitCount > 0;
	// #endif
}

static void StartNetwork(bool autoPort)
{
	if (!IsNetworkStartedLean())
		StartNetworkLean();

	netgame     = true;
	multiplayer = true;

	if (UseUDP)
	{
		MySocket = CreateUDPSocket();
		BindToLocalPort(MySocket, autoPort ? 0 : GamePort);
		u_long nonblocking = 1;
		if (ioctlsocket(MySocket, FIONBIO, &nonblocking) == SOCKET_ERROR)
			I_FatalError("Couldn't set the network socket to non-blocking mode: %d", WSAGetLastError());
#ifdef __linux__
		// Linux doesn't report unreachable peers on unconnected sockets unless asked to.
		const int recvErr = 1;
		if (setsockopt(MySocket, IPPROTO_IP, IP_RECVERR, &recvErr, sizeof(recvErr)) == SOCKET_ERROR)
			DPrintf(DMSG_NOTIFY, "Couldn't enable UDP error reporting (error %d)\n", WSAGetLastError());
#endif
	}
}

static void RememberSteamSession(uint64_t steamID)
{
	if (steamID == 0)
		return;
	for (uint64_t session : SteamSessions)
		if (session == steamID)
			return;
	SteamSessions.Push(steamID);
}

static void CloseSteamSession(uint64_t steamID)
{
	if (steam_enabled && !UseUDP && steamID != 0)
	{
		SteamNetworkingIdentity peer;
		peer.SetSteamID64(steamID);
		SteamNetworkingMessages()->CloseSessionWithUser(peer);
	}
}

void CloseNetwork()
{
	if (MySocket != INVALID_SOCKET)
	{
		closesocket(MySocket);
		MySocket = INVALID_SOCKET;
	}
	for (uint64_t steamID : SteamSessions)
		CloseSteamSession(steamID);
	for (const auto &client : Connected)
		CloseSteamSession(client.SteamID);
	SteamSessions.Clear();

	if (steam_enabled && CurrentLobby.IsValid())
	{
		SteamMatchmaking()->LeaveLobby(CurrentLobby);
		CurrentLobby.Clear();
	}

	CloseNetworkLean();
}

uint8_t GetPacketFlags(uint8_t flags)
{
	return (flags & NCMD_FLAGS);
}

ENetPacketType GetPacketType(uint8_t type)
{
	return static_cast<ENetPacketType>(type & ~NCMD_FLAGS);
}

static void GenerateGameID()
{
	const uint64_t val = GameIDGen.GenRand64();
	memcpy(GameID, &val, sizeof(val));
}

// Print a network-related message to the console. This doesn't print to the window so should
// not be used for that and is mainly for logging.
static void I_NetLog(const char *text, ...)
{
	// todo: use better abstraction once everything is migrated to in-game start screens.
	// #if defined _WIN32 || defined __APPLE__
	// 	va_list ap;
	// 	va_start(ap, text);
	// 	VPrintf(PRINT_HIGH, text, ap);
	// 	Printf("\n");
	// 	va_end(ap);
	// #else
	FString str;
	va_list argptr;

	va_start(argptr, text);
	str.VFormat(text, argptr);
	va_end(argptr);
	fprintf(stderr, "\r%-40s\n", str.GetChars());
	// #endif
}

// Gracefully closes the net window so that any error messaging can be properly displayed.
static void I_NetError(const char *error)
{
	NetStartWindow::NetClose();
	I_FatalError("%s", error);
}

static void I_NetInit(const char *msg, bool host)
{
	Printf("NetLobby:: %s\n", msg);
	NetStartWindow::NetInit(msg, host);
}

// todo: later these must be dispatched by the main menu, not the start screen.
// Updates the general status of the lobby.
static void I_NetMessage(const char *msg)
{
	Printf("NetLobby:: %s\n", msg);
	NetStartWindow::NetMessage(msg);
}

// Listen for incoming connections while the lobby is active. The main thread needs to be locked up
// here to prevent the engine from continuing to start the game until everyone is ready.
static bool I_NetLoop(bool (*loopCallback)(void *), void *data)
{
	return NetStartWindow::NetLoop(loopCallback, data);
}

// A new client has just entered the game, so add them to the player list.
static void I_NetClientConnected(int client, unsigned int charLimit = 0u)
{
	Printf("NetLobby:: Client '%s' connected.\n", Net_GetClientName(client, 0u));

	const char  *name  = Net_GetClientName(client, charLimit);
	unsigned int flags = CFL_NONE;
	if (client == 0)
		flags |= CFL_HOST;
	if (client == consoleplayer)
		flags |= CFL_CONSOLEPLAYER;

	if (steam_enabled && !UseUDP)
	{
		uint64_t steamID = Connected[client].SteamID;
		if (client == consoleplayer && steamID == 0 && SteamUser() != nullptr)
			steamID = SteamUser()->GetSteamID().ConvertToUint64();
		if (steamID != 0)
		{
			const char *persona = SteamFriends()->GetFriendPersonaName(CSteamID(static_cast<uint64>(steamID)));
			if (persona != nullptr && persona[0] != '\0')
				name = persona;
		}
	}

	NetStartWindow::NetConnect(client, name, flags, Connected[client].Status);
}

// A client changed ready state.
static void I_NetClientUpdated(int client)
{
	NetStartWindow::NetUpdate(client, Connected[client].Status);
}

static void I_NetClientDisconnected(int client)
{
	Printf("NetLobby:: Client '%s' disconnected.\n", Net_GetClientName(client, 0u));
	NetStartWindow::NetDisconnect(client);
}

static void I_NetUpdatePlayers(int current, int limit)
{
	NetStartWindow::NetProgress(current, limit);
}

static bool I_ShouldStartNetGame()
{
	return NetStartWindow::ShouldStartNet();
}

static void I_GetKickClients(TArray<int> &clients)
{
	clients.Clear();

	int c = -1;
	while ((c = NetStartWindow::GetNetKickClient()) != -1)
		clients.Push(c);
}

static void I_GetBanClients(TArray<int> &clients)
{
	clients.Clear();

	int c = -1;
	while ((c = NetStartWindow::GetNetBanClient()) != -1)
		clients.Push(c);
}

void I_NetDone()
{
	NetStartWindow::NetDone();
}

void I_ClearClient(size_t client)
{
	Connected[client].Clear();
}

static int FindClient(uint64_t steamID)
{
	int i = 0;
	for (; i < MaxClients; ++i)
	{
		if (Connected[i].Status == CSTAT_NONE)
			continue;

		if (steamID == Connected[i].SteamID)
		{
			break;
		}
	}

	return i >= MaxClients ? -1 : i;
}

static void SendPacket(uint64_t toSteamID)
{
	if (!UseUDP)
		RememberSteamSession(toSteamID);
	// Huge packets should be sent out as sequences, not as one big packet, otherwise it's prone
	// to high amounts of congestion and reordering needed.
	if (NetBufferLength > MAX_MSGLEN)
		I_FatalError("Netbuffer overflow: Tried to send %zu bytes of data", NetBufferLength);

	assert(!(NetBuffer[0] & NCMD_FLAG_COMPRESSED));

	uint8_t *dataStart = &TransmitBuffer[4];
	uLong    size      = MaxTransmitSize - 5u;
	assert((NetBufferLength) <= ULONG_MAX);
	if (NetBufferLength >= MinCompressionSize)
	{
		*dataStart = NetBuffer[0] | NCMD_FLAG_COMPRESSED;
		const int res = compress2(dataStart + 1, &size, NetBuffer + 1, static_cast<unsigned long>(NetBufferLength - 1u), 9);
		if (res != Z_OK)
			I_Error("Net compression failed (zlib error %d)", res);

		++size;
	}
	else
	{
		memcpy(dataStart, NetBuffer, NetBufferLength);
		size = static_cast<unsigned long>(NetBufferLength);
	}

	if (size + 4 > MaxTransmitSize)
		I_Error("Failed to compress data down to acceptable transmission size");

	// If a connection packet, don't check the game id since they might not have it yet.
	const uint32_t crc = GetPacketType(NetBuffer[0]) == NCMD_CONNECT ? CalcCRC32(dataStart, size) : AddCRC32(CalcCRC32(dataStart, size), GameID, std::extent_v<decltype(GameID)>);
	TransmitBuffer[0] = crc >> 24;
	TransmitBuffer[1] = crc >> 16;
	TransmitBuffer[2] = crc >> 8;
	TransmitBuffer[3] = crc;

	if (UseUDP)
	{
		const sockaddr_in address = UnpackAddress(toSteamID);
		auto send = [&]() {
			return sendto(MySocket, reinterpret_cast<const char *>(TransmitBuffer), static_cast<int>(size + 4), 0,
			              reinterpret_cast<const sockaddr *>(&address), sizeof(address));
		};
		int sent = static_cast<int>(send());
#ifdef __linux__
		// This can be a pending error about a different peer, in which case nothing was sent.
		if (sent == SOCKET_ERROR && errno == ECONNREFUSED)
			sent = static_cast<int>(send());
#endif
		if (sent == SOCKET_ERROR)
			DPrintf(DMSG_NOTIFY, "Failed to send UDP packet (error %d)", WSAGetLastError());
	}
	else
	{
		SteamNetworkingIdentity peer;
		peer.SetSteamID64(toSteamID);
		const EResult result = SteamNetworkingMessages()->SendMessageToUser(
			peer, TransmitBuffer, size + 4, k_nSteamNetworkingSend_Unreliable, 0);
		if (result != k_EResultOK)
			DPrintf(DMSG_NOTIFY, "Failed to send Steam networking message to %llu (result %d)",
			        static_cast<unsigned long long>(toSteamID), result);
	}
}

enum class EUDPResult
{
	None,
	Packet,
	PeerLost, // The peer's port is closed, meaning its process is gone.
};

// Any waiting packets are always returned before a lost peer is reported so that a peer that
// left properly has its disconnect message handled first.
static EUDPResult ReceiveUDP(int &msgSize, uint64_t &fromIdentity)
{
	sockaddr_in fromAddress = {};
	auto receive = [&]() {
		socklen_t addressSize = sizeof(fromAddress);
		return static_cast<int>(recvfrom(MySocket, reinterpret_cast<char *>(TransmitBuffer), sizeof(TransmitBuffer), 0,
		                                 reinterpret_cast<sockaddr *>(&fromAddress), &addressSize));
	};

	int received = receive();
#ifdef __linux__
	// This only says that some peer is unreachable. Which one is stored in the error queue.
	if (received == SOCKET_ERROR && errno == ECONNREFUSED)
		received = receive();
#endif
	if (received > 0)
	{
		msgSize = received;
		fromIdentity = PackAddress(fromAddress);
		return EUDPResult::Packet;
	}
	if (received != SOCKET_ERROR)
		return EUDPResult::None;

	const int error = WSAGetLastError();
#ifdef _WIN32
	if (error == WSAECONNRESET)
	{
		fromIdentity = PackAddress(fromAddress);
		return EUDPResult::PeerLost;
	}
#elif defined(__linux__)
	while (true)
	{
		sockaddr_in peer = {};
		alignas(cmsghdr) char control[512];
		msghdr msg = {};
		msg.msg_name = &peer;
		msg.msg_namelen = sizeof(peer);
		msg.msg_control = control;
		msg.msg_controllen = sizeof(control);
		if (recvmsg(MySocket, &msg, MSG_ERRQUEUE | MSG_DONTWAIT) == SOCKET_ERROR)
			break;

		for (cmsghdr *cmsg = CMSG_FIRSTHDR(&msg); cmsg != nullptr; cmsg = CMSG_NXTHDR(&msg, cmsg))
		{
			if (cmsg->cmsg_level != IPPROTO_IP || cmsg->cmsg_type != IP_RECVERR)
				continue;

			sock_extended_err info;
			memcpy(&info, CMSG_DATA(cmsg), sizeof(info));
			if (info.ee_origin == SO_EE_ORIGIN_ICMP && info.ee_errno == ECONNREFUSED)
			{
				fromIdentity = PackAddress(peer);
				return EUDPResult::PeerLost;
			}
		}
	}
#endif
	if (error != WSAEWOULDBLOCK)
		DPrintf(DMSG_NOTIFY, "Failed to receive UDP packet (error %d)\n", error);
	return EUDPResult::None;
}

static void GetPacket(uint64_t *from = nullptr)
{
	I_NetPumpSteam();

	int msgSize = 0;
	uint64_t fromIdentity = 0;
	bool peerLost = false;
	if (UseUDP)
	{
		peerLost = ReceiveUDP(msgSize, fromIdentity) == EUDPResult::PeerLost;
	}
	else
	{
		SteamNetworkingMessage_t *message = nullptr;
		const int messages = SteamNetworkingMessages()->ReceiveMessagesOnChannel(0, &message, 1);
		if (messages > 0 && message != nullptr)
		{
			const CSteamID fromSteamID = message->m_identityPeer.GetSteamID();
			fromIdentity = fromSteamID.ConvertToUint64();
			RememberSteamSession(fromIdentity);
			if (message->m_cbSize > 0 && static_cast<size_t>(message->m_cbSize) <= sizeof(TransmitBuffer))
			{
				msgSize = message->m_cbSize;
				memcpy(TransmitBuffer, message->m_pData, msgSize);
			}
			message->Release();
		}
	}

	int client = FindClient(fromIdentity);
	// A guest still trying to join keeps retrying since the host might not be up yet.
	if (peerLost && client >= 0 && consoleplayer != -1)
	{
		// The remote node aborted unexpectedly, so pretend it sent an exit packet. If it was the host,
		// just consider the game too bricked to continue since the host has to determine the new host properly.
		if (client == Net_Arbitrator)
			I_NetError("Host unexpectedly disconnected");

		NetBuffer[0]    = NCMD_DISCONNECT;
		NetBufferLength = 1u;
		RemoteClient    = client;
		if (from != nullptr)
			*from = fromIdentity;
		return;
	}

	if (msgSize > 0 && msgSize < MIN_MSGLEN)
	{
		msgSize = 0;
		client  = -1;
	}

	if (msgSize > 0)
	{
		// TArray<uint8_t> b64 = base64_encode(TransmitBuffer, msgSize);
		// Printf("Recieving packet with contents \"%s\" from client %llu\n", (const char *)b64.Data(),
		//        fromSteamID.ConvertToUint64());

		const uint8_t *dataStart = &TransmitBuffer[4];
		const auto type = GetPacketType(*dataStart);
		if (client == -1 && type != NCMD_CONNECT)
		{
			msgSize = 0;
		}
		else if (client == -1 && bGameStarted)
		{
			NetBuffer[0] = NCMD_CONNECT;
			NetBuffer[1] = PRE_IN_PROGRESS;
			NetBufferLength = 2u;
			SendPacket(fromIdentity);
			msgSize = 0;
		}
		else
		{
			const uint32_t check = type == NCMD_CONNECT ? CalcCRC32(dataStart, msgSize - 4) : AddCRC32(CalcCRC32(dataStart, msgSize - 4), GameID, std::extent_v<decltype(GameID)>);
			const uint32_t crc = (TransmitBuffer[0] << 24) | (TransmitBuffer[1] << 16) | (TransmitBuffer[2] << 8) | TransmitBuffer[3];
			if (check != crc)
			{
				DPrintf(DMSG_NOTIFY, "Checksum on packet failed: expected %u, got %u", check, crc);
				client  = -1;
				msgSize = 0;
			}
			else
			{
				NetBuffer[0] = (*dataStart & ~NCMD_FLAG_COMPRESSED);
				if (GetPacketFlags(*dataStart) & NCMD_FLAG_COMPRESSED)
				{
					uLongf size = MAX_MSGLEN - 1;
					int    err  = uncompress(NetBuffer + 1, &size, dataStart + 1, msgSize - 5);
					if (err != Z_OK)
					{
						Printf("Net decompression failed (zlib error %s)\n", M_ZLibError(err).GetChars());
						client  = -1;
						msgSize = 0;
					}
					else
					{
						msgSize = size + 1;
					}
				}
				else
				{
					msgSize -= 4;
					memcpy(NetBuffer + 1, dataStart + 1, msgSize - 1);
				}
			}
		}
	}
	else
	{
		client = -1;
		msgSize = 0;
	}

	RemoteClient    = client;
	NetBufferLength = max<int>(msgSize, 0);
	if (from != nullptr)
		*from = fromIdentity;
}

void I_NetPumpSteam()
{
	if (steam_enabled && !UseUDP)
		SteamAPI_RunCallbacks();
}

void I_NetCmd(ENetCommand cmd)
{
	if (cmd == CMD_SEND)
	{
		if (RemoteClient >= 0)
			SendPacket(Connected[RemoteClient].SteamID);
	}
	else if (cmd == CMD_GET)
	{
		GetPacket();
	}
}

static void SetClientAck(size_t client, size_t from, bool add)
{
	const uint64_t bit = (uint64_t)1u << from;
	if (add)
		Connected[client].InfoAck |= bit;
	else
		Connected[client].InfoAck &= ~bit;
}

static bool ClientGotAck(size_t client, size_t from)
{
	return (Connected[client].InfoAck & ((uint64_t)1u << from));
}

static bool GetConnection(uint64_t &from)
{
	GetPacket(&from);
	return NetBufferLength > 0;
}

static void RejectConnection(uint64_t to, ENetConnectType reason)
{
	NetBuffer[0] = NCMD_CONNECT;
	NetBuffer[1] = reason;
	NetBufferLength = 2u;

	SendPacket(to);
}

static void SendVerificationError(uint64_t toSteamID, const FVerificationError &error)
{
	NetBuffer[0] = NCMD_CONNECT;
	NetBuffer[1] = PRE_VERIFICATION_ERROR;
	NetBuffer[2] = error.Error;
	if (error.Error == FVerificationError::VE_ENGINE)
	{
		NetBuffer[3]    = error.Major;
		NetBuffer[4]    = error.Minor;
		NetBuffer[5]    = error.Revision;
		NetBuffer[6]    = error.NetMajor;
		NetBuffer[7]    = error.NetMinor;
		NetBuffer[8]    = error.NetRevision;
		NetBufferLength = 9u;
	}
	else
	{
		const TArray<FString> *ar = nullptr;
		if (error.Error == FVerificationError::VE_FILE_UNKNOWN)
			ar = &error.UnknownFiles;
		else if (error.Error == FVerificationError::VE_FILE_ORDER)
			ar = &error.ExpectedOrder;
		else if (error.Error == FVerificationError::VE_FILE_MISSING)
			ar = &error.MissingFiles;

		NetBuffer[3] = (ar->Size() >> 24);
		NetBuffer[4] = (ar->Size() >> 16);
		NetBuffer[5] = (ar->Size() >> 8);
		NetBuffer[6] = ar->Size();
		size_t i     = 7u;
		for (auto &file : *ar)
		{
			memcpy(&NetBuffer[i], file.GetChars(), file.Len() + 1u);
			i += file.Len() + 1u;
		}
		NetBufferLength = i;
	}

	SendPacket(toSteamID);
}

static void AddClientConnection(uint64_t fromSteamID, int client)
{
	Connected[client].Status  = CSTAT_CONNECTING;
	Connected[client].SteamID = fromSteamID;
	NetworkClients += client;
	I_NetLog("Client %u joined the lobby", client);
	I_NetClientUpdated(client);

	// Make sure any ready clients are marked as needing the new client's info.
	for (int i = 1; i < MaxClients; ++i)
	{
		if (Connected[i].Status == CSTAT_READY)
		{
			Connected[i].Status = CSTAT_WAITING;
			I_NetClientUpdated(i);
		}
	}
}

static void RemoveClientConnection(int client)
{
	I_NetClientDisconnected(client);
	CloseSteamSession(Connected[client].SteamID);
	I_ClearClient(client);
	NetworkClients -= client;
	I_NetLog("Client %u left the lobby", client);

	// Let everyone else know the user left as well.
	NetBuffer[0] = NCMD_CONNECT;
	NetBuffer[1] = PRE_DISCONNECT;
	NetBuffer[2] = client;
	NetBufferLength = 3u;

	for (int i = 1; i < MaxClients; ++i)
	{
		if (Connected[i].Status == CSTAT_NONE)
			continue;

		SetClientAck(i, client, false);
		for (int i = 0; i < 4; ++i)
			SendPacket(Connected[i].SteamID);
	}
}

void HandleIncomingConnection()
{
	if (consoleplayer != Net_Arbitrator || RemoteClient == -1)
		return;

	if (Connected[RemoteClient].Status == CSTAT_READY)
	{
		NetBuffer[0] = NCMD_CONNECT;
		NetBuffer[1] = PRE_GO;
		NetBufferLength = 2u;
		SendPacket(Connected[RemoteClient].SteamID);
	}
}

static bool SkipFileVerification = false;
static bool Host_CheckForConnections(void *connected)
{
	const bool forceStarting    = I_ShouldStartNetGame();
	const bool hasPassword      = strlen(net_password) > 0;
	int       *connectedPlayers = (int *)connected;

	TArray<int> toBoot = {};
	I_GetKickClients(toBoot);
	for (auto client : toBoot)
	{
		if (client <= 0 || Connected[client].Status == CSTAT_NONE)
			continue;

		uint64_t booted = Connected[client].SteamID;

		RemoveClientConnection(client);
		--*connectedPlayers;
		I_NetUpdatePlayers(*connectedPlayers, MaxClients);

		RejectConnection(booted, PRE_KICKED);
	}

	I_GetBanClients(toBoot);
	for (auto client : toBoot)
	{
		if (client <= 0 || Connected[client].Status == CSTAT_NONE)
			continue;

		uint64_t booted = Connected[client].SteamID;
		BannedConnections.Push(booted);

		RemoveClientConnection(client);
		--*connectedPlayers;
		I_NetUpdatePlayers(*connectedPlayers, MaxClients);

		RejectConnection(booted, PRE_BANNED);
	}

	uint64_t from;
	while (GetConnection(from))
	{
		const auto type = GetPacketType(NetBuffer[0]);
		if (type == NCMD_DISCONNECT)
		{
			if (RemoteClient >= 0)
			{
				RemoveClientConnection(RemoteClient);
				--*connectedPlayers;
				I_NetUpdatePlayers(*connectedPlayers, MaxClients);
			}

			continue;
		}

		if (type != NCMD_CONNECT)
			continue;

		if (NetBuffer[1] == PRE_CONNECT)
		{
			if (RemoteClient >= 0)
				continue;

			uint8_t           *engineInfo     = &NetBuffer[2];
			size_t             passwordOffset = 0u;
			size_t             banned         = 0u;
			FVerificationError error          = {};
			for (; banned < BannedConnections.Size(); ++banned)
			{
				if (BannedConnections[banned] == from)
					break;
			}

			if (banned < BannedConnections.Size())
			{
				RejectConnection(from, PRE_BANNED);
			}
			else if ((error = Net_VerifyEngine(engineInfo, passwordOffset)).Error != FVerificationError::VE_NONE &&
			         (error.Error == FVerificationError::VE_ENGINE || !SkipFileVerification))
			{
				SendVerificationError(from, error);
			}
			else if (*connectedPlayers >= MaxClients)
			{
				RejectConnection(from, PRE_FULL);
			}
			else if (forceStarting)
			{
				RejectConnection(from, PRE_IN_PROGRESS);
			}
			else if (hasPassword && strcmp(net_password, (const char *)&NetBuffer[2u + passwordOffset]))
			{
				RejectConnection(from, PRE_WRONG_PASSWORD);
			}
			else
			{
				int free = 1;
				for (; free < MaxClients; ++free)
				{
					if (Connected[free].Status == CSTAT_NONE)
						break;
				}

				AddClientConnection(from, free);
				++*connectedPlayers;
				I_NetUpdatePlayers(*connectedPlayers, MaxClients);
			}
		}
		else if (RemoteClient < 0)
		{
			// Everything else is only valid from clients that are already in the lobby.
			continue;
		}
		else if (NetBuffer[1] == PRE_USER_INFO)
		{
			if (Connected[RemoteClient].Status == CSTAT_CONNECTING)
			{
				TArrayView<uint8_t> stream = TArrayView(&NetBuffer[2], MAX_MSGLEN - 2);
				Net_ReadUserInfo(RemoteClient, stream);
				Connected[RemoteClient].Status = CSTAT_WAITING;
				I_NetClientConnected(RemoteClient, 16u);
			}
		}
		else if (NetBuffer[1] == PRE_USER_INFO_ACK)
		{
			SetClientAck(RemoteClient, NetBuffer[2], true);
		}
		else if (NetBuffer[1] == PRE_GAME_INFO_ACK)
		{
			Connected[RemoteClient].bHasGameInfo = true;
		}
	}

	const size_t addrSize = sizeof(uint64_t);
	bool ready = true;
	NetBuffer[0] = NCMD_CONNECT;
	for (int client = 1; client < MaxClients; ++client)
	{
		auto &con = Connected[client];
		// If we're starting before the lobby is full, only check against connected clients.
		if (con.Status != CSTAT_READY && (!forceStarting || con.Status != CSTAT_NONE))
			ready = false;

		if (con.Status == CSTAT_CONNECTING)
		{
			NetBuffer[1]    = PRE_CONNECT_ACK;
			NetBuffer[2]    = client;
			NetBuffer[3]    = *connectedPlayers;
			NetBuffer[4]    = MaxClients;
			NetBufferLength = 5u;
			SendPacket(con.SteamID);
		}
		else if (con.Status == CSTAT_WAITING)
		{
			bool clientReady = true;
			if (!ClientGotAck(client, client))
			{
				NetBuffer[1]    = PRE_USER_INFO_ACK;
				NetBufferLength = 2u;
				SendPacket(con.SteamID);
				clientReady = false;
			}

			if (!con.bHasGameInfo)
			{
				NetBuffer[1] = PRE_GAME_INFO;
				NetBuffer[2] = TicDup;
				memcpy(&NetBuffer[3], GameID, 8);
				NetBufferLength = 11u;

				TArrayView<uint8_t> stream =
					TArrayView(&NetBuffer[NetBufferLength], static_cast<uint32_t>(MAX_MSGLEN - NetBufferLength));
				Net_SetGameInfo(stream);
				NetBufferLength += stream.Data() - &NetBuffer[NetBufferLength];
				SendPacket(con.SteamID);
				clientReady = false;
			}

			NetBuffer[1] = PRE_USER_INFO;
			for (int i = 0; i < MaxClients; ++i)
			{
				if (i == client || Connected[i].Status == CSTAT_NONE)
					continue;

				if (!ClientGotAck(client, i))
				{
					if (Connected[i].Status >= CSTAT_WAITING)
					{
						NetBuffer[2]    = uint8_t(i);
						NetBufferLength = 3u;
						// Client will already have the host connection information.
						if (i > 0)
						{
							memcpy(&NetBuffer[NetBufferLength], &Connected[i].SteamID, addrSize);
							NetBufferLength += addrSize;
						}

						TArrayView<uint8_t> stream = TArrayView(&NetBuffer[NetBufferLength],
						                                        static_cast<uint32_t>(MAX_MSGLEN - NetBufferLength));
						Net_SetUserInfo(i, stream);
						NetBufferLength += stream.Data() - &NetBuffer[NetBufferLength];
						SendPacket(con.SteamID);
					}
					clientReady = false;
				}
			}

			if (clientReady)
			{
				con.Status = CSTAT_READY;
				I_NetClientUpdated(client);
			}
		}
		else if (con.Status == CSTAT_READY)
		{
			NetBuffer[1]    = PRE_HEARTBEAT;
			NetBuffer[2]    = *connectedPlayers;
			NetBuffer[3]    = MaxClients;
			NetBufferLength = 4u;
			SendPacket(con.SteamID);
		}
	}

	return ready && (*connectedPlayers >= MaxClients || forceStarting);
}

static void SendAbort()
{
	NetBuffer[0] = NCMD_DISCONNECT;
	NetBufferLength = 1u;

	if (consoleplayer == 0)
	{
		for (int client = 1; client < MaxClients; ++client)
		{
			if (Connected[client].Status != CSTAT_NONE)
				SendPacket(Connected[client].SteamID);
		}
	}
	else
	{
		SendPacket(Connected[0].SteamID);
	}
}

static bool HostGame(int arg)
{
	if (arg >= Args->NumArgs() || !(MaxClients = atoi(Args->GetArg(arg))))
	{ // No player count specified, assume 2
		MaxClients = 2u;
	}

	if ((unsigned)MaxClients > MAXPLAYERS)
		I_FatalError("Cannot host a game with %u players. The limit is currently %u", MaxClients, MAXPLAYERS);

	GenerateGameID();
	NetworkClients += 0;
	Connected[consoleplayer].Status = CSTAT_READY;
	Net_SetupUserInfo();

	// If only 1 player, don't bother starting the network
	if (MaxClients == 1)
	{
		TicDup      = 1u;
		multiplayer = true;
		return true;
	}

	StartNetwork(false);

	// Not in start network cos its used for join
	if (!UseUDP)
		SteamMatchmaking()->CreateLobby(k_ELobbyTypePublic, MaxClients);

	I_NetInit("Waiting for other players...", true);
	I_NetUpdatePlayers(1, MaxClients);
	I_NetClientConnected(0u, 16u);

	// Wait for the lobby to be full.
	int connectedPlayers = 1;
	// TODO: This is a really bad solution, but this will be getting removed after -optfile
	// can properly handle unverified files, so it will do for now.
	SkipFileVerification = Args->CheckParm(FArg_noverification);
	if (!I_NetLoop(Host_CheckForConnections, (void *)&connectedPlayers))
	{
		SendAbort();
		throw CExitEvent(0);
	}

	// Now go
	I_NetMessage("Starting game");
	I_NetDone();

	// If the player force started with only themselves in the lobby, start the game
	// immediately.
	if (connectedPlayers == 1)
	{
		CloseNetwork();
		MaxClients = 1;
		TicDup     = 1u;
		return true;
	}

	I_NetLog("Go");

	NetBuffer[0] = NCMD_CONNECT;
	NetBuffer[1] = PRE_GO;
	NetBufferLength = 2u;
	for (size_t client = 1u; client < (size_t)MaxClients; ++client)
	{
		if (Connected[client].Status != CSTAT_NONE)
			SendPacket(Connected[client].SteamID);
	}

	I_NetLog("Total players: %d", connectedPlayers);

	return true;
}

static FString ReadVerificationError(TArrayView<uint8_t> stream)
{
	if (stream[0] == FVerificationError::VE_ENGINE)
	{
		return FStringf("Engine mismatch: host expected %d.%d.%d, got %d.%d.%d", stream[1], stream[2], stream[3],
		                stream[4], stream[5], stream[6]);
	}

	TMap<FString, FString> files = {};
	for (int i = 0; i < fileSystem.GetNumWads(); ++i)
	{
		if (!fileSystem.IsOptionalResource(i))
		{
			const FString crc  = fileSystem.GetResourceHash(i);
			FString       name = fileSystem.GetResourceFileName(i);
			FixPathSeperator(name);
			auto a     = name.Split('/', FString::TOK_SKIPEMPTY);
			files[crc] = a.Last();
		}
	}

	const size_t size   = (stream[1] << 24) | (stream[2] << 16) | (stream[3] << 8) | stream[4];
	size_t       offset = 5;
	if (stream[0] == FVerificationError::VE_FILE_UNKNOWN)
	{
		FString er = "Host found unknown files:";
		for (size_t i = 0; i < size; ++i)
		{
			const FString crc = (const char *)&stream[offset];
			offset += crc.Len() + 1u;
			auto file = files.CheckKey(crc);
			if (file != nullptr)
				er.AppendFormat("\n* %s", file->GetChars());
			else
				er.AppendFormat("\n* <? Unknown file ?>");
		}
		return er;
	}
	else if (stream[0] == FVerificationError::VE_FILE_ORDER)
	{
		FString er = "Wrong file order. Expected:";
		for (size_t i = 0; i < size; ++i)
		{
			const FString crc = (const char *)&stream[offset];
			offset += crc.Len() + 1u;
			auto file = files.CheckKey(crc);
			if (file != nullptr)
				er.AppendFormat("\n* %s", file->GetChars());
			else
				er.AppendFormat("\n* <? Unknown file ?>");
		}
		return er;
	}
	else if (stream[0] == FVerificationError::VE_FILE_MISSING)
	{
		FString er = "Host was expecting missing files:";
		for (size_t i = 0; i < size; ++i)
		{
			const FString file = (const char *)&stream[offset];
			er.AppendFormat("\n* %s", file.GetChars());
			offset += file.Len() + 1u;
		}
		return er;
	}

	return "Unknown error";
}

static bool Guest_ContactHost(void *unused)
{
	// Listen for a reply.
	const size_t addrSize = sizeof(uint64_t);
	uint64_t     from;
	while (GetConnection(from))
	{
		if (RemoteClient != 0)
			continue;

		const auto type = GetPacketType(NetBuffer[0]);
		if (type == NCMD_DISCONNECT)
			I_NetError("The host cancelled the game");

		if (type != NCMD_CONNECT)
			continue;

		if (NetBuffer[1] == PRE_HEARTBEAT)
		{
			MaxClients = NetBuffer[3];
			I_NetUpdatePlayers(NetBuffer[2], MaxClients);
		}
		else if (NetBuffer[1] == PRE_DISCONNECT)
		{
			I_ClearClient(NetBuffer[2]);
			NetworkClients -= NetBuffer[2];
			SetClientAck(consoleplayer, NetBuffer[2], false);
			I_NetClientDisconnected(NetBuffer[2]);
		}
		else if (NetBuffer[1] == PRE_FULL)
		{
			I_NetError("The game is full");
		}
		else if (NetBuffer[1] == PRE_IN_PROGRESS)
		{
			I_NetError("The game has already started");
		}
		else if (NetBuffer[1] == PRE_WRONG_PASSWORD)
		{
			I_NetError("Invalid password");
		}
		else if (NetBuffer[1] == PRE_VERIFICATION_ERROR)
		{
			I_NetError(ReadVerificationError(TArrayView{&NetBuffer[2], (unsigned)(NetBufferLength - 2u)}).GetChars());
		}
		else if (NetBuffer[1] == PRE_KICKED)
		{
			I_NetError("You have been kicked from the game");
		}
		else if (NetBuffer[1] == PRE_BANNED)
		{
			I_NetError("You have been banned from the game");
		}
		else if (NetBuffer[1] == PRE_CONNECT_ACK)
		{
			if (consoleplayer == -1)
			{
				NetworkClients += 0;
				Connected[0].Status = CSTAT_WAITING;
				I_NetClientUpdated(0);

				consoleplayer = NetBuffer[2];
				NetworkClients += consoleplayer;
				Connected[consoleplayer].Status = CSTAT_CONNECTING;
				Net_SetupUserInfo();

				MaxClients = NetBuffer[4];
				I_NetMessage("Sending game information");
				I_NetUpdatePlayers(NetBuffer[3], MaxClients);
				I_NetClientConnected(consoleplayer, 16u);
			}
		}
		else if (NetBuffer[1] == PRE_USER_INFO_ACK)
		{
			// The host will only ever send us this to confirm they've gotten our data.
			SetClientAck(consoleplayer, consoleplayer, true);
			if (Connected[consoleplayer].Status == CSTAT_CONNECTING)
			{
				Connected[consoleplayer].Status = CSTAT_WAITING;
				I_NetClientUpdated(consoleplayer);
				I_NetMessage("Waiting for game to start");
			}

			NetBuffer[0] = NCMD_CONNECT;
			NetBuffer[1] = PRE_USER_INFO_ACK;
			NetBuffer[2] = consoleplayer;
			NetBufferLength = 3u;
			SendPacket(from);
		}
		else if (NetBuffer[1] == PRE_GAME_INFO)
		{
			if (!Connected[consoleplayer].bHasGameInfo)
			{
				TicDup = clamp<int>(NetBuffer[2], 1, MAXTICDUP);
				memcpy(GameID, &NetBuffer[3], 8);
				TArrayView<uint8_t> stream = TArrayView(&NetBuffer[11], MAX_MSGLEN - 11);
				Net_ReadGameInfo(stream);
				Connected[consoleplayer].bHasGameInfo = true;
			}

			NetBuffer[0] = NCMD_CONNECT;
			NetBuffer[1] = PRE_GAME_INFO_ACK;
			NetBufferLength = 2u;
			SendPacket(from);
		}
		else if (NetBuffer[1] == PRE_USER_INFO)
		{
			const int c = NetBuffer[2];
			if (!ClientGotAck(consoleplayer, c))
			{
				NetworkClients += c;
				size_t byte = 3u;
				if (c > 0)
				{
					Connected[c].Status = CSTAT_WAITING;
					memcpy(&Connected[c].SteamID, &NetBuffer[byte], addrSize);
					byte += addrSize;
				}
				else
				{
					Connected[c].Status = CSTAT_READY;
				}
				TArrayView<uint8_t> stream = TArrayView(&NetBuffer[byte], static_cast<unsigned>(MAX_MSGLEN - byte));
				Net_ReadUserInfo(c, stream);
				SetClientAck(consoleplayer, c, true);

				I_NetClientConnected(c, 16u);
			}

			NetBuffer[0] = NCMD_CONNECT;
			NetBuffer[1] = PRE_USER_INFO_ACK;
			NetBuffer[2] = c;
			NetBufferLength = 3u;
			SendPacket(from);
		}
		else if (NetBuffer[1] == PRE_GO)
		{
			I_NetMessage("Starting game");
			I_NetLog("Received GO");
			return true;
		}
	}

	NetBuffer[0] = NCMD_CONNECT;
	if (consoleplayer == -1)
	{
		NetBuffer[1]            = PRE_CONNECT;
		uint8_t     *engineInfo = &NetBuffer[2];
		const size_t end        = 2u + Net_SetEngineInfo(engineInfo);
		const size_t passSize   = strlen(net_password) + 1;
		memcpy(&NetBuffer[end], net_password, passSize);
		NetBufferLength = end + passSize;
		SendPacket(Connected[0].SteamID);
	}
	else
	{
		auto &con = Connected[consoleplayer];
		if (con.Status == CSTAT_CONNECTING)
		{
			NetBuffer[1]    = PRE_USER_INFO;
			NetBufferLength = 2u;

			TArrayView<uint8_t> stream =
				TArrayView(&NetBuffer[NetBufferLength], static_cast<unsigned>(MAX_MSGLEN - NetBufferLength));
			Net_SetUserInfo(consoleplayer, stream);
			NetBufferLength += stream.Data() - &NetBuffer[NetBufferLength];
			SendPacket(Connected[0].SteamID);
		}
		else if (con.Status == CSTAT_WAITING)
		{
			NetBuffer[1]    = PRE_HEARTBEAT;
			NetBufferLength = 2u;
			SendPacket(Connected[0].SteamID);
		}
	}

	return false;
}

static bool JoinGame(int arg)
{
	if (arg >= Args->NumArgs() || Args->GetArg(arg)[0] == '-' || Args->GetArg(arg)[0] == '+')
	{
		I_FatalError("You need to specify the host machine's address");
	}

	consoleplayer = -1;
	StartNetwork(true);

	// Host is always client 0.
	if (UseUDP)
		Connected[0].SteamID = BuildAddress(Args->GetArg(arg));
	else
		Connected[0].SteamID = std::stoull(Args->GetArg(arg));
	Connected[0].Status  = CSTAT_CONNECTING;

	I_NetInit("Contacting host...", false);
	I_NetUpdatePlayers(0u, MaxClients);
	I_NetClientUpdated(0);

	if (!I_NetLoop(Guest_ContactHost, nullptr))
	{
		SendAbort();
		throw CExitEvent(0);
	}

	for (int i = 1u; i < MaxClients; ++i)
	{
		if (Connected[i].Status != CSTAT_NONE)
			Connected[i].Status = CSTAT_READY;
	}

	I_NetLog("Total players: %u", MaxClients);
	I_NetDone();

	return true;
}

//
// I_InitNetwork
//
bool I_InitNetwork()
{
	// set up for network
	const char *mode = Args->CheckValue(FArg_netmode);
	UseUDP = !steam_enabled;
	if (mode != nullptr)
	{
		if (!stricmp(mode, "udp") || !stricmp(mode, "classic"))
			UseUDP = true;
		else if (!stricmp(mode, "steam"))
		{
			if (!steam_enabled)
				I_FatalError("Steam networking was selected, but Steam is unavailable");
			UseUDP = false;
		}
		else
			I_FatalError("Unknown network mode '%s' (expected 'steam' or 'udp')", mode);
	}

	const char *v = Args->CheckValue(FArg_dup);
	if (v != nullptr)
		TicDup = clamp<int>(atoi(v), 1, MAXTICDUP);

	v = Args->CheckValue(FArg_port);
	if (v != nullptr)
	{
		GamePort = atoi(v);
		Printf("Using alternate port %d\n", GamePort);
	}

	// net_password = Args->CheckValue(FArg_password);

	// parse network game options,
	//		player 1: -host <numplayers>
	//		player x: -join <player 1's address>
	int arg = -1;
	if ((arg = Args->CheckParm(FArg_host)))
	{
		if (!HostGame(arg + 1))
			return false;
	}
	else if ((arg = Args->CheckParm(FArg_join)))
	{
		if (!JoinGame(arg + 1))
			return false;
	}
	else
	{
		// single player game
		GenerateGameID();
		TicDup = 1;
		NetworkClients += 0;
		Connected[0].Status = CSTAT_READY;
		Net_SetupUserInfo();
	}

	bGameStarted = true;
	return true;
}

// #ifdef _WIN32
// const char *neterror()
// {
// 	static char neterr[16];
// 	int         code;

// 	switch (code = WSAGetLastError())
// 	{
// 	case WSAEACCES:
// 		return "EACCES";
// 	case WSAEADDRINUSE:
// 		return "EADDRINUSE";
// 	case WSAEADDRNOTAVAIL:
// 		return "EADDRNOTAVAIL";
// 	case WSAEAFNOSUPPORT:
// 		return "EAFNOSUPPORT";
// 	case WSAEALREADY:
// 		return "EALREADY";
// 	case WSAECONNABORTED:
// 		return "ECONNABORTED";
// 	case WSAECONNREFUSED:
// 		return "ECONNREFUSED";
// 	case WSAECONNRESET:
// 		return "ECONNRESET";
// 	case WSAEDESTADDRREQ:
// 		return "EDESTADDRREQ";
// 	case WSAEFAULT:
// 		return "EFAULT";
// 	case WSAEHOSTDOWN:
// 		return "EHOSTDOWN";
// 	case WSAEHOSTUNREACH:
// 		return "EHOSTUNREACH";
// 	case WSAEINPROGRESS:
// 		return "EINPROGRESS";
// 	case WSAEINTR:
// 		return "EINTR";
// 	case WSAEINVAL:
// 		return "EINVAL";
// 	case WSAEISCONN:
// 		return "EISCONN";
// 	case WSAEMFILE:
// 		return "EMFILE";
// 	case WSAEMSGSIZE:
// 		return "EMSGSIZE";
// 	case WSAENETDOWN:
// 		return "ENETDOWN";
// 	case WSAENETRESET:
// 		return "ENETRESET";
// 	case WSAENETUNREACH:
// 		return "ENETUNREACH";
// 	case WSAENOBUFS:
// 		return "ENOBUFS";
// 	case WSAENOPROTOOPT:
// 		return "ENOPROTOOPT";
// 	case WSAENOTCONN:
// 		return "ENOTCONN";
// 	case WSAENOTSOCK:
// 		return "ENOTSOCK";
// 	case WSAEOPNOTSUPP:
// 		return "EOPNOTSUPP";
// 	case WSAEPFNOSUPPORT:
// 		return "EPFNOSUPPORT";
// 	case WSAEPROCLIM:
// 		return "EPROCLIM";
// 	case WSAEPROTONOSUPPORT:
// 		return "EPROTONOSUPPORT";
// 	case WSAEPROTOTYPE:
// 		return "EPROTOTYPE";
// 	case WSAESHUTDOWN:
// 		return "ESHUTDOWN";
// 	case WSAESOCKTNOSUPPORT:
// 		return "ESOCKTNOSUPPORT";
// 	case WSAETIMEDOUT:
// 		return "ETIMEDOUT";
// 	case WSAEWOULDBLOCK:
// 		return "EWOULDBLOCK";
// 	case WSAHOST_NOT_FOUND:
// 		return "HOST_NOT_FOUND";
// 	case WSANOTINITIALISED:
// 		return "NOTINITIALISED";
// 	case WSANO_DATA:
// 		return "NO_DATA";
// 	case WSANO_RECOVERY:
// 		return "NO_RECOVERY";
// 	case WSASYSNOTREADY:
// 		return "SYSNOTREADY";
// 	case WSATRY_AGAIN:
// 		return "TRY_AGAIN";
// 	case WSAVERNOTSUPPORTED:
// 		return "VERNOTSUPPORTED";
// 	case WSAEDISCON:
// 		return "EDISCON";

// 	default:
// 		mysnprintf(neterr, countof(neterr), "%d", code);
// 		return neterr;
// 	}
// }
// #endif

class CallbackHandler
{
  private:
	STEAM_CALLBACK(CallbackHandler, OnLobbyCreated, LobbyCreated_t);
	STEAM_CALLBACK(CallbackHandler, OnMessagesSessionRequest, SteamNetworkingMessagesSessionRequest_t);
};

CallbackHandler handler;

void CallbackHandler::OnLobbyCreated(LobbyCreated_t *cb)
{
	CurrentLobby.SetFromUint64(cb->m_ulSteamIDLobby);
	uint64_t steamID = SteamUser()->GetSteamID().ConvertToUint64();
	char     ownerID[32];
#ifdef _WIN32
	snprintf(ownerID, 32, "%I64u", steamID);
#else
	snprintf(ownerID, 32, "%llu", static_cast<unsigned long long>(steamID));
#endif
	Printf("Started a steam lobby with id: %llu\n", static_cast<unsigned long long>(cb->m_ulSteamIDLobby));
	Printf("Passing my steam id: %llu\n", static_cast<unsigned long long>(steamID));
	SteamMatchmaking()->SetLobbyData(cb->m_ulSteamIDLobby, "owner_id", ownerID);
	SteamMatchmaking()->SetLobbyData(cb->m_ulSteamIDLobby, "amydoomowner", SteamFriends()->GetPersonaName());
	SteamMatchmaking()->SetLobbyData(cb->m_ulSteamIDLobby, "amygameid", "sunlessstrike");
}

void CallbackHandler::OnMessagesSessionRequest(SteamNetworkingMessagesSessionRequest_t *cb)
{
	RememberSteamSession(cb->m_identityRemote.GetSteamID().ConvertToUint64());
	SteamNetworkingMessages()->AcceptSessionWithUser(cb->m_identityRemote);
}