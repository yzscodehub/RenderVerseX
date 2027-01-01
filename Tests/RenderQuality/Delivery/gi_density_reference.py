"""Use additional full-hit samples to measure sensitivity to the single-sample control."""
import argparse
import json
from pathlib import Path
import re

import adaptive_capture as capture
import gi_energy as energy
import gi_stages
import gorge_sampling as audit
import matrix
from matrix import checked_bytes, checksum, digest, expect, parse, require, uint
import scene_transport as scene
import station_repeat


def density_run(prefix, shot, spp, ledger, product):
    require(shot in energy.SHOTS and spp in (1, 4, 8), "Unexpected density case")
    key = f"{prefix}-{shot}-density-{spp}-dx12"
    name = capture.SHOTS[shot]
    root = scene.CAPTURES/key
    study, pin = audit.registered(root/"study.json", ledger, key)
    task, = (v for f in ledger["features"] if f["id"] == "gfx-24" for v in f["verification"] if v["id"] == key)
    expect(task, command=f"& ./Samples/RenderVerseSamples/Tools/CaptureRealScenes.ps1 -RunId {key} "
           "-BuildDir build/win_x64_release -Preset win_x64_release -Configuration Release -Backend dx12 "
           f"-Scenes {name} -ShowcaseProfile realtime -Pipelines deferred -RenderPath direct "
           "-View hero -CaptureTick 120 -Width 2560 -Height 1440 -BorderlessWindow "
           f"-SceneGI diffuse -SceneGISamples {spp} -CaptureWindow 3")
    expect(study, runId=key, backend="dx12", sceneGI="diffuse", sceneGISamples=spp, captureWindow=3,
           renderPath="direct", showcaseProfile="realtime", view="hero", width=2560, height=1440, captureTick=120,
           configuration="Release", preset=matrix.PRESET, visualApproval=False, cookedShaderRoot=product["shaderRoot"])
    require(not any(k in study for k in ("sceneGISamplingFlags", "shaderRootOverride", "deferredInstancing",
                                        "renderBudgetMiB", "instancingDisabled")), "Unexpected override")
    require(checksum(study["executableSha256"], key) == product["executableSha256"], "Host mismatch")
    current, rows = audit.temporal.read_window(root)
    require(current == study, "Changed density study")
    item, = study["results"]
    expect(item, scene=name, pipeline="deferred")
    stem = name+"-deferred"
    saved = Path(product["archive"])
    package = scene.BIN/"Assets"/matrix.PACKAGES[name]
    archive = saved/package.relative_to(scene.BUILD)
    catalog = parse(checked_bytes(archive/"catalog.json", item["catalogSha256"]))
    manifest = checked_bytes(archive/"renderverse-samples.json")
    seed = matrix.read_fixed_time(parse(manifest), name)["deterministicSeed"]
    shader = saved/Path(product["shaderRoot"]).relative_to(scene.BUILD)
    inventory = digest(json.dumps(study["shaders"], separators=(",", ":")).encode())
    proof = scene.history.check_shaders(dict(study, cookedShaderRoot=str(shader)), shader,
                                        {"inventorySha256": inventory}, False)
    require(proof == product["shaderFixtureSha256"], "Wrong catalog")
    sample = parse(checked_bytes(root/(stem+".json"), item["reportSha256"]))
    expect(sample, diagnostics=True, assetLoaded=True, backend="dx12", **{"pass": True})
    matrix.asset_location(sample, item["catalog"], declared_root=str(package),
                          manifest=str(package/"renderverse-samples.json"))
    assets = scene.history.check_assets(sample, package)
    require(sorted(assets) == sorted(a["id"] for a in catalog["assets"]), "Incomplete density assets")
    scene.check_native(parse(checked_bytes(root/(stem+"-native.json"), item["nativeSha256"])), "dx12")
    log = checked_bytes(root/(stem+".log"), item["logSha256"])
    scene.check_log(log.decode("utf8", "replace"), "dx12")
    expect(item, deterministicSeed=seed)
    visual = sample["visualContractReceipt"]
    expect(visual, deterministicSeed=seed, manifestContentSha256=digest(manifest), fixedTimeNumerator=1,
           fixedTimeDenominator=60, cameraBookmarkId="hero", captureTick=120)
    execution = visual["renderExecutionReceipt"]
    expect(sample["renderDiagnostics"], materialUsedFallback=False, opaqueMaterialFallbackBindingCount=0)
    scene.check_history(execution, sample["renderDiagnostics"], rows[-1]["frameSequence"])
    for tick, row in zip((118, 119, 120), rows, strict=True):
        expect(row, tick=tick, sceneGISamples=spp, historySampled=True, historyResetReasons=0, historyCommitted=True)
        expect(row["diffuseGI"], historySampled=True, historyCommitted=True)
        uint(row, "executedObjectIdHash", minimum=1)
        uint(row, "transparentOrderHash", minimum=1)
        stats, gi = row["sceneGI"], row["diffuseGI"]
        _, lights, tables, _ = scene.SCENES[name]
        expect(stats, **dict(zip(scene.LIGHTS, lights)), **dict(zip(scene.TABLES, tables)))
        scene.check_paths(stats, gi["rays"], gi["hits"], gi["reflectedRays"], spp)
    grids = gi_stages.decode(log, rows)
    return dict(run=key, sourceCommit=study["sourceCommit"], deterministicSeed=seed, studySha256=pin,
                shaderInventorySha256=inventory, shaderFixtureSha256=proof, assets=assets,
                profileHash=execution["profileHash"], finalViewIdentity=execution["viewIdentity"], frames=rows,
                **{k: item[k] for k in audit.event.PINS}), grids


def work(row):
    s, gi = row["sceneGI"], row["diffuseGI"]
    return dict(directions=s["receivers"]*row["sceneGISamples"], rays=gi["rays"], hits=gi["hits"],
                lightEvaluations=s["lightEvaluations"], shadowRays=s["shadowRays"],
                shadowVisible=s["shadowVisible"], transmission=gi.get("transmissionSegments"))


def differences(a, b):
    return audit.differences(a, b, ("sourceCommit", "deterministicSeed", "assets", "finalViewIdentity", "profileHash"))


def compare(a, b, ga, gb, *, equivalent=False):
    mismatch = differences(a, b)
    frames = []
    for x, y, sx, sy in zip(a["frames"], b["frames"], ga, gb, strict=True):
        issues = audit.matched_frame(x, y)
        issues += audit.differences(x, y, station_repeat.ORDER+station_repeat.IDENTITY)
        if equivalent:
            require(x["sceneGISamples"] == y["sceneGISamples"] == 1, "Expected paired one-sample controls")
            if work(x) != work(y):
                issues.append("fullHitWork")
        stages = {}
        for name in gi_stages.STAGES:
            delta = energy.compare_signal(sx[name], sy[name])
            exact = x["linear"][name]["plane"] == y["linear"][name]["plane"]
            require(not exact or not delta["changedTiles"], "Conflicting plane evidence")
            if equivalent and not exact:
                issues.append(name)
            stages[name] = dict(delta, planeExact=exact)
        image, _ = audit.errors(audit.read_rgb(a, x), audit.read_rgb(b, y))
        if equivalent and image["differentPixels"]:
            issues.append("rgb8")
        frames.append(dict(tick=x["tick"], mismatch=issues, planes=stages, rgb8=image))
    require(len(frames) == 3, "Incomplete density comparison")
    return dict(reference=a["run"], trial=b["run"], differences=mismatch, frames=frames,
                matched=not mismatch and all(not f["mismatch"] for f in frames),
                displayWithinLimits=all(f["rgb8"]["passed"] for f in frames))


def collect(result):
    before, after = result["before"], result["after"]
    require(before != after and all(re.fullmatch("[A-Za-z0-9][A-Za-z0-9-]*", p) for p in (before, after)),
            "Invalid variant pair")
    ledger = parse(checked_bytes(scene.ROOT/"feature_list.json"))
    host = {p: capture.first.product(p, "dx12", ledger) for p in (before, after)}
    require(host[before]["executableSha256"] == host[after]["executableSha256"], "Different executables")
    result["archives"] = {p: host[p]["archiveSha256"] for p in (before, after)}
    result["executableSha256"] = host[after]["executableSha256"]
    for shot in energy.SHOTS:
        runs, grids = {}, {}
        for spp in (1, 4, 8):
            label = str(spp)
            state, grid = density_run(after, shot, spp, ledger, host[after])
            runs[label], grids[label] = state, grid
            for row in state["frames"]:
                row["fullHitWork"] = work(row)
        for p in (before, after):
            for arm in (capture.FULL, capture.BASE):
                label = p+"-"+arm
                runs[label], log = capture.capture(f"{p}-{shot}-{arm}-dx12", "dx12", shot, arm, ledger, host[p])
                grids[label] = gi_stages.decode(log, runs[label]["frames"])
        station_repeat.independent(list(runs.values()))
        controls = [compare(runs["1"], runs[p+"-"+capture.FULL], grids["1"], grids[p+"-"+capture.FULL],
                            equivalent=True) for p in (before, after)]
        trials = {k: compare(runs["8"], runs[k], grids["8"], grids[k])
                  for k in ("1", "4", before+"-"+capture.BASE, after+"-"+capture.BASE)}
        paired = all(row["matched"] for row in [*controls, *trials.values()])
        result["shots"][shot] = dict(runs=runs, alphaEquivalence=controls, relativeToEight=trials, comparable=paired)
    require(all(capture.first.product(p, "dx12", ledger) == host[p] for p in host), "Input archive changed")
    result.update(evidenceComplete=True, passed=all(s["comparable"] for s in result["shots"].values()))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--before", required=True)
    parser.add_argument("--after", required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    result = dict(schema="RVX.GIDensityReference.v1", before=args.before, after=args.after, shots={},
                  diagnosticOnly=True, evidenceComplete=False, passed=False, visualApproval=False,
                  performanceQualification=False, errors=[],
                  scope="Passing verifies pairing and one-sample alpha equivalence only. Each density uses "
                        "an independent launch with one seed and three frames. The sequence starts at "
                        "phase*spp, so these are not nested same-tick prefixes. Eight samples do not establish "
                        "convergence. The original one-sample thresholds still apply.")
    with args.output.open("x", encoding="utf8") as out:
        try:
            collect(result)
        except capture.first.BAD_EVIDENCE as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
        json.dump(result, out, indent=2, allow_nan=False)
        out.write("\n")
    print(result["errors"], [(k, v["comparable"]) for k, v in result["shots"].items()])
    if not result["passed"]:
        raise SystemExit(1)


if __name__ == "__main__":
    main()
