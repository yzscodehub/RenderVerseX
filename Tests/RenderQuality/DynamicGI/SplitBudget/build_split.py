"""Separate environmental confidence from point-light confidence in the private recorder."""

import argparse
from pathlib import Path
import sys

HERE = Path(__file__).resolve().parent
EDGE = HERE.parent/"EdgeBudget"
sys.path.insert(0,str(EDGE))
import build_edge as edge
from build_adaptive import HOME, RENDER, ROOT, SAMPLE, SHARED, build_host, once


def history(text):
    text = once(text,"        uint32 seed = 0, before = 0, samples = 0;","""        uint32 seed = 0, before = 0, samples = 0;
        uint32 envBefore = 0, envSamples = 0;""")
    text = once(text,"        uint32 count = 0;\n    };\n    BudgetState s_budget;",
                """        uint32 count = 0;
        uint32 envCount = 0;
    };
    BudgetState s_budget;""")
    anchor = "    const bool s_adaptive = []{"
    text = once(text,anchor,"""    const bool s_splitBudget = []{
        const char* value = std::getenv("RENDERVERSE_SPLIT_BUDGET");
        if (!value || (std::strcmp(value,"0") && std::strcmp(value,"1")))
            std::abort();
        return value[0]=='1';
    }();
    const bool s_prefixReuse = []{
        const char* value = std::getenv("RENDERVERSE_PREFIX_REUSE");
        if (!value || !std::strcmp(value,"0"))
            return false;
        if (std::strcmp(value,"1") || !s_splitBudget)
            std::abort();
        return true;
    }();
""" + anchor)
    text = once(text,"    return s_budget.pending.samples;", """    return resolve == s_budget.environment
        ? s_budget.pending.envSamples : s_budget.pending.samples;""")
    anchor = "struct DiffuseGIHistoryTestAccess\n{"
    text = once(text,anchor,"""uint32 PrivatePrefixEnabled()
{
    return s_prefixReuse ? 1u : 0u;
}

uint32 PrivateEnvironmentDirections(uint64 frame, uint32 nominal)
{
    const std::lock_guard lock(s_budgetLock);
    const auto& plan = s_budget.pending;
    if (frame != plan.identity.previousFrame.frameSequence || nominal != plan.samples || !plan.envSamples)
        return 0;
    return plan.envSamples;
}

""" + anchor)
    anchor = "        samples = p.samples;"
    text = once(text,anchor,"""        // Never promote pending or abandoned work. Position-only motion
        // can preserve environment reuse even when point irradiance resets.
        if (p.environment && b.presented.identity == earlier.identity &&
            p.seed == b.presented.seed && p.tick && p.tick-1u == b.presented.tick)
            p.envBefore = b.envCount;
        p.envSamples = s_splitBudget ? (p.envBefore >= 256u ? 1u : 4u) : p.samples;
        if ((s_splitBudget && !s_adaptive) || p.envSamples > p.samples)
        {
            failure = "Unbound continuation budget";
            return false;
        }
""" + anchor)
    anchor = "        b.count = std::min(1024u, p.before + p.samples);"
    return once(text,anchor,anchor+"""
        b.envCount = std::min(1024u, p.envBefore+p.envSamples);
        static std::FILE* const plan = std::fopen("env-plan.csv", "wx");
        if (!plan || std::fprintf(plan, "%llu,%u,%u,%u,%u\\n",
                static_cast<unsigned long long>(identity.previousFrame.frameSequence),
                unsigned(s_splitBudget), p.envBefore, p.envSamples, b.envCount) < 0)
            std::abort();""")


def transport(text):
    text = once(text, "    struct DiffuseGIFrame final : RefCounted", """    uint32 PrivatePrefixEnabled();
    uint32 PrivateEnvironmentDirections(uint64 frame, uint32 nominal);
    struct DiffuseGIFrame final : RefCounted""")
    text = once(text,"        bool litReflections = false;","""        bool litReflections = false;
        uint32 envSamples = 0;
        uint32 prefixEnabled = 0;""")
    text = once(text,"PointLightGI::RVX_COUNTER_BYTES + 4u * sizeof(uint32);",
                "PointLightGI::RVX_COUNTER_BYTES + 14u * sizeof(uint32);")
    text = once(text,"sizeof(PointBounce::Counters) >= 88u","sizeof(PointBounce::Counters) >= 128u")
    text = once(text,"frame->CounterBytes() != 88u","frame->CounterBytes() != 128u")
    text = once(text,"        constexpr PointBounce::Counters zero{};","""        PointBounce::Counters zero{};
        frame->envSamples = PrivateEnvironmentDirections(frame->sequence,context.diffuseGISamplesPerPixel);
        if ((frame->envSamples != 1u && frame->envSamples != 4u) ||
            frame->envSamples > context.diffuseGISamplesPerPixel)
            return fail("Missing environment confidence");
        zero[22] = frame->envSamples;
        frame->prefixEnabled = PrivatePrefixEnabled();
        zero[28] = frame->prefixEnabled;
        zero[29] = 0xffffffffu; // A disabled policy must also be echoed by raygen.""")
    text = once(text,"counts[21] != 0x45444731u","""counts[21] != 0x45444733u ||
                counts[22] != frame->envSamples || counts[23] != frame->envSamples ||
                counts[25] > receivers || (frame->envSamples == 4u && counts[25]) ||
                counts[24] != receivers * frame->envSamples + counts[25] ||
                counts[24] > directions || counts[26] != directions-counts[24] ||
                counts[27] > counts[26] || (nominal == frame->envSamples && counts[26]) ||
                counts[28] != frame->prefixEnabled || counts[29] != frame->prefixEnabled ||
                counts[30] != (frame->prefixEnabled && frame->envSamples < nominal ? directions : 0u) ||
                counts[31] > counts[30]""")
    anchor = '                static std::FILE* const trace = std::fopen("edge.csv", "wx");'
    return once(text,anchor,"""                static std::FILE* const prefixTrace = std::fopen("prefix.csv", "wx");
                if (!prefixTrace || std::fprintf(prefixTrace, "%llu,%u,%u,%u\\n",
                        static_cast<unsigned long long>(frame->sequence), counts[29], counts[30], counts[31]) < 0)
                {
                    counts[1] = 1;
                    counts[4] |= 0x100000u;
                }
                static std::FILE* const envTrace = std::fopen("env-rays.csv", "wx");
                if (!envTrace || std::fprintf(envTrace, "%llu,%u,%u,%u,%u,%u\\n",
                        static_cast<unsigned long long>(frame->sequence), counts[23], counts[24],
                        counts[25], counts[26], counts[27]) < 0)
                {
                    counts[1] = 1;
                    counts[4] |= 0x100000u;
                }
""" + anchor)


def transform(path,source):
    text = edge.transform(path,source)
    if path.stem == "DiffuseGIHistory":
        return history(text)
    if path.stem == "DiffuseGI":
        return transport(text)
    return text


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    options = parser.parse_args()
    build_host(options.tag,base=HOME,image_stem="RenderVerseSamplesCooked",schema=edge.SCHEMA,unit_suffix="edge",
               replacements=edge.UNITS,source_transform=transform,include_dir=HERE,
               source_files=[Path(__file__).resolve(),Path(edge.__file__).resolve(),
                             Path(edge.base.__file__).resolve(),edge.base.BODY,SHARED/"build.py"],
               extra_includes={row[0]:[ROOT/RENDER/"Private" if row[1]==RENDER else ROOT/SAMPLE]
                               for row in edge.UNITS})
