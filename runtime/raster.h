#pragma once
#include "ruffle_core.h"

struct w2c_raster {
    wasm_rt_memory_t* memory;
    // Zero initialization also represents the all-zero transform.
    int16_t tint[8];
    u32 channels[4][256];
};
