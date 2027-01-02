"""Replay an isolated Northline G2.9.1 capture against its actual graph and GBuffer."""
from pathlib import Path

import numpy as np

from analyze import check_light, check_transport, read_capture, stats
from coverage_projection import ACCEPTED, CACHED, PANELS, check_projection
from coverage_taps import LAYOUTS, check_taps
from optics import _witnesses
from run import COVERAGE_HOME, MOTION_HOME, digest, read


NO_SURFACE = 0xffffffff
RECORD_BYTES = 1970848
IDS = {"wall": 1, "floor": 2, "seam": 3}


def check_schedule(meta, words, grid, variant):
    """A field may be read only after all eight batches for this pose complete."""
    if variant in ("reference", "baseline"):
        assert np.all(words[:, 18] == (3 if variant == "baseline" else 0))
        assert not meta[:, 6:8].any() and not words[:, 16:18].any()
        assert not words[:, [57, 63]].any() and not grid.view("<u4").any()
        return []

    ticks = np.arange(1, 121)
    generation = np.where((ticks >= 65) & (ticks < 90), 2, 1)
    assert np.array_equal(meta[:, 6], generation)
    buffers = set()
    starts = []
    for serial in (1, 2):
        indices = np.flatnonzero(generation == serial)
        ids = set(meta[indices, 7].tolist())
        assert len(ids) == 1 and 0 not in ids and ids.isdisjoint(buffers)
        buffers.update(ids)
        jobs = words[indices, 16:19]
        assert np.array_equal(jobs[:8, 0], np.arange(0, 256, 32))
        assert np.all(jobs[:8, 1:] == [32, 2]) and np.all(jobs[8:, :2] == [256, 0])
        first = int(np.flatnonzero(jobs[:, 2] == 1)[0])
        assert 8 <= first <= 11
        assert np.all(jobs[:first, 2] == 2) and np.all(jobs[first:, 2] == 1)
        starts.append(int(ticks[indices[first]]))
        if grid is not None:
            field = grid.reshape(120, 256, 4).view("<u4")
            assembled = np.zeros((256, 4), dtype="<u4")
            for j, i in enumerate(indices[:8]):
                rows = slice(j*32, (j+1)*32)
                batch = field[i, rows]
                assert not field[i, :j*32].any() and not field[i, (j+1)*32:].any()
                assert (batch[:, 3] != 0).all()
                real = batch[:, 3] != NO_SURFACE
                assert int(real.sum()) == int(words[i, 63])
                assert not batch[~real, :3].any()
                rgb = batch[real, :3].view("<f4")
                assert np.isfinite(rgb).all() and (rgb >= 0).all()
                assembled[rows] = batch
            assert not field[indices[8:first]].any()
            assert (field[indices[first:]] == assembled).all(), "field differs from its accepted generation"
    return starts


def check_counters(panel, words, spp, slices):
    spec = PANELS[panel]
    assert np.all(words[:, 52] == 0x47323931) and not words[:, [1, 4, 55]].any()
    assert np.all(words[:, 56] == IDS[panel])
    assert (words[:, 59:63] == [*spec.origin, *spec.size]).all()
    assert ((words[:, 9] > 0) == (slices == 8)).all()
    assert (words[:, 10] > 0).all() and (words[:, 11] == slices).all()
    assert np.all((words[:, 8] > 0) & (words[:, 8] <= 30720))
    assert (words[:, 57:59].sum(1) == words[:, 8]).all()
    assert (words[:, 63] <= words[:, 54]).all()
    assert np.array_equal(words[:, 57] > 0, words[:, 18] == 1)
    lit = words[:, 27].view("<f4") != 0
    assert np.array_equal(words[:, 32], words[:, 58]*lit*spp)
    assert np.array_equal(words[:, 40], words[:, 63]*256*64)
    assert not words[~lit, 0].any()
    check_transport(words)


def check_exposure(words, pixels):
    maximum = 0.
    for row, px in zip(words, pixels, strict=True):
        flags = px[:, 3].view("<u4")
        selected = (flags & ACCEPTED) != 0
        cached = (flags & CACHED) != 0
        assert selected.sum() == row[8] and cached.sum() == row[57]
        assert not np.any(cached & ~selected)
        assert not px[~selected, 12:16].any()
        samples = px[selected, 8:16].astype("d")
        assert np.isfinite(samples).all() and (samples >= 0).all()
        if row[27] == 0:
            assert not samples[:, 4:].any(), "nonzero radiance during lamp-off"
            continue
        assert (samples[:, 4:7].mean(0) > 0).all() and (samples[:, 0] > 0).all()
        expected = samples[:, 4] * float(row[53].view("<f4"))
        irradiance = expected * np.pi / samples[:, 0]
        spacing = np.ldexp(1., np.maximum(np.frexp(irradiance)[1] - 11, -24))
        error = np.abs(samples[:, 7] - expected) * np.pi / (spacing * samples[:, 0])
        maximum = max(maximum, float(error.max()))
    assert maximum <= 1.002, f"composite red error {maximum} FP16 ULP"
    return maximum


def capture(name, panel, variant, seed, *, slices=8, spp=128, layout="uniform", motion=False):
    if not __debug__:
        raise RuntimeError("Capture validation requires assertions")
    lean = variant == "lean"
    home = MOTION_HOME if motion else COVERAGE_HOME
    directory = home/name
    data, meta, view, words, launch, ids = read_capture(
        home, name, variant, seed, spp, 416 if lean else RECORD_BYTES, panel, motion=motion)
    assert int(launch["settings"]["RVX_G291_SLICES"]) == slices
    args = launch["args"]
    cook = Path(args[args.index("--cooked-shader-root")+1]).parent
    recipe = read(cook/"result.json")
    assert recipe["referenceSlices"] == slices and len(recipe["files"]) == 139
    for item, sha in recipe["files"].items():
        assert launch["inputs"][str(cook/"shaders/DX12"/item)] == sha
    assert len(ids) == 3
    native = read(directory/"native.json")
    assert all(native[k] for k in ("available","criticalMessagesVisible"))
    assert not any(native[k] for k in ("retrievalMessageCount","discardedMessageCount",
                                       "warningCount","errorCount","corruptionCount","messages"))
    result = read(directory/"bay.json")
    assert result["visualContractReceipt"]["captureTick"] == 120
    assert result["renderDiagnostics"]["diffuseGICompleted"]
    assert not result["renderDiagnostics"]["diffuseGIInvalidSamples"]
    assert layout == recipe.get("layout", "uniform")
    if not lean:
        assert (words[:, 104] == LAYOUTS[layout]).all()
    columns = 32 if layout in ("wide", "grazing") else 16
    grid = None if lean else data[:, 672:4768].view("<f4").reshape(120,256//columns,columns,4)
    pixels = None if lean else data[:, 4768:].view("<f4").reshape(120,30720,16)
    check_counters(panel, words, spp, slices)
    extra = {}
    if motion:
        from motion_audit import check_motion
        assert not lean
        extra = check_motion(panel, directory, variant, meta, view, words, grid, pixels)
        ready = extra.pop("ready")
    else:
        check_light(meta, words, PANELS[panel].center)
        ready = check_schedule(meta, words, grid, variant)
    trace = meta[:, 9] * 1.e-6
    reduce_ms = words[:, 9] * 1.e-6
    composite = words[:, 10] * 1.e-6
    info = dict(name=name, seed=seed, mode=variant, panel=panel, layout=layout, host=launch["host"],
                cook=digest(cook/"result.json"), result=digest(directory/"result.json"),
                slices=slices, spp=spp, ready=ready, light=int(ids[2]), scene=int(ids[0]),
                traceMs=stats(trace), reduceMs=stats(reduce_ms), compositeMs=stats(composite),
                sumMs=stats(trace+reduce_ms+composite),
                receiverRange=[int(words[:, 8].min()),int(words[:, 8].max())],
                referenceRays=int(words[:, 32:34].sum()), fieldRays=int(words[:, 40:42].sum()),
                primary=int(words[:, 32].sum()), shadow=int(words[:, 33].sum()),
                blocked=int(words[:, 34].sum()), unsupported=int(words[:, 35].sum()),
                coat=int(words[:, 38].sum()), transmission=int(words[:, 39].sum()),
                fieldPrimary=int(words[:, 40].sum()), fieldUnsupported=int(words[:, 43].sum()))
    if pixels is not None:
        info.update(check_projection(panel, view, pixels))
        if motion:
            info.update(extra)
        else:
            info.update(_witnesses(words, words.view("<f4")))
        info.update(check_taps(panel, view, pixels, words, grid))
        info["maxCompositeHalfUlp"] = check_exposure(words, pixels)
    return dict(words=words, view=view, pixels=pixels, grid=grid, seed=seed, meta=meta,
                ms=trace+reduce_ms+composite, info=info, ppm=directory/"bay.ppm")
