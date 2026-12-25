"""Link an isolated motion benchmark without per-tick capture I/O."""
import argparse
from pathlib import Path

from bay_instrument import replace, transform
from build_bay import HERE, ROOM_CAMERA, ROOT, REPLACEMENTS, STATION_SOURCE, build_host


def budget_source(path, source):
    code = transform(path, source, coverage=True, motion=True)
    if path.name == "RoadsideStationSample.cpp":
        code = replace(code, "        auto& rt = context.renderSettings.rayTracing;",
                       """        if (Bay::BudgetOff()) return true;
        auto& rt = context.renderSettings.rayTracing;""")
    elif path.name == "SampleRunner.cpp":
        pos = code.index('std::printf("G28Tick ')
        end = code.index(";", pos)+1
        code = replace(code, code[pos:end], """if (!Bay::RecordTick(deterministicTick,targetSequence))
                            {
                                error = "Bay lost an exact presented tick";
                                engine.RequestShutdown();
                                break;
                            }""")
    elif path.name == "DiffuseGI.cpp":
        pos = code.index("        const auto& stats = m_scene->GetStats();")
        end = code.index('        if (!selectedOK)', pos)
        code = code[:pos] + "        const bool selectedOK = Bay::Select(context, selected);\n" + code[end:]
        code = replace(code, "constants.extentSamplesSeed[2]=Bay::session->panel;",
                       """constants.extentSamplesSeed[2]=Bay::session->panel;
        constants.extentSamplesSeed[3]=Bay::WarmupTicks();""")
    return '#define RVX_BAY_BUDGET 1\n#include "BayBudget.h"\n' + code


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    args = parser.parse_args()
    base = ROOT/"build/G295"
    if ROOT != Path.cwd().resolve() or base.resolve() != base:
        raise ValueError("Run from the checkout root with a local build")
    base.mkdir(exist_ok=True)
    sources = [Path(__file__).resolve(), ROOM_CAMERA/"build.py",
               *(HERE/file for file in ("build_bay.py","bay_instrument.py","lamp.py","descriptors.py")),
               *sorted(HERE.glob("*.h"))]
    build_host(args.tag, base=base, image_stem="BayCamera", schema="RVX.BayBudget.Host.v1",
               unit_suffix="budget", replacements=REPLACEMENTS, source_transform=budget_source,
               include_dir=HERE, source_files=sources,
               extra_includes={STATION_SOURCE: (ROOT/"Source/Runtime/RenderExtraction/Include",)})


if __name__ == "__main__":
    main()
