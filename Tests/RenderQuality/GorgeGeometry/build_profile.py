"""Build an isolated, low-overhead identity guard for official DX12 frame timings."""
import argparse
from pathlib import Path

from build_gorge import GORGE, HERE, ROOT, SHARED, UNITS, adopted, build_host, replace


def transform(path, source):
    if path.name == "RainfallGorgeSample.cpp":
        return adopted(source)
    if path.name == "RenderSubsystem.cpp":
        begin = "            const auto frameBeginAcquireStart = std::chrono::steady_clock::now();"
        source = replace(source, begin, "            GorgeLab::GuardFrame gorge(frameSequence);\n" + begin)
        present = "            RecordFirstPresent(frameSequence);"
        source = replace(source, present, "            gorge.Presented(frameQualificationAccepted);\n" + present)
        finish = "                        m_sceneRenderer->Shutdown(bypassCompletion);"
        source = replace(source, finish, finish + "\n                        GorgeLab::FlushProfile();")
    elif path.name == "OpaquePass.cpp":
        anchor = "    bool recordedTableDraw = false;"
        source = replace(source, anchor, """    auto* const gorge = m_surfaceRoute == OpaqueRasterSurfaceRoute::DeferredOpaque
        ? GorgeLab::cursor.load() : nullptr;
    if (gorge)
        gorge->valid &= gorge->sequence == m_recordIdentity.frameSequence;
""" + anchor)
        anchor = "            recordedTableDraw |= planned.instanced && planned.usesMaterialParameterTable;"
        source = replace(source, anchor, """            if (gorge)
                gorge->Record(planned.packet, planned.instanced, request.directIndexed.indexCount);
""" + anchor)
    else:
        raise ValueError(path)
    return '#include "GorgeProfile.h"\n' + source


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    args = parser.parse_args()
    files = [Path(__file__).resolve(), HERE / "GorgeProfile.h", HERE / "GorgeRocks.h",
             HERE / "build_gorge.py", SHARED / "build.py"]
    units = tuple(spec for spec in UNITS if Path(spec[0]).stem in
                  ("RainfallGorgeSample", "RenderSubsystem", "OpaquePass"))
    build_host(args.tag, base=ROOT / "build/N0", image_stem="GorgeProfile",
               schema="RVX.GorgeGeometry.Host.v1", unit_suffix="gorgeprofile", replacements=units,
               source_transform=transform, include_dir=HERE, source_files=files,
               extra_includes={GORGE: (ROOT / "Source/Runtime/RenderExtraction/Include",)})


if __name__ == "__main__":
    main()
