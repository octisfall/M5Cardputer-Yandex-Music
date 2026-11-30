#pragma once

// Give LovyanGFX the same base class in every translation unit under LTO.
#if defined(__cplusplus) && __has_include(<lgfx/v1/lgfx_filesystem_support.hpp>)
#include <lgfx/v1/lgfx_filesystem_support.hpp>
#endif
