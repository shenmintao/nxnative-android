/* Freestanding desktop helper: the NDK host clang needs no Windows SDK or CRT. */
#pragma once
#include <stddef.h>
char *getenv(const char *);
