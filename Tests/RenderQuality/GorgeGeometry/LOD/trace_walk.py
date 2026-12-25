"""Collect nested CPU sections for diagnosis only. Never publish trace times as benchmark FPS."""
import argparse

from walk_bounds import launch, profile, read, require, write, digest


def capture_profile(directory, variant, run_id, count, final):
    document = read(directory/"frames.json")
    require(document["runId"] == run_id and document["sample"] == "rainfall-gorge" and
            document["view"] == "walkthrough" and document["warmupFrames"] == 60 and
            document["requestedMeasuredFrames"] == count == len(document["rows"]), "Invalid setup study")
    observations = []
    ticks = []
    for tick, row in enumerate(document["rows"], 61):
        setup = row["graphSetup"]
        require(row["tick"] == tick and setup["sequence"] == row["sourceFrameSequence"] == final-count+(tick-60)
                and setup["events"], "Missing setup scope or sequence mismatch")
        profile.bench.scene_work(row)
        _, _, _, _, elapsed = profile.bench.gpu_timing(row)
        graph = row["cpuNs"]["graphBuild"]
        if tick == 697 or graph > 10000000 or row["presentIntervalNs"] > 16670000:
            top = sorted(setup["events"], key=lambda e: e["ns"], reverse=True)[:12]
            observations.append(dict(tick=tick, graphBuildNs=graph, presentIntervalNs=row["presentIntervalNs"],
                                     gpuTerminalMs=elapsed, sections=top))
        ticks.append((graph, tick))
    files = {"launch.json", "sample.json", "assessment.json", "frames.json", "guards.csv",
             "members.csv", "bounds.csv", "stdout.log"}
    require({p.name for p in directory.iterdir()} == files, "Incomplete setup trace")
    write(directory/"result.json", dict(schema="RVX.GorgeGeometry.WalkSetup.v1", diagnosticOnly=True,
          runId=run_id, variant=variant, frames=count, slowestGraphNsAndTick=max(ticks),
          observations=observations, files={n: digest(directory/n) for n in sorted(files)}))
    print(variant, "diagnostic scopes", count, "frames, slowest graph", max(ticks))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--host", required=True)
    parser.add_argument("--variant", choices=("base", "dop"), required=True)
    launch(**vars(parser.parse_args()), end=2109, diagnostic=True)
