"""Audit registered pre/post SceneGI captures and the separate 120-tick Northline range probe."""
import argparse
import json
import math
from pathlib import Path
import re
import struct

import numpy as np

import scene_transport as scene
from scene_transport import (ROOT, CAPTURES, checked_bytes, checksum, digest, expect, history,
                             matrix, parse, require, uint)


BATCH = ROOT/"build/RVXBatch01"
FAILED = "scene-hdr-diagnostic-north"
NORTH = "scene-storage-north"
STEM = "roadside-station-deferred"
SCALE = 16
HALF_MAX = 65504
DARK_MAX = 32
RANGE = re.compile(r"Scene GI range: frame=(\d+), incidentPeak=([0-9.eE+-]+), storedPeak=([0-9.eE+-]+)")


def f32(value):
    return struct.unpack("<f", struct.pack("<f", value))[0]


def half(value):
    return struct.unpack("<e",struct.pack("<e",value))[0]


def precision(value):
    """Model the explicit finite-range gate and round-to-nearest-even binary16 conversion."""
    require(math.isfinite(value) and value >= 0, "Invalid radiance")
    old = half(value) if value <= HALF_MAX else None
    encoded = value / SCALE
    stored = half(encoded) if encoded <= HALF_MAX else None
    restored = stored*SCALE if stored is not None else None
    return dict(incident=value,oldHalf=old,scaled=encoded,newHalf=stored,decoded=restored,
                decodedMinusIncident=None if restored is None else restored-value,
                decodedMinusOld=None if old is None else restored-old,
                underflowToZero=restored == 0 and value > 0)


def numerical():
    # Exhaust the non-negative finite half inputs to isolate the extra loss
    # incurred by a four-stop reduction. This distribution is not a scene.
    changed = zeroed = 0
    maximum = 0.0
    for bits in range(0x7c00):
        value = struct.unpack("<e", struct.pack("<H", bits))[0]
        restored = half(value/SCALE)*SCALE
        changed += int(restored != value)
        zeroed += int(value > 0 and restored == 0)
        maximum = max(maximum,abs(restored-value))
    require(zeroed == 8 and maximum == 2**-21, "Unexpected binary16 rounding")
    return dict(model="CPU IEEE binary16, round to nearest even, gradual underflow. No GPU storage readback.",
                inputHalfCount=0x7c00,changed=changed,zeroed=zeroed,maxAdditionalAbsoluteError=maximum,
                maximumAccepted=HALF_MAX*SCALE,minimumPositiveDecoded=2**-20,
                firstNormalDecoded=2**-10, roundsToZeroThrough=2**-21,
                examples=[precision(x) for x in (0,2**-24,2**-21,2**-20,2**-14,2**-10,0.1,1.0,
                                                  HALF_MAX,HALF_MAX+1,HALF_MAX*SCALE,HALF_MAX*SCALE+1)])


def ranges(text, final, failed_peak=None):
    events = []
    for line in text.splitlines():
        if "Scene GI range:" not in line:
            continue
        match = RANGE.fullmatch(line[line.index("Scene GI range:"):].strip())
        require(match is not None, "Malformed range observation")
        seq = int(match[1])
        peak, scaled = f32(float(match[2])), f32(float(match[3]))
        require((events[-1]["frame"] if events else 0) < seq <= final and
                HALF_MAX < peak <= HALF_MAX*SCALE and scaled == peak/SCALE,
                "Wrong range frame, scale or overflow")
        events.append(dict(frame=seq, reportedPreStore=scaled, **precision(peak)))
    if failed_peak is not None:
        require(any(e["incident"] == f32(failed_peak) for e in events), "No replay of the failed incident peak")
    return events


def differences(before, after):
    require(before.shape == after.shape and before.ndim == 2 and before.shape[1] == 3 and
            before.dtype == after.dtype == np.uint8 and len(before), "Mismatched display frames")
    error = after.astype(np.int16) - before
    def measure(delta):
        if not len(delta):
            return dict(pixels=0)
        peak = np.abs(delta).max(axis=1)
        return dict(pixels=len(delta), changed=int(np.count_nonzero(peak)),
                    beyondOneCode=int((peak>1).sum()), peak=int(peak.max()),
                    meanAbsoluteChannelError=float(np.abs(delta).mean()),
                    meanSignedChannelError=float(delta.mean()), p99MaxChannelError=float(np.percentile(peak,99)))
    reference = before.max(axis=1)
    other = after.max(axis=1)
    dark = reference <= DARK_MAX
    return dict(full=measure(error),dark=measure(error[dark]),nonBlackDark=measure(error[dark & (reference>0)]),
                darkToBlack=int((dark & (reference>0) & (other==0)).sum()),
                blackToNonzero=int(((reference==0) & (other>0)).sum()))


def identity(frame):
    sample = parse(checked_bytes(Path(frame["report"]),frame["reportSha256"]))
    view = sample["visualContractReceipt"]["renderExecutionReceipt"]
    post = view["postProcess"]
    return dict(physicalFrame=frame["frame"], frameCount=sample["frameCount"],
                frameMinusLogicalTick=frame["frame"]-frame["tick"], readiness=sample["readiness"],
                frameIdentity=frame["frameIdentity"], viewIdentity=frame["viewIdentity"],
                cameraCutRevision=sample["renderDiagnostics"]["activeCameraCutRevision"],
                exposureStateContentHash=frame["exposureStateContentHash"],
                jitter=post["currentJitterPixels"],previousJitter=post["previousJitterPixels"],
                aoFieldContentHash=view["ambientOcclusion"]["aoFieldContentHash"],
                historySampled=frame["historySampled"],historyCommitted=frame["historyCommitted"])


def check_pair(a,b):
    for key in ("scene","backend","mode","profile","samples","tick","fixedTime","assets","profileHash",
                "viewIdentity","screen","passes","catalogSha256","bindingCount"):
        require(a[key] == b[key], "Changed capture input "+key)
    for key in (*scene.TABLES,*scene.LIGHTS,"lightContentKey","litReflections","tablesReused"):
        require(a["work"][key] == b["work"][key], "Changed transport input "+key)
    require(a["runId"] != b["runId"], "A replay must have a different receipt")


def compare(a,b):
    check_pair(a,b)
    starts = [identity(f) for f in (a,b)]
    require(starts[0]["cameraCutRevision"] == starts[1]["cameraCutRevision"], "Camera cut mismatch")
    pixels = differences(*[scene.image_bytes(Path(f["image"]),f["imageSha256"]) for f in (a,b)])
    return dict(scene=a["scene"],backend=a["backend"],mode=a["mode"],tick=a["tick"],fixedTime=a["fixedTime"],
                before=a["runId"],after=b["runId"],imageSha256=[f["imageSha256"] for f in (a,b)],
                warmup=starts, warmupDifferences=[k for k in starts[0] if starts[0][k]!=starts[1][k]],
                workBefore=a["work"],workAfter=b["work"],
                workDelta={k:b["work"][k]-a["work"][k] for k in (*scene.WORK,*scene.GI)},
                drawDifferences={k:[v,b["draws"][k]] for k,v in a["draws"].items() if b["draws"][k]!=v},
                exactRGB8=pixels["full"]["changed"]==0, rgb8=pixels)


def ledger_entry(ledger, name):
    feature, = [f for f in ledger["features"] if f["id"] == "gfx-24"]
    plan, = [p for p in feature["verification"] if p["id"] == name]
    record, = [e for e in feature["evidence"] if e["verificationId"] == name]
    expect(record, command=plan["command"])
    return record


def read_study(run, ledger, baseline, exe, short):
    require(re.fullmatch("[a-zA-Z0-9-]+",run), "Unsafe capture name")
    path = CAPTURES/run/"study.json"
    pin = history.registered_hash(path,ledger,run)
    record = ledger_entry(ledger,run)
    study = parse(checked_bytes(path,pin))
    api, mode = study["backend"], study["sceneGI"]
    require(api in scene.APIS, "Unknown API")
    tick, profile, spp = scene.settings(short,mode)
    shader = scene.BUILD/"Tests/Fixtures/Gfx25CandidateShaders"/history.BACKENDS[api]
    expect(study, **matrix.COMMON, schema="RVX.RealSceneStudy",runId=run,executableSha256=exe,
           sourceCommit=baseline["sourceCommit"],probe="none",width=2560,height=1440,captureTick=tick,
           showcaseProfile=profile,sceneGISamples=spp,shortDiagnostic=short,visualApproval=False,
           roomGI=False,roomGIView="beauty",roomGISeed=None,roomExposureEV100=None,cookedShaderRoot=str(shader))
    require(not set(study).intersection(("shaderRootOverride","roomSettingsOverride","roomGlobalIBL","roomGISsr",
            "showcaseTour","deferredInstancing","instancingDisabled","captureWindow","renderBudgetMiB")),
            "Unexpected study override")
    item, = study["results"]
    require(item["scene"] in scene.SCENES, "Unexpected scene")
    # The previous executable and shader fixture are no longer installed.
    # Their historical identity comes from the registered study, not current files.
    entry = dict(runId=run,studySha256=pin,backend=api,mode=mode,
                 shaderFixtureSha256=checksum(study["shaderFixtureSha256"],"fixture"),
                 inventorySha256=digest(json.dumps(study["shaders"], separators=(",",":")).encode()),
                 command=record["command"])
    frame = scene.frame(study,item,baseline,shader,short)
    return entry,json.loads(json.dumps(frame))


def read_report(path, run, ledger, baseline, pin):
    sha = history.registered_hash(path,ledger,run)
    ledger_entry(ledger,run)
    report = parse(checked_bytes(path,sha))
    expect(report,schema="RVX.SceneTransport.v1",passed=True,short=True,errors=[],visualApproval=False,
           performanceQualification=False,adapter=matrix.GPU,baselineSha256=pin,
           catalogs=baseline["catalogs"],sourceCommit=baseline["sourceCommit"])
    require(len(set(report["requested"])) == len(report["requested"]) == 16, "Incomplete run inventory")
    exe = report["executableSha256"]
    checksum(exe,"exe")
    stamps = {}
    for name, archived, row in zip(report["requested"],report["studies"],report["frames"],strict=True):
        entry, actual = read_study(name,ledger,baseline,exe,True)
        require(entry == archived and actual == row, f"Capture evidence drift: {name}")
        signature = {k:entry[k] for k in ("shaderFixtureSha256","inventorySha256")}
        require(stamps.setdefault(entry["backend"],signature) == signature, "Mixed shader generations")
    return scene.validate_matrix(report["frames"]),dict(reportSha256=sha, executableSha256=exe, shaders=stamps)


def check_control(north, ledger, baseline, exe):
    require(north.resolve() == (CAPTURES / NORTH).resolve(), "Unexpected range probe")
    failed_record = ledger_entry(ledger, FAILED)
    require(failed_record["result"] == "failed" and failed_record["exitCode"] != 0, "Missing negative control")
    checked_bytes(ROOT / failed_record["artifact"], failed_record["artifactSha256"])
    failed = CAPTURES / FAILED
    initial = {s: checked_bytes(failed / (STEM + s)) for s in (".log", ".json", "-launch.json", "-native.json")}
    negative = parse(initial[".json"])
    launch = parse(initial["-launch.json"])
    require(negative["pass"] is False and launch["exitCode"] != 0, "Expected an actual failed launch")
    diag = negative["renderDiagnostics"]
    expect(diag, diffuseGIFailureMask=128, diffuseGIInvalidSamples=1, sceneGIRequest="diffuse", sceneGISamples=1)
    scene.check_native(parse(initial["-native.json"]), "dx12")
    old = initial[".log"].decode("utf8")
    rejected = re.findall(
        r"GI GPU validation: frame=(\d+), rays=(\d+), invalid=1, hits=(\d+), transmission=(\d+), "
        r"categoryMask=128, firstPixel=(\d+), instance=4294967295, value=([0-9eE+.\-]+)", old)
    require(len(rejected) == 1, "Expected exactly one rejected finite peak")
    seq, rays, hits, transmission, first, peak = rejected[0]
    require(int(seq) == diag["diffuseGIFrameSequence"] and int(rays) == diag["diffuseGIRays"] and
            int(hits) == diag["diffuseGIHits"] and int(transmission) <= int(hits), "Rejected work mismatch")
    require(int(first) == 88342688 and f32(float(peak)) == f32(66755.6094), "Wrong diagnosed illumination")
    source, frame = read_study(NORTH, ledger, baseline, exe, False)
    require((frame["scene"], frame["mode"], frame["backend"], frame["tick"]) ==
            ("roadside-station", "diffuse", "dx12", 120), "Wrong range replay")
    good_launch = parse(checked_bytes(north / (STEM + "-launch.json"), frame["launchSha256"]))
    def normalize(data, folder):
        return [s.replace(str(folder), "<CAPTURE>") if isinstance(s, str) else s for s in data["arguments"]]
    require(normalize(launch, failed) == normalize(good_launch, north), "Changed replay arguments")
    log = checked_bytes(north / (STEM + ".log"), frame["logSha256"]).decode("utf8")
    require("GI GPU validation:" not in log and frame["work"]["diffuseGIFailureMask"] == 0,
            "Post-repair GPU range failure")
    events = ranges(log, frame["frame"], float(peak))
    return dict(originalFrame=int(seq), firstPixel=int(first), failedSha256={k:digest(v) for k,v in initial.items()},
                rejectedBefore=precision(f32(float(peak))), recovered=events, evidence=source, finalFrame=frame["frame"],
                note="Negative raw logs are hashed at comparison; the original failure registration pins stderr. "
                     "storedPeak in the log is the pre-conversion peak divided by 16 on CPU, not a texture readback.")


def collect(before, after, north):
    # Keep the lexical components, including any symlink, for checked_bytes.
    # Only anchor the relative CLI arguments to the caller's directory.
    before, after, north = (path.absolute() for path in (before, after, north))
    ledger = parse(checked_bytes(ROOT / "feature_list.json"))
    baseline, pin = history.registered_matrix(BATCH / "matrix.json", ledger)
    previous, first_proof = read_report(before, "scene-full-short", ledger, baseline, pin)
    current, second_proof = read_report(after, "scene-storage-short", ledger, baseline, pin)
    require(first_proof["reportSha256"] != second_proof["reportSha256"] and
            first_proof["executableSha256"] != second_proof["executableSha256"], "One program was replayed twice")
    require(previous.keys() == current.keys() and len(current) == 16, "Wrong pairing")
    recovery = check_control(north, ledger, baseline, second_proof["executableSha256"])
    pairs = [compare(previous[k], current[k]) for k in sorted(previous)]
    return dict(schema="RVX.SceneTransport.Storage.v1", passed=True, baselineSha256=pin,
                before=first_proof, after=second_proof, numerical=numerical(), north=recovery, pairs=pairs,
                exactRGB8=sum(p["exactRGB8"] for p in pairs),
                darkToBlack=sum(p["rgb8"]["darkToBlack"] for p in pairs),
                peak=max(p["rgb8"]["full"]["peak"] for p in pairs), powerWatts=None,
                scope="Complete observed comparison and confirmed range recovery. Different binaries and warmup "
                      "sequences cannot isolate a single cause. No GPU power sampling, pixel equality or FPS gate.")


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    for name in ("before", "after", "north", "output"):
        cli.add_argument("--" + name, type=Path, required=True)
    args = cli.parse_args()
    doc = collect(args.before, args.after, args.north)
    matrix.write_output(args.output, doc)
    print("Presentations:", len(doc["pairs"]), "identical:", doc["exactRGB8"], "dark to black:", doc["darkToBlack"])
