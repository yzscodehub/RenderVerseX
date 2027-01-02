"""Add the camera-motion rejection labels to one verified Hybrid shader package."""
import argparse
import importlib.util
import os
from pathlib import Path
import re
import shutil
import sys

import numpy as np

HERE = Path(__file__).resolve().parent
MOTION = HERE.parents[1]/"DynamicGI/Reflections/CameraMotion"
SCHEMA = "RVX.PathReference.HybridHistoryCook.v1"


def dependencies():
    # The capture driver already owns modules named cook, compare, etc.
    # Load the two cooks by file and restore all sibling imports on return.
    names = ("room", "lights", "probes", "response", "layered", "compare", "study", "catalog_parity",
             "cook", "quality", "ages", "reasons")
    previous = sys.path.copy()
    saved = {k: sys.modules.pop(k, None) for k in names}
    try:
        spec = importlib.util.spec_from_file_location("hybrid_control", HERE/"cook.py")
        control = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(control)
        sys.path.insert(0, str(MOTION))
        import reasons
        paths = [Path(sys.modules[k].__file__).resolve() for k in names]
        control.check(all(p.is_relative_to(control.GI) for p in paths) and
                      Path(reasons.__file__).resolve() == MOTION/"reasons.py" and
                      Path(reasons.cook.__file__).resolve() == MOTION/"cook.py", "Wrong history toolchain")
        return control, reasons, paths
    finally:
        sys.path[:] = previous
        for k, module in saved.items():
            sys.modules.pop(k, None)
            if module is not None:
                sys.modules[k] = module


hybrid, reasons, MODULES = dependencies()
REASONS = reasons.REASONS
LABELS = ("accepted", "depthOrViewport", "other")
ROOT, HOME, TREE = hybrid.ROOT, hybrid.HOME, hybrid.TREE
check, sha, inventory = hybrid.check, hybrid.sha, hybrid.inventory


def presentation(source):
    # No history defaults to blue. Observe the final weight after stationary
    # coverage, reactive rejection and the prior-depth test have all run.
    start = "    float stochasticCount = 1.0;"
    blend = "        resolved = lerp(current, history, historyWeight);"
    output = "    output.HistoryColorCandidate = float4(historyCandidate,"
    check("observedReason" not in source and "presentationLabel" not in source, "Expected clean TAA shader")
    text = reasons.once(source, start, "    float3 presentationLabel = float3(0,0,1);\n"+start)
    text = reasons.once(text, blend, blend+"""
        presentationLabel = historyWeight > 0.0 ? float3(1,0,0) :
            ((!previousUVInBounds || !depthMatches) ? float3(0,1,0) : float3(0,0,1));""")
    return reasons.once(text, output, """    if (!opaqueRefraction && ResolvePolicy.z < 0.5)
        output.ResolvedColor.rgb = presentationLabel;
"""+output)


def classify_presentation(rgb):
    check(rgb.shape == (1440, 2560, 3) and rgb.dtype == np.uint8, "Expected 2K RGB8 presentation")
    ordered = np.sort(rgb, axis=2)
    check(ordered[:, :, 2].min() >= 64 and (ordered[:, :, 2]-ordered[:, :, 1]).min() >= 32,
          "Ambiguous presentation history labels")
    return np.argmax(rgb, axis=2).astype(np.uint8)


def check_package(stock, shaders, changed, program):
    check(bool(stock) and stock.keys() == shaders.keys() and set(changed) == {program} and
          {k: v for k, v in shaders.items() if stock[k] != v} == changed, "Expected only the TAA diagnostic")


def inputs(pair, backend):
    check(backend in ("dx12", "vulkan") and re.fullmatch("[a-z][a-z0-9-]{0,36}", pair), "Invalid control")
    folder = HOME/pair
    receipt = folder/"result.json"
    package = folder/"hybrid/Shaders"
    check(receipt.resolve(strict=True) == receipt and package.resolve(strict=True) == package, "Redirected control")
    proof = reasons.read(receipt)
    target = "DX12" if backend == "dx12" else "Vulkan"
    arm = proof["arms"]["hybrid"]
    check(proof["schema"] == hybrid.SCHEMA and proof["passed"] is True and proof["backend"] == backend and
          arm["mode"] == hybrid.MODES["hybrid"] and proof["coatMaterials"] == hybrid.room_inputs()[0] and
          proof["stock"] == inventory(TREE/"Tests/Fixtures/Gfx25CandidateShaders"/target) and
          arm["shaders"] == inventory(package), "Unverified Hybrid package or backend")
    hybrid.check_package(proof["stock"], arm["shaders"], arm["changed"], proof["primary"],
                         proof["producer"], proof["resolve"], proof["extra"])
    pins = {ROOT/k: v for k, v in proof["pins"].items()}
    for p in [receipt, Path(__file__).resolve(), Path(hybrid.__file__), *MODULES]:
        pins.setdefault(p, sha(p))
    check(all(p.is_relative_to(ROOT) and p.resolve(strict=True) == p and sha(p) == v for p, v in pins.items()),
          "Changed Hybrid inputs")
    return package, arm["shaders"], pins


def variant(root, backend, transform, stock_root, stock, pins):
    program, candidate = reasons.compile_pixel(root, backend, transform, stock_root)
    check(program in stock, "TAA key absent from control")
    package = root/"Shaders"
    shutil.copytree(stock_root, package)
    check(inventory(package) == stock, "Incomplete control copy")
    shutil.copyfile(candidate, package/program)
    changed = {program: sha(candidate)}
    shaders = inventory(package)
    check_package(stock, shaders, changed, program)
    for p in (root/"pixel.rvxshadercatalog.json", root/"control"/program,
              root/"source"/reasons.cook.PROGRAM, candidate):
        pins[p] = sha(p)
    return program, dict(changed=changed, shaders=shaders)


def main(tag, backend, pair):
    root = HOME/tag
    check(__debug__ and ROOT == Path.cwd() and HOME.resolve(strict=True) == HOME and tag != pair and
          re.fullmatch("[a-z][a-z0-9-]{0,36}", tag) and not os.path.lexists(root), "Expected fresh Reference tag")
    stock_root, stock, pins = inputs(pair, backend)
    root.mkdir()
    report = dict(schema=SCHEMA, passed=False, backend=backend, pair=pair, stock=stock, reasons=REASONS)
    try:
        program, gi = variant(root, backend, reasons.instrument, stock_root, stock, pins)
        display = root/"Presentation"
        display.mkdir()
        key, scene = variant(display, backend, presentation, stock_root, stock, pins)
        check(key == program and scene["changed"] != gi["changed"] and inventory(root/"Shaders") == gi["shaders"]
              and inventory(stock_root) == stock and all(sha(p) == h for p, h in pins.items()), "History inputs changed")
        report.update(program=program, **gi, presentation=dict(**scene, labels=LABELS),
                      pins={p.relative_to(ROOT).as_posix(): h for p, h in pins.items()}, passed=True)
        print("Verified", backend, pair, program, flush=True)
    except Exception as exc:
        report["failure"] = f"{type(exc).__name__}: {exc}"
        raise
    finally:
        hybrid.write(root/"result.json", report)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--backend", required=True, choices=("dx12", "vulkan"))
    parser.add_argument("--pair", required=True)
    main(**vars(parser.parse_args()))
