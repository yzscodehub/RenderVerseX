"""Isolated source-only observer using the existing Live profile host."""
import argparse
from pathlib import Path
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0,str(HERE.parent))
import build_live as live

ROOT = live.base.ROOT
once = live.once


def transform(path,source):
    text = live.transform(path,source,attachments=False)
    if path.name != "RenderSubsystem.cpp":
        return text
    text = once(text,'#include <vector>\n\nnamespace RVX\n{',
                '#include <vector>\n#include "CpuReplay/Samples.h"\n\nnamespace RVX\n{')
    start = "            const auto acceptedFrameStart = std::chrono::steady_clock::now();"
    text = once(text,start,"            const auto cpuReplayBegin = CaptureRenderWorkerSample();\n"+start)
    end = "                    ElapsedNanoseconds(acceptedFrameStart);"
    text = once(text,end,end+"""
                GorgeLab::CpuReplay::Record(packet.GetHeader().sequence, phases.acceptedFrameTotal, cpuReplayBegin);""")
    close = "                        GorgeLab::Live::Flush(!bypassCompletion);"
    return once(text,close,close+"\n                        GorgeLab::CpuReplay::Flush();")


def settings():
    units,sources,includes = live.walk.cluster.settings(False)
    for row in units:
        includes[row[0]] += (live.walk.CLUSTER,live.WALK)
    resources = ROOT/"Source/Runtime/ResourceRuntime"
    includes[live.base.GORGE] += (resources/"Include",)
    sources += [Path(__file__).resolve(), HERE/"Samples.h", Path(live.__file__).resolve(),
                Path(live.walk.__file__).resolve(), Path(live.walk.cluster.__file__).resolve(),
                live.base.SHARED/"build.py",live.walk.CLUSTER/"ClusterUpload.h",live.walk.CLUSTER/"ClusterReplay.h",
                *(live.WALK/name for name in ("WalkPool.h","WalkSource.h","WalkReplay.h")),
                *(resources/"Include/Resource/Cooked"/name for name in
                  ("VirtualGeometryCluster.h","VirtualGeometryPages.h","VirtualGeometryPageCache.h")),
                *(resources/"Private/Cooked"/name for name in ("VirtualGeometryPages.cpp","VirtualGeometryPageCache.cpp")),
                *(live.HERE/name for name in ("Admission.h","LivePlan.h","LiveData.h","LiveWorker.h",
                                             "LiveAsset.h","LiveReplay.h","LiveReport.h")),
                ROOT/"Source/Runtime/Render/Include/Render/Graph/RenderSetupTiming.h",
                ROOT/"Source/Runtime/Render/Private/Runtime/RenderThreadPlatform.h",
                ROOT/"Source/Runtime/Render/Private/Runtime/RenderThreadPlatform.cpp"]
    return units,sources,includes


def main(tag):
    units,sources,includes = settings()
    live.base.build_host(tag,base=ROOT/"build/N0",image_stem="GorgeLive",unit_suffix="cpureplay",
                         schema="RVX.GorgeGeometry.Host.v1",replacements=units,include_dir=live.HERE,
                         source_transform=transform,source_files=sources,extra_includes=includes)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    main(**vars(parser.parse_args()))
