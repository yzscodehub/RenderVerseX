"""Audit the pre-event source, the actual content change and any later radiance reads."""
import argparse
import json
from pathlib import Path
import re

import gorge_first_hit as first
import gorge_retrace as replay
import gorge_sampling as audit
import matrix
from matrix import checked_bytes, checksum, digest, expect, parse, require, uint
import radiance_capture as radiance
import scene_transport as scene


# The Gorge observation ends at the transition. It cannot establish recovery.
EVENTS = {"north-event-401": ("roadside-station", 401, 390, 16),
          "north-event-551": ("roadside-station", 551, 540, 16),
          "gorge-event-360": ("rainfall-gorge", 360, 360, 8)}


def evaluate(rows, event):
    """Record genuine failures of the cache policy separately from absent evidence."""
    def table(row):
        return row["sceneGI"]["sampling"]["radianceCache"]

    i, = [index for index, row in enumerate(rows) if row["tick"] == event]
    require(i > 0, "Missing pre-change frame")
    before, current = rows[i-1], rows[i]
    floor = current["frameSequence"]
    previous, start = table(before), table(current)
    require(before["tick"] + 1 == event and before["frameSequence"] + 1 == floor, "Unpaired event")
    lighting = event in (390, 540)
    light_change = before["sceneGI"]["lightContentKey"] != current["sceneGI"]["lightContentKey"]
    checks = dict(actualRevision=current["sourceSceneRevision"] > before["sourceSceneRevision"],
                  lightIdentity=light_change == lighting,
                  previouslyHot=previous["sourceFrame"] > 0 and previous["reused"] > 0,
                  historyRestarted=current["diffuseGI"]["historySampled"] is False,
                  generationAdvanced=start["generation"] > previous["generation"],
                  entirelyCold=all(start[k] == 0 for k in ("sourceFrame", "queries", "hits", "reused")),
                  rebuilt=start["written"] > 0,
                  noRevivedHistory=all(not table(r)["sourceFrame"] or table(r)["sourceFrame"] >= floor
                                       for r in rows[i:]))
    if not lighting:
        checks["meshTablesRebuilt"] = current["sceneGI"]["tablesReused"] is False
    later = [r["tick"] for r in rows[i+1:] if table(r)["sourceFrame"] >= floor and table(r)["reused"]]
    if i + 1 < len(rows):
        checks["resumed"] = bool(later)
    return dict(event=event, checks=checks, passed=all(checks.values()),
                recoveryObserved=bool(later), recoveredAt=later[0] if later else None,
                framesAfterEvent=len(rows) - i - 1)


def event_inputs(prefix, key, api, ledger, product, family):
    require(family in ("radiance", "adaptive"), "Unknown event family")
    mode = "Adaptive" if family == "adaptive" else "Radiance"
    flags = 577 if family == "adaptive" else 321
    reader = audit.temporal.read_adaptive_event if family == "adaptive" else audit.temporal.read_radiance_event
    name, end, tick, count = EVENTS[key]
    run = f"{prefix}-{key}-{api}"
    root = scene.CAPTURES / run
    study, pin = audit.registered(root / "study.json", ledger, run)
    feature, = (f for f in ledger["features"] if f["id"] == "gfx-24")
    task, = (v for v in feature["verification"] if v["id"] == run)
    expect(task, command=f"& ./Samples/RenderVerseSamples/Tools/CaptureRealScenes.ps1 -RunId {run} "
           f"-BuildDir build/win_x64_release -Preset win_x64_release -Configuration Release -Backend {api} "
           f"-Scenes {name} -ShowcaseProfile realtime -Pipelines deferred -RenderPath direct -View walkthrough "
           f"-CaptureTick {end} -Width 2560 -Height 1440 -BorderlessWindow -SceneGI diffuse -SceneGISamples 1 "
           f"-CaptureWindow {count} -SceneGIMask alpha -SceneGIGather -SceneGI{mode} reuse")
    expect(study, backend=api, runId=run, preset=matrix.PRESET, configuration="Release", visualApproval=False,
           captureTick=end, captureWindow=count, cookedShaderRoot=product["shaderRoot"], sceneGISamplingFlags=flags,
           **{"sceneGI"+mode+"Mode": "reuse"})
    require(checksum(study["executableSha256"], "program") == product["executableSha256"], "Host changed")
    observed, rows = reader(root, name)
    require(observed == study, "Study changed during audit")
    item, = study["results"]
    package = scene.BIN / "Assets" / matrix.PACKAGES[name]
    archive = Path(product["archive"])
    installed = archive / package.relative_to(scene.BUILD)
    catalog = package / "catalog.json"
    manifest = installed / "renderverse-samples.json"
    seed = matrix.read_fixed_time(parse(checked_bytes(manifest)), name)["deterministicSeed"]
    expect(item, scene=name, pipeline="deferred", catalog=str(catalog), deterministicSeed=seed,
           report=str(root / (name + "-deferred.json")))
    assets = parse(checked_bytes(installed / "catalog.json", item["catalogSha256"]))
    report = parse(checked_bytes(Path(item["report"]), item["reportSha256"]))
    expect(report["visualContractReceipt"], deterministicSeed=seed, manifestContentSha256=digest(checked_bytes(manifest)),
           fixedTimeNumerator=1, fixedTimeDenominator=60)
    require(sorted(scene.history.check_assets(report, package)) == sorted(a["id"] for a in assets["assets"]),
            "Asset set drift")
    shader = archive / Path(product["shaderRoot"]).relative_to(scene.BUILD)
    inventory = digest(json.dumps(study["shaders"], separators=(",", ":")).encode())
    shader_proof = scene.history.check_shaders(dict(study, cookedShaderRoot=str(shader)), shader,
                                              {"inventorySha256": inventory}, False)
    require(shader_proof == product["shaderFixtureSha256"], "Shader inventory changed")
    raw = checked_bytes(root / (name+"-deferred.log"), item["logSha256"])
    scene.check_log(raw.decode("utf8", "replace"), api)
    return dict(run=run, studySha256=pin, shaderInventorySha256=inventory, frames=rows), raw, seed


def observe(prefix, key, api, ledger, product):
    _, _, tick, count = EVENTS[key]
    observation, raw, seed = event_inputs(prefix, key, api, ledger, product, "radiance")
    rows = observation["frames"]
    entries = radiance.parse_log(raw, count=count)
    for index, row in enumerate(rows, 1):
        table = row["sceneGI"]["sampling"]["radianceCache"]
        request = entries[index]
        expect(request, frame=row["frameSequence"], tick=row["tick"]-1, mode="reuse",
               seed=replay.sampling_phase(row["tick"]-1, seed),
               generation=table["generation"], previous=table["sourceFrame"])
        row["rawSha256"] = request["raw"]
        uint(row, "sourceSceneRevision", minimum=1)
    return dict(observation, **evaluate(rows, tick))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix", required=True)
    parser.add_argument("--backend", choices=scene.APIS, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    result = dict(schema="RVX.RadianceEvents.v1", prefix=args.prefix, backend=args.backend, passed=False,
                  evidenceComplete=False, observations={}, errors=[], performanceQualification=False,
                  visualApproval=False, scope="World-space cache reset at two light changes and one mesh transition. "
                  "Only Northline samples recovery. No direct observation of sources preceding the capture.")
    with args.output.open("x", encoding="utf8") as out:
        try:
            require(re.fullmatch("[A-Za-z0-9][A-Za-z0-9-]*", args.prefix), "Invalid capture prefix")
            ledger = parse(checked_bytes(scene.ROOT / "feature_list.json"))
            product = first.product(args.prefix, args.backend, ledger)
            result["archiveSha256"] = product["archiveSha256"]
            for key in EVENTS:
                item = observe(args.prefix, key, args.backend, ledger, product)
                result["observations"][key] = item
                print(key, item["checks"], item["recoveredAt"])
            require(first.product(args.prefix, args.backend, ledger) == product, "Archive changed")
            result["evidenceComplete"] = True
            result["passed"] = all(item["passed"] for item in result["observations"].values())
        except first.BAD_EVIDENCE as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
            print(result["errors"])
        json.dump(result, out, indent=2, allow_nan=False)
        out.write("\n")
    if not result["passed"]:
        raise SystemExit(1)


if __name__ == "__main__":
    main()
