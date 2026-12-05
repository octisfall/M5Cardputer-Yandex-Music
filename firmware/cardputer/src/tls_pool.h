#pragma once

#include <stddef.h>

// Reserved contiguous pool for mbedtls TLS I/O buffers (in_buf/out_buf). Allocated
// lazily on the first TLS buffer allocation, before the general heap fragments, so a
// control TLS session always finds its 16 KB contiguous block. Released back to the
// heap when the player closes.

// Install the pool as the mbedtls platform allocator via mbedtls_platform_set_calloc_free.
// Call once early in setup(), before any TLS session. Immune to LTO/link-order (unlike
// linker --wrap), and persists because mbedtls_platform_setup() is a no-op in this port.
void tlsPoolInstall();

// Request release of the pool. Frees immediately if no TLS buffer is held,
// otherwise defers until the last buffer is returned (race-free with the audio task).
void tlsPoolRelease();

// Diagnostics.
bool tlsPoolActive();
size_t tlsPoolUsedSlots();
size_t tlsPoolSlotBytes();