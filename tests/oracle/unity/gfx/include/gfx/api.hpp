#pragma once
#if defined(_WIN32)
#  if defined(GFX_BUILDING)
#    define GFX_API __declspec(dllexport)
#  else
#    define GFX_API __declspec(dllimport)
#  endif
#else
#  define GFX_API __attribute__((visibility("default")))
#endif
GFX_API int gfx_value();
