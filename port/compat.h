#pragma once
// compat.h: force-included into every game file (-include). Maps the MSVC-isms the
// decompiled code uses onto GCC/newlib.
#define __int64 long long
#define __declspec(x)
#define _strnicmp strncasecmp
#define _stricmp strcasecmp
#include <strings.h>
#include <stdbool.h>

// port/n3ds.c: the 3DS on-screen keyboard for the game's text boxes. Opens by itself when
// `field` (any pointer that identifies the box) first gets focus, and again on X. Returns
// true when `buf` (max `len` characters) has been replaced with what was typed.
bool PortTextEntry(char *buf, int len, int masked, const void *field);
