#pragma once
#if defined(VAREX4343HE_STATIC)
#define VAREX4343HE_API
#elif defined(VAREX4343HE_BUILD)
#define VAREX4343HE_API __declspec(dllexport)
#else
#define VAREX4343HE_API __declspec(dllimport)
#endif
