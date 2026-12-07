// Mínima capa de portabilidad Winsock / BSD sockets.
#pragma once

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET socket_t;
#define PC_INVALID_SOCKET INVALID_SOCKET
inline void pc_close(socket_t s)
{
	closesocket(s);
}
#define PC_SEND_FLAGS 0
#else
#define PC_SEND_FLAGS MSG_NOSIGNAL
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int socket_t;
#define PC_INVALID_SOCKET (-1)
inline void pc_close(socket_t s)
{
	close(s);
}
#endif
