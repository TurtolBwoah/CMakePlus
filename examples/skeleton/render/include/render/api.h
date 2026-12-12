#pragma once

// Symbol visibility for the render shared library.
#if defined(_WIN32)
#  if defined(RENDER_BUILDING)
#    define RENDER_API __declspec(dllexport)
#  else
#    define RENDER_API __declspec(dllimport)
#  endif
#else
#  define RENDER_API __attribute__((visibility("default")))
#endif
