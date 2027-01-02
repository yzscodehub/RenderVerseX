"""Graphics-only recovery dispatch timings with one final presentation capture.

Use capture.command at tick 142 with mode=3, samples=8, adaptive/recovery=True,
RVX_COAT_TIMING=1 and Perf/Shaders. Disable validation and the exposure probe.
Only Dispatch is bracketed. Counts and sums exclude ordinary frames and the
startup recovery. They do not measure frame time, barriers or throughput.
"""
import argparse
import importlib.util
import json
from pathlib import Path
import re
import sys

import numpy as np

import history_host
import schedule


HERE = Path(__file__).resolve().parent
parent = history_host.parent
ROOT, HOME, EXE = parent.ROOT, parent.HOME, parent.EXE
spec = importlib.util.spec_from_file_location("coat_timing_parent", HERE.parent/"timing_host.py")
timing = importlib.util.module_from_spec(spec)
saved = sys.modules.get("host")
try:
    sys.modules["host"] = parent
    spec.loader.exec_module(timing)
finally:
    if saved is None:
        sys.modules.pop("host")
    else:
        sys.modules["host"] = saved

SCHEMA = "RVX.Specular.RecoveryTimingHost.v1"
TIMESTAMPS = "RVX.Irradiance.Dispatch.v1"
TRANSPORT = (parent.RENDER+"/Private/RayTracing/DiffuseGI.cpp", parent.RENDER,
             "RVX_RenderRayTracing", "?Record@DiffuseGI@RVX@@")
UNITS = (*parent.UNITS, timing.OWNER, TRANSPORT)
SOURCES = list(dict.fromkeys([*timing.SOURCES, *schedule.SOURCES, Path(history_host.__file__).resolve(),
           Path(__file__).resolve(), HERE/"RecoveryTiming.h", ROOT/timing.OWNER[0],
           ROOT/parent.COMPOSITION[0], ROOT/"Samples/Common/Private/SampleShowcase.cpp",
           ROOT/"Samples/Common/Include/Samples/SampleShowcase.h"]))
once, check = schedule.once, schedule.check
PASSES = ((4, 16), (8, 8), (16, 4))


def transport(text):
    anchor = "std::span<const GISpatialStep> steps)"
    text = once(text, anchor, "std::span<const GISpatialStep> steps, std::shared_ptr<RecoveryTiming::Row> timed = {})")
    anchor = "        struct GISpatialData\n        {"
    text = once(text, anchor, anchor + """
            std::shared_ptr<RecoveryTiming::Row> timing;
            uint32 passIndex = 0;""")
    anchor = "            const uint32 step = pass.spacing;"
    text = once(text, anchor, anchor + """
            if (timed)
            {
                resources.timing = timed;
                resources.passIndex = timed->count;
                if (!timed->Add(pass)) { error="Unexpected recovery program"; return false; }
            }""")
    anchor = "                    c.Commands().Dispatch((d.width+7)/8,(d.height+7)/8,1);\n                }))"
    text = once(text, anchor, """                    if (d.timing)
                    {
                        if (!d.timing->Dispatch(c.Commands(), d.passIndex, d.width, d.height))
                            c.MarkExecutionFailed("Recovery timestamp failure");
                    }
                    else
                        c.Commands().Dispatch((d.width+7)/8,(d.height+7)/8,1);
                }))""")
    anchor = "        if (age == IrradianceRecovery::RVX_STEADY || !EnvironmentOnly(context))"
    text = once(text, anchor, """        auto session = RecoveryTiming::Lookup(m_device);
        auto timed = session ? session->Arm(graph, context, age) : nullptr;
        if (!timed || !EnvironmentOnly(context)) { error="Invalid recovery timing identity"; return false; }
""" + anchor)
    return once(text, "IrradianceRecovery::Steps(age));", "IrradianceRecovery::Steps(age), timed);")


def transform(path, text):
    if "RecoveryTiming" in text:
        raise ValueError("Repeated recovery timing transform")
    if path == ROOT/schedule.RUNNER:
        return schedule.transform(path, parent.parent.transform(path, text))
    if path == ROOT/schedule.SAMPLE:
        return schedule.transform(path, text)
    if path == ROOT/TRANSPORT[0]:
        return '#include "RecoveryTiming.h"\n'+transport(text)
    if path not in (ROOT/parent.COMPOSITION[0], ROOT/timing.OWNER[0]):
        raise ValueError("Unexpected timing unit")
    text = timing.transform(path, text).replace("CoatTiming::", "RecoveryTiming::")
    text = once(text, '#include "CoatTiming.h"', '#include "RecoveryTiming.h"')
    if path == ROOT/parent.COMPOSITION[0]:
        anchor = "    if (!EnsureDefaultFeatures(dependencies.pipelineCache))"
        text = once(text, anchor, """    uint32 recovery = 0, mode = 0, samples = 0, adaptive = 0;
    if (!coatTiming || !GetDiffuseGIHistory() ||
        !CoatStudy::ReadSetting("RVX_IRRADIANCE_RECOVERY", recovery) || recovery != 1u ||
        !CoatStudy::ReadSetting("RVX_COAT_MODE", mode) || mode != 3u ||
        !CoatStudy::ReadSetting("RVX_COAT_SPP", samples) || samples != 8u ||
        !CoatStudy::ReadSetting("RVX_COAT_ADAPTIVE", adaptive) || adaptive != 1u)
    {
        Shutdown();
        return false;
    }
    GetDiffuseGIHistory()->EnableIrradianceRecovery(true);
""" + anchor)
        text = '#include "Features/DiffuseGIHistory.h"\n'+text
    return text


def main(tag):
    includes = {u[0]: [HERE.parent, parent.RUNTIME] for u in UNITS}
    includes[schedule.RUNNER] = [ROOT/"Samples/Common/Private"]
    includes[schedule.SAMPLE] = [ROOT/"Samples/RenderVerseSamples"]
    parent.build_host(tag, base=HOME, image_stem=Path(EXE).stem, schema=SCHEMA, unit_suffix="recovery-timing",
                      replacements=UNITS, source_transform=transform, include_dir=HERE,
                      source_files=SOURCES, extra_includes=includes)


def _stats(values):
    check(bool(values), "Empty recovery sample set")
    a = np.array(values, dtype=np.float64)
    return dict(count=len(values), mean=float(a.mean()), p50=float(np.median(a)),
                p95=float(np.percentile(a, 95)), peak=float(a.max()))


def _positive(x):
    return type(x) is int and 0 < x < 2**64


def _summary(journal, backend, event, stamps, identity, view):
    check(backend in ("dx12", "vulkan") and event in ("object", "cut") and
          journal["schema"] == TIMESTAMPS and journal["queuePolicy"] == "GraphicsOnly" and
          journal["backend"] == backend, "Wrong experiment or queue")
    hz, bits = journal["frequency"], journal["validBits"]
    check(_positive(hz) and type(bits) is int and 1 <= bits <= 64, "Invalid clock metadata")
    modulus = 1 << bits
    rows = journal["rows"]
    check(len(stamps) == 142 and len(rows) >= 142, "Incomplete deterministic series")
    # Locate the presentation by identity, not by a presumed warmup length.
    final = identity["frameSequence"]
    end, = [i+1 for i,r in enumerate(rows) if r["frame"] == final]
    check(end >= 142 and stamps[-1]["frame"] == final, "Missing final submission")
    results, sums = [], []
    per_pass = {f"IrradianceRecovery{k}": [] for k, _ in PASSES}
    counts = {str(i): [] for i in (1,2,3)}
    previous = 0
    previous_completion = 0
    epoch = set()
    last_reset = 1
    for index, row in enumerate(rows):
        check(all(_positive(row[k]) for k in ("frame","scene","cut","surface","configuration","runtime",
              "camera","graph","generation","epoch","completion")) and row["frame"] > previous and
              row["completion"] > previous_completion and row["query"] == index*6 and
              (row["graph"], row["generation"], row["epoch"]) not in epoch, "Duplicate or stale recording")
        epoch.add((row["graph"], row["generation"], row["epoch"]))
        previous, previous_completion = row["frame"], row["completion"]
        age = row["age"]
        check(type(age) is int and 1 <= age <= 17, "Invalid history age")
        expected = [(k, length) for k, length in PASSES if age <= length]
        check(len(row["passes"]) == len(expected), "Unexpected recovery pass count")
        times = {}
        last = first = None
        span = 0
        for p, (spacing, length) in zip(row["passes"], expected, strict=True):
            control = (((length+1-age)*255 + length//2)//length << 8) | 3
            check((p["spacing"],p["control"]) == (spacing,control), "Recovery pass or strength drift")
            begin, stop = p["begin"], p["end"]
            check(all(type(t) is int and 0 <= t < 2**64 for t in (begin, stop)), "Invalid timestamp")
            ticks = (stop-begin) % modulus
            if first is None:
                first = begin
            else:
                span += (begin-last) % modulus
            span += ticks
            check(ticks > 0 and span == (stop-first) % modulus and span <= hz*60,
                  "Zero, reversed or overlapping Graphics timestamps")
            last = stop
            times[f"IrradianceRecovery{spacing}"] = 1000.0*ticks/hz
        n = index - end + 143
        if not 1 <= n <= 142:
            continue
        stamp = stamps[n-1]
        check(stamp["mode"] == event and stamp["tick"] == n and row["tick"] == n-1 and
              row["frame"] == stamp["frame"] == final-142+n and row["scene"] == stamp["sceneRevision"] and
              row["cut"] == stamp["cameraCutRevision"] and row["runtime"] == view["sceneRuntimeId"] and
              row["camera"] == view["cameraEntityPacked"] and row["surface"] == identity["surfaceGeneration"],
              "Unmatched camera, publication or presentation")
        if n == 118 or (n == 119 and event == "object" and row["scene"] != stamps[n-2]["sceneRevision"]):
            last_reset = n
        if n < 117:
            continue
        check(age == min(17, n-last_reset+1), "Recovery did not follow the event age")
        if n == 117:
            continue
        total = sum(times.values())
        results.append(dict(tick=n, frame=row["frame"], completion=row["completion"], age=age,
                            passes=times, sumMs=total, spanMs=1000.0*span/hz))
        if times:
            sums.append(total)
            counts[str(len(times))].append(total)
            for name, elapsed in times.items():
                per_pass[name].append(elapsed)
    last = rows[end-1]
    check(last["scene"] == identity["sceneRevision"] and last["configuration"] == identity["configurationRevision"]
          and len(results) == 25 and not results[-1]["passes"], "No matching final steady presentation")
    return dict(backend=backend, event=event, frame=final, frequency=hz, validBits=bits,
                activeFrames=len(sums), ordinaryFrames=25-len(sums), activeMs=_stats(sums),
                byPass={k:_stats(v) for k,v in per_pass.items()}, byCount={k:_stats(v) for k,v in counts.items()},
                frames=results)


def validate(folder, backend, event):
    folder = Path(folder)
    def read(name):
        return json.loads((folder/name).read_bytes())
    cmd, sample = read("command.json"), read("sample.json")
    settings, args = cmd["settings"], cmd["args"]
    required = dict(RVX_COAT_MODE="3", RVX_COAT_SPP="8", RVX_COAT_ADAPTIVE="1", RVX_COAT_TIMING="1",
                    RVX_IRRADIANCE_RECOVERY="1", RVX_HYBRID_END="142", RVX_COAT_EVENT=event, RVX_ROOM_RETRACE="copy")
    check(all(settings.get(k) == v for k,v in required.items()) and "RVX_HYBRID_HOLD" not in settings,
          "Unexpected dispatch policy")
    def option(key):
        check(args.count(key) == 1 and args.index(key)+1 < len(args), "Missing or duplicate "+key)
        return args[args.index(key)+1]
    expected = {"--frames":"360", "--capture-tick":"360", "--backend":backend, "--sample":"authored-living-room",
                "--width":"2560", "--height":"1440", "--pipeline":"deferred", "--render-path":"direct",
                "--quality":"high", "--view":"hero", "--showcase-profile":"cinematic", "--room-exposure-ev100":"1"}
    check(all(option(k) == v for k,v in expected.items()) and args.count("--showcase-tour") == int(event == "cut")
          and all(args.count(k) == 1 for k in ("--no-validation","--room-gi","--room-gi-ssr","--diagnostics","--smoke"))
          and not {"--validation", "--showcase-gpu-pass-report", "--exposure-qualification-probe",
                   "--benchmark-frame-series", "--capture-window"}.intersection(args)
          and Path(option("--screenshot")) == folder/"frame.ppm" and Path(option("--report")) == folder/"sample.json"
          and (folder/"frame.ppm").is_file() and not any((folder/k).exists() for k in
          ("retrace.bin","recovery.bin","recovery.json","coat-timing.json")), "Wrong capture controls")
    log = (folder/"host.log").read_text(encoding="utf-8", errors="replace")
    check(not re.search(r"\[(?:error|critical)\]|Present occluded|RVX_RETRACE |RVX_COAT_EXECUTED ",log,re.I),
          "Invalid or unrelated timing run")
    execution = sample["visualContractReceipt"]["renderExecutionReceipt"]
    check(sample["pass"] and sample["backend"] == sample["requestedBackend"] == backend and
          sample["actualRenderPath"] == "direct" and not sample["fallbackReasons"] and execution["presented"] and
          execution["executionSucceeded"] and sample["validationRunId"] == settings["RVX_VALIDATION_RUN_ID"]
          and (sample["width"], sample["height"]) == (2560,1440), "Unpresented or fallback frame")
    passes = [name for f in execution["features"] for name in f["graphPassNames"]]
    check(all(passes.count(k) == 1 for k in ("CoatTrace","CoatFilterResolve","DiffuseGITemporalResolve")) and
          not any(k.startswith("IrradianceRecovery") or k == "CoatReadback" for k in passes),
          "Unexpected terminal pass identity")
    frame, seed = sample["presentedFrameSequence"], int(option("--room-gi-seed"))
    stamps = schedule.verify(folder, frame, 142, seed, event)["frames"]
    return _summary(read("recovery-timing.json"), backend, event, stamps,
                    execution["frameIdentity"], execution["viewIdentity"])


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("tag")
    main(**vars(cli.parse_args()))
