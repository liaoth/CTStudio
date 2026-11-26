#pragma once

#if defined(_WIN32)
#  if defined(WORKBENCH_CORE_BUILD)
#    define WORKBENCH_CORE_API __declspec(dllexport)
#  else
#    define WORKBENCH_CORE_API __declspec(dllimport)
#  endif
#  if defined(WORKBENCH_WIDGETS_BUILD)
#    define WORKBENCH_WIDGETS_API __declspec(dllexport)
#  else
#    define WORKBENCH_WIDGETS_API __declspec(dllimport)
#  endif
#else
#  define WORKBENCH_CORE_API
#  define WORKBENCH_WIDGETS_API
#endif
