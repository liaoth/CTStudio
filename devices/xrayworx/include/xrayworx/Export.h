#pragma once

#if defined(XRAYWORX_STATIC)
#define XRAYWORX_API
#elif defined(XRAYWORX_BUILD)
#define XRAYWORX_API __declspec(dllexport)
#else
#define XRAYWORX_API __declspec(dllimport)
#endif
