#pragma once
#include "winsock2.h"
inline int inet_pton(int, const char*, void*) { return 1; }
