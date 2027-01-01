"""Audit the two inspection-light switches in four registered Northline walkthrough windows."""
import argparse
import json
from pathlib import Path
import re
import statistics

import history_parity as history
import matrix
from matrix import checked_bytes, checksum, digest, expect, parse, require, uint, write_output
from scene_outliers import registered
import scene_transport as scene
import analyze_temporal_window as temporal


NAME = "roadside-station"
STEM = NAME + "-deferred"


def switch_report(report, end, rows):
    temporal.validate_northline_event(rows, end)
    event = temporal.NORTHLINE_EVENTS[end]
    on = event == 390
    flags = report["enabledFeatures"]
    require(isinstance(flags, list) and flags.count("RoadsideStationSwitchReached") == 1 and
            flags.count("RoadsideStationInspectionLightsOn") == int(on) and
            flags.count("RoadsideStationInspectionLightsOff") == int(not on), "Wrong inspection switch state")
    values = {}
    for text in report["resourceDiagnostics"]:
        match = re.fullmatch(r"roadside\.([a-z0-9_]+)=(.*)", text)
        if match:
            require(match[1] not in values, "Duplicate Northline diagnostic")
            values[match[1]] = match[2]
    toggles, candela, shadows = (1, 814, 2) if on else (2, 0, 0)
    expect(values, walkthrough_tick=str(end), inspection_toggle_count=str(toggles), entered_office="1",
           entered_bay="1")
    require(re.fullmatch(str(candela) + r"(?:\.0+)?", values["inspection_total_candela"]),
            "Incorrect inspection intensity")
    position = [int(values["position_x_mm"]), int(values["position_z_mm"])]
    require(abs(position[0] - 3080) <= 20 and abs(position[1] - 20) <= 20, "Camera missed the switch")
    d = report["renderDiagnostics"]
    expect(d, spotShadowRequestedCount=shadows, localShadowRequestCount=shadows, pointShadowRequestedCount=0,
           localShadowAtlasReady=on, localShadowCasterDrawCount=rows[-1]["localShadowDraws"],
           spotLightRequestedCount=9 if on else 4, spotLightAdmittedCount=9 if on else 4,
           pointLightAdmittedCount=1, spotLightOverflowCount=0, pointLightOverflowCount=0)
    require(d["sceneGI"] == rows[-1]["sceneGI"], "Switch report does not describe the last frame")
    return dict(eventTick=event, switch="on" if on else "off", positionMm=position,
                inspectionToggleCount=toggles, inspectionCandela=candela,
                finalSpotShadowRequests=shadows, finalLocalShadowAtlasReady=on,
                offKey=rows[0 if on else -1]["sceneGI"]["lightContentKey"],
                onKey=rows[-1 if on else 0]["sceneGI"]["lightContentKey"])


def observe(root, rows, event):
    frames = []
    for row in rows:
        gi, stats = row["diffuseGI"], row["sceneGI"]
        frames.append(dict(tick=row["tick"], frameSequence=row["frameSequence"],
                           sceneRevision=row["sourceSceneRevision"], imageSha256=row["imageSha256"],
                           lightContentKey=stats["lightContentKey"], spotCount=stats["spotCount"],
                           localShadowDraws=row["localShadowDraws"], giHistorySampled=gi["historySampled"],
                           giHistoryCommitted=gi["historyCommitted"], taaHistorySampled=row["historySampled"],
                           taaHistoryResetReasons=row["historyResetReasons"],
                           meanY8=float(temporal.frame_luma(root, row).mean())))
    before = [f["meanY8"] for f in frames if f["tick"] < event]
    after = [f["meanY8"] for f in frames if f["tick"] > event]
    change = frames[len(before)]
    restored = next(f for f in frames if f["tick"] > event and f["giHistorySampled"])
    return dict(frames=frames, eventSequence=change["frameSequence"], firstResampledTick=restored["tick"],
                giResampleDelayTicks=restored["tick"] - event, meanY8Before=statistics.mean(before),
                meanY8AtSwitch=change["meanY8"], adjacentDeltaY8=change["meanY8"] - before[-1],
                meanY8After=statistics.mean(after), lastMinusBeforeY8=after[-1] - before[-1])


def validate_states(states):
    require(set(states) == set(scene.APIS), "Missing Northline backend")
    reference = states["dx12"][401]
    for api, windows in states.items():
        require(set(windows) == set(temporal.NORTHLINE_EVENTS), "Missing Northline event")
        for end, state in windows.items():
            expect(state, eventTick=temporal.NORTHLINE_EVENTS[end], positionMm=reference["positionMm"],
                   offKey=reference["offKey"], onKey=reference["onKey"])
            require(state["offKey"] != state["onKey"], f"No change in {api} light identity")


def select_runs(retries):
    runs = {f"scene-north-event-{end}-{api}": f"scene-north-event-{end}-{api}"
            for api in scene.APIS for end in temporal.NORTHLINE_EVENTS}
    for retry in retries:
        base, marker, version = retry.rpartition("-r")
        require(marker and re.fullmatch("[1-9][0-9]*", version) and base in runs and runs[base] == base,
                "Invalid or repeated Northline retry identity")
        runs[base] = retry
    return runs


def collect(retries=()):
    runs = select_runs(retries)
    ledger = parse(checked_bytes(scene.ROOT / "feature_list.json"))
    executable = digest(checked_bytes(scene.EXE))
    package = scene.BIN / "Assets" / matrix.PACKAGES[NAME]
    catalog = package / "catalog.json"
    manifest = package / "renderverse-samples.json"
    catalog_raw, manifest_raw = checked_bytes(catalog), checked_bytes(manifest)
    catalog_ids = [asset["id"] for asset in parse(catalog_raw)["assets"]]
    doc = parse(manifest_raw)
    fixed = matrix.read_fixed_time(doc, NAME)
    entry, = (item for item in doc["samples"] if item["id"] == NAME)
    require(temporal.NORTHLINE_EVENTS.keys() <= set(entry["captureTicks"]), "Undeclared event endpoint")
    states, shaders = {}, {}
    identities = {}
    for api in scene.APIS:
        states[api] = {}
        for end in temporal.NORTHLINE_EVENTS:
            run = runs[f"scene-north-event-{end}-{api}"]
            root = scene.CAPTURES / run
            study, pin = registered(root / "study.json", ledger, run)
            current, rows = temporal.read_northline_event(root)
            require(study == current, "Changed Northline study")
            expect(study, backend=api, captureTick=end, preset=matrix.PRESET, configuration="Release",
                   visualApproval=False, width=2560, height=1440, runId=run)
            require(checksum(study["executableSha256"], "program") == executable and
                    re.fullmatch(r"[0-9a-f]{40}", study["sourceCommit"]), "Changed program or invalid source")
            require(identities.setdefault("sourceCommit", study["sourceCommit"]) == study["sourceCommit"],
                    "Mixed source commits")
            shader = scene.BUILD / "Tests/Fixtures/Gfx25CandidateShaders" / history.BACKENDS[api]
            inventory = digest(json.dumps(study["shaders"], separators=(",", ":")).encode())
            proof = history.check_shaders(study, shader, {"inventorySha256": inventory}, False)
            shader_id = dict(inventorySha256=inventory, shaderFixtureSha256=proof)
            require(shaders.setdefault(api, shader_id) == shader_id, "Mixed shader generations")
            item, = study["results"]
            report_path = root / (STEM + ".json")
            expect(item, scene=NAME, pipeline="deferred", report=str(report_path), catalog=str(catalog))
            require(checksum(item["catalogSha256"], "catalog") == digest(catalog_raw), "Changed asset catalog")
            sample = parse(checked_bytes(report_path, item["reportSha256"]))
            expect(sample, assetId=scene.SCENES[NAME][0], assetLoaded=True, diagnostics=True,
                   screenshotPath=str(root / (STEM + ".ppm")))
            expect(sample["visualContractReceipt"], manifestContentSha256=digest(manifest_raw),
                   fixedTimeNumerator=1, fixedTimeDenominator=60, deterministicSeed=fixed["deterministicSeed"])
            matrix.asset_location(sample, str(catalog), declared_root=str(package), manifest=str(manifest))
            assets = history.check_assets(sample, package)
            require(sorted(assets) == sorted(catalog_ids) and identities.setdefault("assets", assets) == assets,
                    "Missing or changed cooked assets")
            launch = parse(checked_bytes(root / (STEM + "-launch.json"), item["launchSha256"]))
            require("--borderless-window" in launch["arguments"], "Missing borderless capture")
            scene.check_native(parse(checked_bytes(root / (STEM + "-native.json"), item["nativeSha256"])), api)
            scene.check_log(checked_bytes(root / (STEM + ".log"), item["logSha256"]).decode("utf8", "replace"), api)
            state = switch_report(sample, end, rows)
            state.update(run=run, studySha256=pin, **{key: item[key] for key in
                         ("reportSha256", "windowSha256", "imageSha256", "launchSha256", "nativeSha256", "logSha256")})
            state.update(observe(root, rows, state["eventTick"]))
            states[api][end] = state
    validate_states(states)
    return dict(schema="RVX.NorthlineSwitchEvents.v1", passed=True, camera="walkthrough",
                executableSha256=executable, catalogSha256=digest(catalog_raw), manifestSha256=digest(manifest_raw),
                shaders=shaders, observations=states, **identities,
                scope="Each window observes one switch. Shadow draws are per frame. Shadow requests and atlas "
                      "readiness are final-frame observations. GI resampling is distinct from TAA history. "
                      "Displayed RGB8 luma includes all lighting and post processing. These observations cannot "
                      "establish physical convergence or isolate indirect illumination.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--retry", action="append", default=[], help="Full registered ID of a replacement attempt")
    args = parser.parse_args()
    result = collect(args.retry)
    write_output(args.output, result)
    print({api: {end: state["adjacentDeltaY8"] for end, state in windows.items()}
           for api, windows in result["observations"].items()})
