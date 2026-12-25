#ifndef BAY_LAYOUT
#define BAY_LAYOUT
static const uint BAY_SIDE = 9;
static const uint BAY_SITES = BAY_SIDE * BAY_SIDE;
static const uint BAY_BATCH = 9;
static const uint BAY_BLOCKS = 256;
static const uint BAY_BLOCK_SPP = 64;
static const uint BAY_REFERENCE_SPP = 128;
static const float BAY_BASE_POWER = 300.0;
static const float BAY_HALF = 0.06;
static const uint2 BAY_MIN = uint2(456,200);
static const uint BAY_EXTENT = 64;
static const uint BAY_FIELD = 512;
static const uint BAY_PIXELS = BAY_FIELD + 16 * BAY_SITES;
static const uint BAY_PARTIAL = BAY_PIXELS + 64 * BAY_EXTENT * BAY_EXTENT;
static const uint BAY_BYTES = BAY_PARTIAL + 16 * BAY_BLOCKS * BAY_BATCH;
#endif
