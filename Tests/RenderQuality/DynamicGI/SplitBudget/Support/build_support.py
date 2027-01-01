"""Isolated 160-byte ray-support recorder on the original split host."""
import argparse
from pathlib import Path
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
import build_split as split
from build_split import HOME, RENDER, ROOT, SAMPLE, SHARED, build_host, edge, once

SCHEMA, UNITS = edge.SCHEMA, edge.UNITS


def history(text):
    anchor = "uint32 PrivatePrefixEnabled()"
    return once(text, anchor, """uint32 PrivateRaySupportMode()
{
    static const uint32 mode = []() -> uint32
    {
        const char* value = std::getenv("RENDERVERSE_RAY_SUPPORT");
        if (!s_splitBudget || s_prefixReuse || !value ||
            (std::strcmp(value, "0") && std::strcmp(value, "1") && std::strcmp(value, "2")))
            std::abort();
        return static_cast<uint32>(value[0] - '0');
    }();
    return mode;
}

""" + anchor)


def transport(text):
    text = once(text, "    uint32 PrivatePrefixEnabled();",
                "    uint32 PrivateRaySupportMode();\n    uint32 PrivatePrefixEnabled();")
    text = once(text, "        uint32 prefixEnabled = 0;",
                "        uint32 prefixEnabled = 0;\n        uint32 supportMode = 0;")
    text = once(text, "PointLightGI::RVX_COUNTER_BYTES + 14u * sizeof(uint32)",
                "PointLightGI::RVX_COUNTER_BYTES + 22u * sizeof(uint32)")
    text = once(text, "sizeof(PointBounce::Counters) >= 128u", "sizeof(PointBounce::Counters) >= 160u")
    text = once(text, "frame->CounterBytes() != 128u", "frame->CounterBytes() != 160u")
    anchor = "        zero[28] = frame->prefixEnabled;"
    text = once(text, anchor, anchor+"""
        frame->supportMode = PrivateRaySupportMode();
        zero[32] = frame->supportMode;
        zero[33] = 0xffffffffu;""")
    anchor = "            const auto edges = counts[19];"
    text = once(text, anchor, anchor+"""
            const auto mode = frame->supportMode;
            const auto candidates = counts[34];
            const auto skipped = counts[35];
            const auto witnessRays = counts[36];
            const auto witnessHits = counts[37];
            const auto witnessTerminated = counts[38];
            const bool witness = mode == 1u && candidates != 0u;""")
    anchor = "                counts[31] > counts[30] ||"
    text = once(text, anchor, anchor+"""
                frame->prefixEnabled || mode > 2u || counts[32] != mode || counts[33] != mode || counts[39] ||
                candidates > counts[26] || (!mode && candidates) ||
                skipped != (mode == 2u ? candidates : 0u) || counts[27] > counts[26] - skipped ||
                skipped > directions || counts[0] < directions - skipped ||
                (!witness && (witnessRays || witnessHits || witnessTerminated)) ||
                (witness && (witnessRays < candidates || witnessRays > counts[0] ||
                             witnessHits > witnessRays || witnessHits > counts[2] ||
                             witnessTerminated > witnessHits || witnessTerminated > counts[27] ||
                             witnessTerminated > candidates)) ||""")
    anchor = '                static std::FILE* const prefixTrace = std::fopen("prefix.csv", "wx");'
    return once(text, anchor, """                static std::FILE* const supportTrace = std::fopen("support.csv", "wx");
                if (!supportTrace || std::fprintf(supportTrace, "%llu,%u,%u,%u,%u,%u,%u,%u\\n",
                        static_cast<unsigned long long>(frame->sequence), counts[33], candidates, skipped,
                        witnessRays, witnessHits, witnessTerminated, counts[39]) < 0)
                {
                    counts[1] = 1;
                    counts[4] |= 0x100000u;
                }
""" + anchor)


def transform(path, source):
    text = split.transform(path, source)
    if path.stem == "DiffuseGIHistory":
        return history(text)
    if path.stem == "DiffuseGI":
        return transport(text)
    return text


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    options = parser.parse_args()
    build_host(options.tag, base=HOME, image_stem="RenderVerseSamplesCooked", schema=SCHEMA, unit_suffix="edge",
               replacements=UNITS, source_transform=transform, include_dir=HERE,
               source_files=[Path(__file__).resolve(), Path(split.__file__).resolve(), Path(edge.__file__).resolve(),
                             Path(edge.base.__file__).resolve(), edge.base.BODY, SHARED/"build.py"],
               extra_includes={row[0]: [ROOT/RENDER/"Private" if row[1] == RENDER else ROOT/SAMPLE]
                               for row in UNITS})
