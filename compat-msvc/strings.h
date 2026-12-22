// MSVC host-test shim: MinGW's <strings.h> for the few BSD string compares the core uses.
#pragma once

#include <string.h>

#ifndef strcasecmp
#define strcasecmp _stricmp
#endif
#ifndef strncasecmp
#define strncasecmp _strnicmp
#endif
