#ifndef BAY_LAYOUT
#define BAY_LAYOUT
#if defined(RVX_BAY_COVERAGE)
static const uint BAY_SIDE = 16;
static const uint BAY_BATCH = 32;
static const uint BAY_WINDOW_PIXELS = 30720;
static const uint BAY_NO_SURFACE = 0xffffffffu;
#else
static const uint BAY_SIDE = 9;
static const uint BAY_BATCH = 9;
static const uint BAY_WINDOW_PIXELS = 4096;
static const float BAY_HALF = 0.06;
static const uint2 BAY_MIN = uint2(456,200);
static const uint2 BAY_EXTENT = uint2(64,64);
#endif
static const uint BAY_SITES = BAY_SIDE * BAY_SIDE;
static const uint BAY_BLOCKS = 256;
static const uint BAY_BLOCK_SPP = 64;
static const uint BAY_REFERENCE_SPP = 128;
static const float BAY_BASE_POWER = 300.0;
static const uint BAY_FIELD = 512;
static const uint BAY_PIXELS = BAY_FIELD + 16 * BAY_SITES;
static const uint BAY_PARTIAL = BAY_PIXELS + 64 * BAY_WINDOW_PIXELS;
static const uint BAY_SHARDS = BAY_PARTIAL + 16 * BAY_BLOCKS * BAY_BATCH;
#if defined(RVX_BAY_SPLIT)
static const uint BAY_SLICES = 8;
static const uint BAY_BYTES = BAY_SHARDS + 16 * BAY_SLICES * BAY_WINDOW_PIXELS;
#else
static const uint BAY_BYTES = BAY_SHARDS;
#endif
#endif
