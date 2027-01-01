"""Generate the independent raw coat raygen without changing the primary shader."""

ENTRY = '[shader("raygeneration")]\nvoid DiffuseGIRayGen()\n{\n    uint2 pixel=DispatchRaysIndex().xy;'
MAGIC = 0x434f4154
COUNTERS = ("examined", "invalid", "eligible", "reserved", "failureMask", "firstPixel", "instance", "valueBits",
            "rays", "hits", "through", "selectedUnencoded", "zero", "one", "partial", "scheduled", "magic",
            "proposals", "rejected", "opaque", "thin", "sky", "skyOnly", "allRejected")


def shader(text: str, diagnostics: bool) -> str:
    if type(diagnostics) is not bool or text.count(ENTRY) != 1 or text.count('[shader("raygeneration")]') != 1:
        raise ValueError("Expected one original DiffuseGIRayGen entry and a boolean diagnostics flag")
    # Require the original tail so that future entry points are never discarded.
    if not text.rstrip().endswith("GIPointOutput[pixel]=float4(pointIrradiance,1);\n#endif\n#endif\n}"):
        raise ValueError("Unexpected primary raygen tail")
    if ("RVX_COAT_DIAGNOSTICS" in text or "RVX_HYBRID_MODE" in text or
            text.count('#include "FilteredClearcoat.hlsli"') != 1 or
            text.count(ENTRY+"\n#if RVX_GI_COAT_HIT_DISTANCE\n    RVX_FilteredClearcoat(pixel);\n#else") != 1 or
            text.count("#define RVX_GI_COAT_HIT_DISTANCE 0") != 1 or "#define RVX_GI_COAT_HIT_DISTANCE 1" in text):
        raise ValueError("Expected the unmodified primary shader")
    return (f"#define RVX_GI_COAT_HIT_DISTANCE 1\n#define RVX_COAT_DIAGNOSTICS {int(diagnostics)}\n"
            '#include "RayTracedDiffuseGI.hlsl"\n')
