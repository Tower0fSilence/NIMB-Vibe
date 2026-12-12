/* SPDX-License-Identifier: MPL-2.0
 * NIMB-Vibe platform shim: the FM-1 engine expects plat.h to provide the
 * fm_* fast maths (fastmath.h, copied verbatim) and the PLAT_POOL section
 * attribute.  On Vibe FM the pool is a plain static array in the wasm. */
#pragma once
#include <stdint.h>
#define PLAT_POOL
