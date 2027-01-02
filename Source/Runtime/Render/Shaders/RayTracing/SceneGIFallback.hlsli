#ifndef RVX_SCENE_GI_FALLBACK_HLSLI
#define RVX_SCENE_GI_FALLBACK_HLSLI

// Bit j is the parity of the original bits strictly below j, independently
// in each 32-bit word. The five XORs scan the entire word in registers.
uint2 RVXLowerParity(uint2 bits)
{
    bits <<= 1u;
    bits ^= bits << 1u;
    bits ^= bits << 2u;
    bits ^= bits << 4u;
    bits ^= bits << 8u;
    return bits ^ (bits << 16u);
}

// Preserve the original ascending set-bit rank modulo four. The second
// bit of rank toggles whenever a set bit increments an odd prefix. Account
// for the low word before matching the upper word's local rank.
uint2 RVXFallbackLane(uint2 bits, uint lane)
{
    const uint2 odd = RVXLowerParity(bits);
    const uint2 pairs = RVXLowerParity(bits & odd);
    const uint2 wanted = uint2(lane, (lane - countbits(bits.x)) & 3u);
    const uint2 lowMatch = ~(odd ^ (0u - (wanted & 1u)));
    const uint2 highMatch = ~(pairs ^ (0u - (wanted >> 1u)));
    return bits & lowMatch & highMatch;
}

// The caller supplies a non-empty mask. Both the real dispatch and
// the native validation consume exactly this sequence.
uint RVXTakeFallback(inout uint2 pending)
{
    const uint word = pending.x != 0u ? 0u : 1u;
    const uint local = firstbitlow(pending[word]) + word * 32u;
    pending[word] &= pending[word] - 1u;
    return local;
}

#endif
