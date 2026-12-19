// Expensive diagnostics are available only in explicitly enabled diagnostic builds.
#pragma once
#include <stdlib.h>
#ifndef DC_DIAGNOSTICS
#define DC_DIAGNOSTICS 0
#endif
#if DC_DIAGNOSTICS
#define DC_DIAGNOSTIC_ENV(name) getenv(name)
#else
#define DC_DIAGNOSTIC_ENV(name) ((char*)0)
#endif
