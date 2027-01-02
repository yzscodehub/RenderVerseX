"""Refine only the lab's CPU visibility mask, before classifying main-view packets."""
import argparse
from functools import partial
from pathlib import Path
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
import build_gorge as base
import build_order
from run_gorge import HOME, digest, read, require


PREP = (base.RENDER + "/Private/Renderer/SceneDrawPreparation.cpp", base.RENDER,
        "RVX_RenderFoundation", "?Prepare@SceneDrawPreparation@RVX@@")


def transform(path, source, *, capture):
    if path.name == "SceneDrawPreparation.cpp":
        # The adoption table is published exactly once. One cold evaluation
        # after that handoff makes its visibility decision safe to cache.
        anchor = '        if (!validSource) return "View.Rebuild.Source";'
        source = base.replace(source, anchor, anchor + """
        if (GorgeLab::adopted.load() && !GorgeLab::lastEvaluation.evaluated)
            return "View.Rebuild.GorgeSource";""")
        visible = "    state.visibleObjectIndices = state.visibility.cpuVisibleObjectIndices;"
        source = base.replace(source, visible, "    GorgeLab::Refine(input, state.visibility);\n" + visible)
        finish = "    m_current = std::move(next);"
        source = base.replace(source, finish, "    GorgeLab::Prepared(header.sequence);\n" + finish)
        return '#include "GorgeBounds.h"\n' + source
    source = build_order.transform(path, source, capture=capture)
    if path.name == "RenderSubsystem.cpp":
        # Use the same membership recorder, with no extra index payload.
        source = base.replace(source, "GorgeLab::FlushOrder(!bypassCompletion);",
                              """GorgeLab::FlushOrder(!bypassCompletion, false);
                        if (!bypassCompletion)
                            GorgeLab::FlushBounds();""")
        return '#include "GorgeBounds.h"\n' + source
    return source


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--kind", choices=("attachments", "profile"), required=True)
    args = parser.parse_args()
    capture = args.kind == "attachments"
    attachments = HOME / "supports"
    header = attachments / "GorgeSupportData.h"
    receipt = attachments / "result.json"
    reference = read(receipt)
    require(reference["passed"] and reference["meshIndex"] == 211 and
            digest(header) == reference["files"][header.name] ==
            "95e7425b01b3676694e33b9987f4f79654530bf79ffc9baf91e6d1e527179078", "Support table changed")
    sources = ("GorgeRocks.h", "GorgeIndex.h", "GorgeOrder.h", "build_order.py", "index_upload.py",
               "build_gorge.py", "attachment_build.py", "build_profile.py")
    if capture:
        sources += ("GorgeQueries.h", "GorgeAttachments.h", "GorgeCascadeReadback.h", "cascade_capture.py")
        units = build_order.attachment_build.UNITS
    else:
        sources += ("GorgeProfile.h",)
        units = tuple(x for x in base.UNITS if not x[0].endswith("DepthPrepass.cpp"))
    units = (*units, PREP)
    inputs = [Path(__file__).resolve(), base.SHARED / "build.py", HERE / "GorgeBounds.h",
              header, receipt, *(base.HERE / name for name in sources)]
    includes = {row[0]: (HERE, attachments) for row in units}
    includes[base.GORGE] += (base.ROOT / "Source/Runtime/RenderExtraction/Include",)
    base.build_host(args.tag, base=HOME, image_stem="GorgeBounds",
                    schema="RVX.GorgeGeometry.Host.v1", unit_suffix="gorgebounds",
                    replacements=units, source_transform=partial(transform, capture=capture),
                    include_dir=base.HERE, source_files=inputs, extra_includes=includes)


if __name__ == "__main__":
    main()
