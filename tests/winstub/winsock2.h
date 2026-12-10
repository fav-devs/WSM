#pragma once
#include "windows.h"
typedef uintptr_t SOCKET;
#define INVALID_SOCKET ((SOCKET)~0)
#define AF_INET 2
#define SOCK_STREAM 1
#define IPPROTO_TCP 6
#define SOL_SOCKET 0xffff
#define SO_RCVTIMEO 0x1006
#define SD_SEND 1
struct in_addr { unsigned long s_addr; };
struct sockaddr { unsigned short sa_family; char sa_data[14]; };
struct sockaddr_in { short sin_family; unsigned short sin_port; in_addr sin_addr; char sin_zero[8]; };
inline SOCKET socket(int, int, int) { return INVALID_SOCKET; }
inline int connect(SOCKET, const sockaddr*, int) { return -1; }
inline int send(SOCKET, const char*, int, int) { return -1; }
inline int recv(SOCKET, char*, int, int) { return 0; }
inline int closesocket(SOCKET) { return 0; }
inline int shutdown(SOCKET, int) { return 0; }
inline int setsockopt(SOCKET, int, int, const char*, int) { return 0; }
inline unsigned short htons(unsigned short v) { return v; }
struct WSADATA { WORD wVersion; };
inline int WSAStartup(WORD, WSADATA*) { return 0; }
inline int WSACleanup() { return 0; }
