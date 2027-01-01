"""Produce an isolated DX12 host for the authored Gorge walkthrough."""

import argparse
from functools import partial
from pathlib import Path
import sys

HERE = Path(__file__).resolve().parent
CLUSTER = HERE.parent/"ClusterReplay"
sys.path.insert(0, str(CLUSTER))
import build_cluster as cluster

base = cluster.base
replace = base.replace


def transform(path, source, *, attachments):
    text = cluster.transform(path, source, attachments=attachments)
    if path.name == "RenderUploadProcessor.cpp":
        text = replace(text, '#include "ClusterUpload.h"', '#include "WalkSource.h"')
        start = text.index("                const auto candidate = ReadCandidate(handle, original, range.stride);")
        end = text.index("            }\n            catch (...)", start)
        text = replace(text, text[start:end],
                       "                SaveOriginal(handle, original, range.stride, buffer);\n")
        return replace(text, "Publish(handle, m_registry->GetCommittedSourceRevision(handle),",
                       "PublishWalk(handle, m_registry->GetCommittedSourceRevision(handle),")
    if path.name not in ("OpaquePass.cpp", "RenderSubsystem.cpp"):
        return text
    text = replace(text, cluster.HEADER, '#include "WalkReplay.h"\n')
    if path.name == "RenderSubsystem.cpp":
        text = replace(text, "GorgeLab::Cluster::FrameGuard clusterFrame(frameSequence);",
                       """GorgeLab::Walk::FrameGuard clusterFrame(frameSequence,
                RenderContextInternalAccess::GetSubmissionTracker(*m_context));""")
        return replace(text, "GorgeLab::Cluster::Flush(", "GorgeLab::Walk::Flush(")
    text = replace(text, "GorgeLab::Cluster::Import(graph, clusterRaster);",
                   """GorgeLab::Walk::Import(graph, clusterRaster, context.effectTime.simulationTick,
        pipelineCache ? pipelineCache->GetDevice() : nullptr);""")
    text = replace(text, "data.clusterReplayIndex.IsValid() && !clusterReplayBuffer",
                   """data.clusterReplayIndex.IsValid() &&
                (!clusterReplayBuffer || !GorgeLab::Walk::Retain(context, clusterReplayBuffer))""")
    for symbol in ("Declare", "Select", "Recorded"):
        text = replace(text, f"GorgeLab::Cluster::{symbol}(", f"GorgeLab::Walk::{symbol}(")
    return text


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--kind", required=True, choices=("attachments", "profile"))
    options = parser.parse_args()
    attachments = options.kind == "attachments"
    units, sources, includes = cluster.settings(attachments)
    for row in units:
        includes[row[0]] += (CLUSTER,)
    base.build_host(options.tag, base=base.ROOT/"build/N0", image_stem="GorgeWalk",
                    schema="RVX.GorgeGeometry.Host.v1", unit_suffix="gorgewalk",
                    replacements=units, source_transform=partial(transform, attachments=attachments), include_dir=HERE,
                    source_files=[Path(__file__).resolve(), base.SHARED/"build.py", Path(cluster.__file__).resolve(),
                                  CLUSTER/"ClusterReplay.h", CLUSTER/"ClusterUpload.h",
                                  HERE/"WalkSource.h", HERE/"WalkPool.h", HERE/"WalkReplay.h", *sources],
                    extra_includes=includes)


if __name__ == "__main__":
    main()
