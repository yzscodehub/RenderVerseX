"""Reconcile the two-camera N0 study without launching the engine or accepting partial evidence."""
import argparse
from pathlib import Path

import numpy as np

import profile_gorge as profile
import query_rows
from run_gorge import HOME, STEM, digest, read, require, write

MESHES = ("211", "212")
SLOTS = (453, 454)
LAYERS = ("gbuffer", "cascade0", "cascade1", "cascade2")
SIMPLE = ["dcfe4dbb2ca02a43.rvxshader"]
STRIDES = (4, 4, 8, 4, 4)


def compare_attachments(full, lite, slots=SLOTS):
    """Check final pixel ownership independently of draw-order occlusion samples."""
    require(len(full) == len(lite) == 5 and len(set(slots)) == 2, "Expected five attachments and two slots")
    extent = full[3].shape
    for i, (a, b) in enumerate(zip(full, lite)):
        dtype = np.dtype("<u" + str(STRIDES[i]))
        require(a.dtype == b.dtype == dtype and a.shape == b.shape == extent, f"MRT {i} layout mismatch")
    for i in (2, 3, 4):
        require(np.array_equal(full[i], lite[i]), f"Emissive/identity/device depth changed at attachment {i}")
    require(np.isfinite(full[4].view("<f4")).all(), "Nonfinite device depth")
    wall, control = (full[3] == slot for slot in slots)
    targets = wall | control
    for i in (0, 1):
        changed = full[i] != lite[i]
        require(np.array_equal(changed, targets), f"Target/exterior mask differs at MRT {i}")
    result = {mesh: int(mask.sum()) for mesh, mask in zip(MESHES, (wall, control))}
    require(min(result.values()) > 0, "Empty material mask")
    return result


def raw_pixels(directory, request):
    planes = []
    for i, stride in enumerate(STRIDES):
        p = directory / f"gbuffer-{request}-{i}.bin"
        require(p.stat().st_size == 2560 * 1440 * stride, f"Truncated {p}")
        planes.append(np.memmap(p, dtype=f"<u{stride}", mode="r", shape=(1440, 2560)))
    return planes


def check_profile(directory, receipt, *, wall_count=460416, omit_wall=False):
    kind, view, run = (receipt[k] for k in ("kind", "view", "runId"))
    launch = read(directory / "launch.json")
    shader_root = Path(launch["args"][launch["args"].index("--cooked-shader-root") + 1])
    presented = profile.check_sample(directory, dict(runId=run, kind=kind, view=view, shaderRoot=shader_root))
    if kind == "passes":
        raw = (directory / "gpu-passes.json").read_bytes()
        data, physical, draws = profile.check_passes(raw, receipt["sourceCommit"], run, view, presented)
    else:
        require(kind == "bench", "Unexpected profile scope")
        data, physical, draws = profile.check_bench(read(directory / "frames.json"), run, view, presented)
    setting = launch["settings"].get("RVX_N1_BOUNDS")
    if setting is not None or omit_wall:
        require(setting in ("base", "dop") and omit_wall == (setting == "dop" and view == "forest"),
                "Bound profile receipt and omission scope disagree")
        profile.check_bound_work(data, kind, view, omit_wall=omit_wall)
    guard = profile.check_guards(profile.read_guards(directory / "guards.csv"), physical, draws, view,
                                 wall_count=wall_count, omit_wall=omit_wall)
    require(guard == receipt["guard"] and data == receipt["timing"], "Guard or timing summary drift")
    return data


def audit(view, bindings):
    def consume(tag, lite=False):
        directory = HOME / tag
        receipt = read(directory / "result.json")
        require(receipt["passed"] is True and receipt["view"] == view and
                receipt["changedPrograms"] == (SIMPLE if lite else []), f"Wrong arm at {tag}")
        files = receipt["files"]
        require(set(files) | {"result.json"} == {p.name for p in directory.iterdir() if p.is_file()},
                f"File inventory mismatch for {tag}")
        for filename, value in files.items():
            require(Path(filename).name == filename and digest(directory / filename) == value, filename)
        launch = read(directory / "launch.json")
        require(launch["executableSha256"] == receipt["executableSha256"], "Mixed executables")
        bindings[tag] = digest(directory / "result.json")
        if "native.json" in files:
            native = read(directory / "native.json")
            require(native["passed"] and native["messageCount"] == 0, f"Native messages in {tag}")
            window = read(directory / (STEM + "-window.json"))
            require(window["frames"] == receipt["frames"] and len(receipt["frames"]) == 3,
                    "Physical frame window mismatch")
            for row in receipt["frames"]:
                require(files[row["image"]] == row["imageSha256"].lower(), "Unexpected final frame")
        return receipt

    original = consume("stock-" + view)
    updated = consume("post-" + view)
    def colors(receipt):
        return [(r["tick"], r["jitterX"], r["jitterY"], r["imageSha256"].lower()) for r in receipt["frames"]]
    require(colors(original) == colors(updated), f"The production renderer changed {view} pixels")
    projection_path = HOME / f"pinned-{view}.json"
    projection = read(projection_path)
    bindings[projection_path.name] = digest(projection_path)
    raw, arms, traces = {}, {}, {}
    for arm in ("full", "lite"):
        for mode in ("stats", "time", "buffer"):
            tag = (f"{arm}-{mode}-{view}" if mode != "buffer" else
                   "fixed-hero" if arm == "full" and view == "hero" else f"buffer-{arm}-{view}")
            raw[arm, mode] = consume(tag, arm == "lite")
            directory = HOME / tag
            report = query_rows.read_capture(directory, projection)
            require(report["mode"] == ("time" if mode == "time" else "stats"), "Wrong query mode")
            require([report["targetMaterials"][m]["materialSlot"] for m in MESHES] == list(SLOTS),
                    "Runtime slot mismatch")
            if arm == "full":
                require(colors(raw[arm, mode]) == colors(original), "Inserted queries changed stock pixels")
            else:
                require(all(a[-1] != b[-1] for a, b in zip(colors(raw[arm, mode]), colors(original))),
                        "Inactive reduced pixel variant")
            arms[arm, mode] = report
            if mode == "buffer":
                traces[arm] = directory
        require(colors(raw[arm, "stats"]) == colors(raw[arm, "buffer"]) == colors(raw[arm, "time"]),
                "Audit copy or timestamp pass changed final colors")
    require(len({r["drawSignature"] for r in arms.values()}) == 1, "Cross-arm Direct draw signature mismatch")
    require(len({raw[arm, mode]["executableSha256"] for arm in ("full", "lite") for mode in ("stats", "time")}) == 1,
            "Different counter/timestamp binaries")
    require(raw["full", "buffer"]["executableSha256"] == raw["lite", "buffer"]["executableSha256"],
            "Different attachment binaries")
    if view == "hero":
        whole = consume("whole-hero")
        for name, sha in raw["full", "buffer"]["files"].items():
            if name.endswith((".bin", ".ppm")):
                require(whole["files"][name] == sha, "Scoped readback differs from whole-resource control")

    frames, vs_differences = [], []
    for i in range(3):
        counters = arms["full", "stats"]["frames"][i]
        lite = arms["lite", "stats"]["frames"][i]
        copies = [arms[arm, "buffer"]["frames"][i] for arm in ("full", "lite")]
        masks = compare_attachments(*(raw_pixels(traces[arm], entry["requestId"])
                                      for entry, arm in zip(copies, ("full", "lite"))))
        geo = projection["frames"][i]
        require(counters["tick"] == geo["tick"], "Projection tick drift")
        inspected = {}
        for layer in LAYERS:
            source = counters["layers"][layer]
            group = {}
            for mesh in MESHES:
                measured = source["byMesh"][mesh]
                for scope, entry in zip(("lite", "bufferFull", "bufferLite"), (lite, *copies)):
                    other = entry["layers"][layer]["byMesh"][mesh]
                    require(comparable(measured) == comparable(other),
                            f"Geometry or passed samples changed at {view}/{i}/{layer}/{mesh}")
                    # Invocations measure work. They can vary even when the
                    # exact input, clipping and occlusion samples agree.
                    for before, after in zip(measured["draws"], other["draws"]):
                        x, y = before["counters"]["vs"], after["counters"]["vs"]
                        if x != y:
                            vs_differences.append(dict(tick=counters["tick"], layer=layer, mesh=mesh,
                                                       node=before["sourceNodeIndex"], arm=scope, full=x, actual=y))
                item = {k: measured[k] for k in ("drawCount", "submittedTriangles", "counters")}
                item["perDraw"] = [dict(node=d["sourceNodeIndex"], draw=d["draw"], **d["counters"])
                                   for d in measured["draws"]]
                item["timedDrawMs"] = {a: arms[a, "time"]["frames"][i]["layers"][layer]["byMesh"][mesh]["drawMs"]
                                       for a in ("full", "lite")}
                if layer == "gbuffer":
                    bounds = geo["byMesh"][mesh]
                    nodes = sorted(d["node"] for d in item["perDraw"])
                    require(bounds["frustumCandidateNodes"] == nodes and
                            bounds["boundsCandidateTriangles"] == measured["submittedTriangles"],
                            f"Projected/actual draw membership differs for {mesh}")
                    item["ownershipPixels"] = masks[mesh]
                    item["projection"] = bounds
                    item["litePS"] = lite["layers"][layer]["byMesh"][mesh]["counters"]["ps"]
                group[mesh] = item
            inspected[layer] = dict(draws=source["drawCount"], meshes=group)
        frames.append(dict(tick=counters["tick"], layers=inspected,
                           identities={arm+"-"+mode: {k: r["frames"][i][k]
                                      for k in ("frameSequence", "requestId", "completionValue")}
                                      for (arm, mode), r in arms.items()}))

    timings = {}
    hosts = {}
    for epoch in ("", "post-"):
        for kind in ("passes", "bench"):
            for arm in ("full", "lite"):
                if not epoch and kind == "bench" and arm == "lite":
                    continue
                tag = epoch + f"{kind}-{arm}-{view}"
                r = consume(tag, arm == "lite")
                require(hosts.setdefault(epoch, r["executableSha256"]) == r["executableSha256"],
                        "Profile host drift within an epoch")
                metric = check_profile(HOME / tag, r)
                if kind == "passes":
                    totals = {row["passName"]: row for row in metric["perFrameTotalsByName"]}
                    metric = {"terminal": metric["terminal"], "gbuffer": totals["GBufferPass"],
                              "shadow": totals["ShadowPass"]}
                timings[epoch + f"{kind}-{arm}"] = dict(measures=metric, guard=r["guard"], timeline=r["timeline"])
    return dict(frames=frames, vsDifferences=vs_differences, profiles=timings, drawSignature=arms["full", "stats"]["drawSignature"],
                timeshares="Independent GraphicsOnly, normal benchmark and per-draw query windows",
                inputMeshes=projection["meshes"], preStock=original["stockSha256"], postStock=updated["stockSha256"])


def comparable(group):
    return [(d["sourceNodeIndex"], d["draw"], *(d["counters"][key] for key in
             ("iaVertices", "iaPrimitives", "clipIn", "clipOut", "samples"))) for d in group["draws"]]


def graph_check(bindings):
    bad = read(HOME / "buffer-full-hero/native.json")
    ids = [m["id"] for m in bad["messages"]]
    require(not bad["passed"] and sorted(ids) == [527]*3 + [538]*3 and
            all("SceneDepthBuffer" in m["description"] for m in bad["messages"]), "Wrong red raster control")
    bindings["buffer-full-hero/native.json"] = digest(HOME / "buffer-full-hero/native.json")
    before, after = [read(HOME / tag / "result.json") for tag in ("buffers", "graphfix")]
    for tag in ("buffers", "whole", "graphfix", "measured", "lite", "profile", "post-profile"):
        bindings[tag] = digest(HOME / tag / "result.json")
    common = [p for p in (HOME / "buffers").glob("*.attachments.cpp")]
    require(len(common) == 6 and all(digest(p) == digest(HOME / "graphfix" / p.name) for p in common),
            "Changed attachment recording sources")
    require(set(before["inputs"]) == set(after["inputs"]), "Host input set changed")
    changed = [p for p in before["inputs"] if before["inputs"][p] != after["inputs"][p]]
    require(len(changed) == 1 and Path(changed[0]).name.lower() == "rvx_rendergraph.lib", changed)
    return dict(before=before["inputs"][changed[0]], after=after["inputs"][changed[0]],
                rejectedErrors=ids, matchedAttachments=15)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    receipts = {}
    graph = graph_check(receipts)
    shots = {v: audit(v, receipts) for v in ("hero", "forest")}
    write(args.output, dict(schema="RVX.GorgeGeometry.Attribution.v1", receipts=receipts,
                           graph=graph, views=shots, passed=True))
    print("Verified both cameras, five attachments per frame and isolated profiling windows",
          digest(args.output))


if __name__ == "__main__":
    main()
