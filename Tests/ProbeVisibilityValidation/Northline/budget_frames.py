"""Validate and summarize the Northline motion benchmark's official frame series."""

import math
from statistics import fmean

import numpy as np


WARMUP = 60
FRAME_COUNT = 120
MEMORY_PERIOD = 30
PRESENT_BUDGET_NS = 16_670_000
MINIMUM_FPS = 60
CLOCK = "render-steady-clock-present-return"
CLOCK_MODULUS = 1 << 64
PHASES = {
    "initialHold": (1, 24),
    "moveOut": (25, 48),
    "arrivedHold": (49, 72),
    "moveBack": (73, 96),
    "returnedHold": (97, 120),
    "returnRebuild": (97, 105),
}
CPU_PHASES = ("accepted", "frameApply", "frameBeginAcquire", "visibility", "prepare", "policy",
              "graphBuild", "graphCompile", "graphRecord", "submit", "present")
WORK_COUNTERS = ("visibleObjects", "packetReferenceCount", "packetReferenceBytes", "opaqueDraws",
                 "directionalShadowDraws", "localShadowDraws", "gpuSceneAllocationBytes", "gpuSceneUploadBytes")


def require(condition, message):
    if not condition:
        raise ValueError(message)


def mapping(parent, name):
    value = parent.get(name)
    require(isinstance(value, dict), f"missing {name} object")
    return value


def uint(parent, name, *, minimum=0, bits=64):
    value = parent.get(name)
    require(type(value) is int and minimum <= value < 1 << bits, f"invalid {name}")
    return value


def scene_work(row):
    submission = mapping(row, "submission")
    require(submission.get("selectedTier") == submission.get("executedTier") == "Direct" and
            submission.get("tierFallbackReason") == "None", "unexpected submission tier or fallback")
    direct = uint(submission, "directOpaqueDraws", minimum=1, bits=32)
    require(uint(submission, "indirectOpaqueBatches", bits=32) == 0 and
            uint(submission, "indirectSourcePackets", bits=32) == 0, "indirect work in a Direct frame")
    work = mapping(row, "work")
    counts32 = ("visibleObjects", "opaqueDraws", "directionalShadowDraws", "localShadowDraws")
    counts = {key: uint(work, key, bits=32 if key in counts32 else 64) for key in WORK_COUNTERS}
    require(counts["opaqueDraws"] == direct and counts["visibleObjects"] > 0 and
            counts["packetReferenceCount"] >= direct and counts["packetReferenceBytes"] > 0,
            "missing or inconsistent Direct draw workload")
    return counts


def gpu_timing(row):
    gpu = mapping(row, "gpu")
    completion = uint(gpu, "completionValue", minimum=1)
    frequency = uint(gpu, "timestampFrequency", minimum=1)
    # DX12QueryPool supplies 64 valid bits for its Graphics timestamp pool.
    require(uint(gpu, "timestampValidBits") == 64, "unexpected DX12 timestamp width")
    elapsed = uint(gpu, "elapsedTimestampTicks", minimum=1)
    start, end = uint(gpu, "startTimestamp"), uint(gpu, "endTimestamp")
    require(elapsed < CLOCK_MODULUS // 2 and (end - start) % CLOCK_MODULUS == elapsed,
            "GPU timestamp span disagrees with its elapsed ticks")
    ms = elapsed * 1000.0 / frequency
    reported = gpu.get("terminalCriticalPathMs")
    require(type(reported) in (int, float) and 0 < reported < CLOCK_MODULUS * 1000 and
            math.isclose(ms, reported, rel_tol=1.e-12), "GPU terminal time disagrees with its raw clock")
    return completion, frequency, start, end, ms


def memory_sample(row, sequence, tick):
    require(row.get("memoryQuerySupported") is True, "missing DXGI memory-query support")
    expected = sequence % MEMORY_PERIOD == 0
    require(("deviceLocalMemory" in row) == expected, "wrong DXGI memory-sample cadence")
    if not expected:
        return None
    sample = mapping(row, "deviceLocalMemory")
    return dict(tick=tick, motionTick=tick-WARMUP, sourceFrameSequence=sequence,
                budgetBytes=uint(sample, "budgetBytes", minimum=1),
                usageBytes=uint(sample, "usageBytes", minimum=1),
                queryNs=uint(sample, "queryNs", minimum=1))


def nearest_rank(sorted_values, percent):
    rank = (len(sorted_values) * percent + 99) // 100
    return sorted_values[rank-1]


def timing_summary(values):
    ordered = sorted(values)
    return dict(mean=fmean(ordered), p95=nearest_rank(ordered, 95),
                p99=nearest_rank(ordered, 99), max=ordered[-1])


def summarize(frames, first, last):
    window = frames[first-1:last]
    intervals = [frame["presentNs"] for frame in window]
    total_ns = sum(intervals)
    ordered = sorted(intervals)
    over = [dict(tick=f["tick"], motionTick=f["tick"]-WARMUP, sourceFrameSequence=f["sequence"],
                 presentIntervalMs=f["presentNs"]/1.e6)
            for f in window if f["presentNs"] > PRESENT_BUDGET_NS]
    meets = (len(window) * 1_000_000_000 >= MINIMUM_FPS * total_ns and
             nearest_rank(ordered, 95) <= PRESENT_BUDGET_NS)
    return dict(motionTickRange=[first, last], frameCount=len(window),
                presentIntervalMs=timing_summary([t / 1.e6 for t in intervals]),
                cpuAcceptedMs=timing_summary([f["acceptedNs"] / 1.e6 for f in window]),
                gpuTerminalCriticalPathMs=timing_summary([f["gpuMs"] for f in window]),
                meanFps=len(window) * 1_000_000_000 / total_ns,
                overBudgetPresentFrameCount=len(over), overBudgetPresentFrames=over, meetsRealtimeBudget=meets)


def check_series(document: dict, run_id: str, sequences: np.ndarray) -> dict:
    """Join all 120 official timing records to the independent physical frame evidence."""
    require(type(run_id) is str and bool(run_id.strip()), "missing expected run ID")
    require(isinstance(sequences, np.ndarray) and sequences.shape == (FRAME_COUNT,) and
            sequences.dtype == np.dtype(np.uint64), "expected 120 uint64 physical frame sequences")
    physical = [int(s) for s in sequences]
    require(physical[0] > 0 and all(b == a+1 for a, b in zip(physical, physical[1:])),
            "physical frame sequences are discontinuous")
    require(isinstance(document, dict), "missing frame-series document")
    expected = {"schema": "RVX.SampleBenchmarkFrameSeries", "runId": run_id,
                "sample": "roadside-station", "view": "bay", "renderPath": "direct",
                "showcaseProfile": "realtime", "presentIntervalClock": CLOCK}
    for key, value in expected.items():
        require(document.get(key) == value, f"unexpected frame-series {key}")
    for key, value in {"schemaVersion": 1, "warmupFrames": WARMUP, "requestedMeasuredFrames": FRAME_COUNT,
                       "cpuSampleCount": FRAME_COUNT, "gpuSampleCount": FRAME_COUNT}.items():
        require(uint(document, key) == value, f"unexpected frame-series {key}")
    # SampleRunner checks that the live surface generation and extent remain unchanged.
    surface = uint(document, "surfaceGeneration", minimum=1)
    rows = document.get("rows")
    require(isinstance(rows, list) and len(rows) == FRAME_COUNT, "wrong number of frame-series rows")

    frames, memory, work = [], [], []
    previous_completion, previous_end, frequency = 0, None, None
    prepared_ahead = None
    for tick, sequence, row in zip(range(WARMUP+1, WARMUP+FRAME_COUNT+1), physical, rows, strict=True):
        try:
            require(isinstance(row, dict), "missing frame row")
            require(uint(row, "tick") == tick and uint(row, "sourceFrameSequence") == sequence,
                    "logical tick or physical sequence mismatch")
            require(not {"graphSetup", "hostNs", "handoffNs"}.intersection(row), "unexpected detailed setup trace")
            ahead = row.get("preparedAhead", False)
            require(type(ahead) is bool and (prepared_ahead is None or prepared_ahead is ahead),
                    "mixed or malformed prepared-ahead mode")
            prepared_ahead = ahead
            present = uint(row, "presentIntervalNs", minimum=1)
            cpu = mapping(row, "cpuNs")
            durations = {key: uint(cpu, key, minimum=int(key == "accepted")) for key in CPU_PHASES}
            completion, hz, start, end, gpu_ms = gpu_timing(row)
            require(frequency is None or frequency == hz, "GPU timestamp frequency changed")
            require(completion > previous_completion, "Graphics completion signal did not advance")
            require(previous_end is None or (start - previous_end) % CLOCK_MODULUS < CLOCK_MODULUS // 2,
                    "Graphics frame timestamps overlapped or ran backwards")
            frequency, previous_completion, previous_end = hz, completion, end
            counts = scene_work(row)
            sample = memory_sample(row, sequence, tick)
        except ValueError as error:
            raise ValueError(f"{run_id} tick {tick} (frame {sequence}): {error}") from error
        frames.append(dict(tick=tick, sequence=sequence, presentNs=present, acceptedNs=durations["accepted"],
                           gpuMs=gpu_ms))
        work.append(counts)
        if sample is not None:
            memory.append(sample)

    stride, remainder = divmod(work[0]["packetReferenceBytes"], work[0]["packetReferenceCount"])
    require(stride > 0 and remainder == 0 and
            all(w["packetReferenceBytes"] == stride * w["packetReferenceCount"] for w in work),
            f"{run_id}: packet-reference stride changed or has invalid bytes")
    require(len(memory) == FRAME_COUNT // MEMORY_PERIOD, f"{run_id}: incomplete DXGI memory samples")
    return dict(runId=run_id, surfaceGeneration=surface, preparedAhead=prepared_ahead,
                timestampFrequency=frequency, physicalSequenceRange=[physical[0], physical[-1]],
                budget=dict(presentP95MaxMs=PRESENT_BUDGET_NS/1.e6, minimumMeanFps=MINIMUM_FPS),
                all=summarize(frames, 1, FRAME_COUNT),
                phases={name: summarize(frames, *bounds) for name, bounds in PHASES.items()},
                work={key: dict(min=min(w[key] for w in work), max=max(w[key] for w in work))
                      for key in WORK_COUNTERS},
                deviceLocalMemory=dict(samples=memory, peakUsageBytes=max(m["usageBytes"] for m in memory)))
