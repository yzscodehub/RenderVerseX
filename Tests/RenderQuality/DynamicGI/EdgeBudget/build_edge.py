"""Reuse the adaptive recorder and add a native count of actual per-pixel work."""

import argparse
from pathlib import Path
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0,str(HERE.parent/"Adaptive"))
import build_adaptive as base
from build_adaptive import HOME, ROOT, RENDER, once

SCHEMA = "RVX.G3.EdgeHost.v1"
UNIT = (RENDER+"/Private/RayTracing/DiffuseGI.cpp", RENDER, "RVX_RenderRayTracing", "?Record@DiffuseGI@RVX@@")
UNITS = (*base.UNITS, UNIT)


def transform(path, text):
    if path != ROOT/UNIT[0]:
        return base.transform(path,text)
    text = '#include <cstdio>\n'+text
    text = once(text,"                return PointLightGI::RVX_COUNTER_BYTES;",
                "                return PointLightGI::RVX_COUNTER_BYTES + 4u * sizeof(uint32);")
    anchor = "        constexpr PointBounce::Counters zero{};"
    text = once(text,anchor,"""        static_assert(PointLightGI::RVX_COUNTER_BYTES == 72u && sizeof(PointBounce::Counters) >= 88u);
        if (!split || !frame->pointLights.enabled || frame->CounterBytes() != 88u ||
            (context.diffuseGISamplesPerPixel != 1u && context.diffuseGISamplesPerPixel != 4u))
            return fail("Unexpected private edge transport");
        frame->extentSamplesSeed = constants.extentSamplesSeed;
""" + anchor)
    anchor = "            std::optional<RenderPointBounceStats> pointBounce;"
    return once(text,anchor,"""            // A completed and presented frame must bind both the original
            // light counters and the initial-direction budget reported by DXR.
            const auto nominal = frame->extentSamplesSeed[2];
            const auto receivers = counts[8];
            const auto directions = counts[18];
            const auto edges = counts[19];
            if (counts[1] || counts[4] || counts[17] || counts[21] != 0x45444731u ||
                counts[20] != nominal || edges > receivers || directions != receivers * nominal + edges ||
                (nominal == 4u && edges) || receivers > frame->width * frame->height ||
                !PointLightGI::Matches(counts, frame->sequence, frame->pointLights.count))
            {
                counts[1] = 1;
                counts[4] |= 0x100000u;
            }
            else
            {
                static std::FILE* const trace = std::fopen("edge.csv", "wx");
                if (!trace || std::fprintf(trace, "%llu,%u,%u,%u,%u,%u,%u,%u,%u\\n",
                        static_cast<unsigned long long>(frame->sequence), nominal, receivers, edges,
                        directions, counts[0], counts[2], counts[16], counts[17]) < 0)
                {
                    counts[1] = 1;
                    counts[4] |= 0x100000u;
                }
            }
""" + anchor)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    options = parser.parse_args()
    base.build_host(options.tag,base=HOME,image_stem="RenderVerseSamplesCooked",schema=SCHEMA,unit_suffix="edge",
                    replacements=UNITS,source_transform=transform,include_dir=HERE,
                    source_files=[Path(__file__).resolve(),Path(base.__file__).resolve(),base.BODY,base.SHARED/"build.py"],
                    extra_includes={row[0]:[ROOT/RENDER/"Private" if row[1]==RENDER else ROOT/base.SAMPLE]
                                    for row in UNITS})
