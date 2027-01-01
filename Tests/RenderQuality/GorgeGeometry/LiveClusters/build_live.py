"""Link a private Gorge application that streams the V2 archive using only submitted views."""
import argparse
from functools import partial
from pathlib import Path
import sys

HERE = Path(__file__).resolve().parent
WALK = HERE.parent/"MotionReplay"
sys.path.insert(0,str(WALK))
import build_walk as walk

base = walk.base
once = base.replace


def transform(path,source,*,attachments):
    text = walk.transform(path,source,attachments=attachments)
    if path.name == "RainfallGorgeSample.cpp":
        text = once(text,'#include "GorgeRocks.h"','#include "GorgeRocks.h"\n#include "LiveAsset.h"')
        anchor = "    GorgeLab::adopted.store(true);"
        return once(text,anchor,"""    if (!GorgeLab::Live::Adopt())
        return false;
""" + anchor)
    if path.name == "RenderSubsystem.cpp":
        text = once(text,'#include "WalkReplay.h"','#include "LiveReport.h"')
        text = once(text,"GorgeLab::Walk::FrameGuard","GorgeLab::Live::FrameGuard")
        return once(text,"GorgeLab::Walk::Flush(","GorgeLab::Live::Flush(")
    if path.name == "OpaquePass.cpp":
        text = once(text,'#include "WalkReplay.h"','#include "LiveReplay.h"')
        text = once(text,"GorgeLab::Walk::Import(graph, clusterRaster, context.effectTime.simulationTick,",
                    "GorgeLab::Live::Import(graph, clusterRaster, context.view, context.effectTime.simulationTick,")
        return once(text,"GorgeLab::Walk::Select(","GorgeLab::Live::Select(")
    return text


def assembly(attachments):
    units, sources, includes = walk.cluster.settings(attachments)
    for row in units:
        includes[row[0]] += (walk.CLUSTER,WALK)
    resources = base.ROOT/"Source/Runtime/ResourceRuntime"
    includes[base.GORGE] += (resources/"Include",)
    sources += [Path(__file__).resolve(), Path(walk.__file__).resolve(), Path(walk.cluster.__file__).resolve(),
                base.SHARED/"build.py", walk.CLUSTER/"ClusterUpload.h", walk.CLUSTER/"ClusterReplay.h",
                WALK/"WalkPool.h", WALK/"WalkSource.h", WALK/"WalkReplay.h",
                resources/"Include/Resource/Cooked/VirtualGeometryPageCache.h",
                resources/"Include/Resource/Cooked/VirtualGeometryPages.h",
                resources/"Include/Resource/Cooked/VirtualGeometryCluster.h",
                resources/"Private/Cooked/VirtualGeometryPageCache.cpp",
                resources/"Private/Cooked/VirtualGeometryPages.cpp",
                *(HERE/name for name in ("Admission.h","LivePlan.h","LiveData.h","LiveWorker.h","LiveAsset.h",
                                         "LiveReplay.h","LiveReport.h"))]
    return units,sources,includes


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--kind",required=True,choices=("attachments","profile"))
    options = parser.parse_args()
    attachments = options.kind=="attachments"
    units,sources,includes = assembly(attachments)
    base.build_host(options.tag,base=base.ROOT/"build/N0",image_stem="GorgeLive",unit_suffix="gorgelive",
                    schema="RVX.GorgeGeometry.Host.v1",replacements=units,include_dir=HERE,
                    source_transform=partial(transform,attachments=attachments),
                    source_files=sources,extra_includes=includes)


if __name__ == "__main__":
    main()
