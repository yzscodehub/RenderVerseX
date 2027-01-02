"""Matched cold/settled room events for a private Hybrid runner and authored sample."""
import importlib.util
import json
from pathlib import Path
import re

import numpy as np

HERE = Path(__file__).resolve().parent
SPEC = importlib.util.spec_from_file_location("specular_base_events", HERE.parent / "events.py")
events = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(events)
ROOT, RUNNER, SAMPLE, UNITS = events.ROOT, events.RUNNER, events.SAMPLE, events.UNITS
SOURCES = [Path(__file__).resolve(), HERE / "RecoveryEvent.h", events.TOUR, *events.SOURCES]
CAMERAS = ("cut", "mark", "warmcut")
OBJECTS = ("object", "warmobject")
EVENTS = (*CAMERAS, *OBJECTS)
ENDPOINTS = (117, 118, 119, 120, 122, 126, 130, 134, 142)
check, once = events.check, events.once


def trigger(event):
    check(event in EVENTS, "Unknown recovery event")
    return 6 if event in ("warmcut","warmobject") else 118


def phase(event, n):
    start = trigger(event)
    return (n-start if event in CAMERAS and n >= start else n-1) % len(events.JITTER)


def transform(path, text):
    # Replay the issued overlay first. Specialize its two local translation
    # units in memory so the original host and its hashed sources stay intact.
    text = events.transform(path, text)
    header = (HERE.parent / "ObjectEvent.h").read_text("utf-8-sig")
    header = once(header, "#pragma once", '#include "RecoveryEvent.h"')
    header = once(header, 'R"(RVX_COAT_OBJECT {"tick":118,"delta":',
                  'R"(RVX_COAT_OBJECT {"tick":)" << objectTick << R"(,"delta":')
    text = once(text, '#include "ObjectEvent.h"', header)
    if path == ROOT / SAMPLE:
        return once(text, "++CoatEvent::objectTick == 118u", "++CoatEvent::objectTick == CoatEvent::trigger")
    text = once(text, 'coatEvent == "cut" || coatEvent == "mark";',
                'coatEvent == "cut" || coatEvent == "mark" || coatEvent == "warmcut";')
    text = once(text, 'const bool coatObject = coatEvent == "object";',
                '''const bool coatObject = coatEvent == "object" || coatEvent == "warmobject";
        CoatEvent::trigger = (coatEvent == "warmcut" || coatEvent == "warmobject") ? 6u : 118u;''')
    text = once(text, "(coatCamera && hybridRequested.empty()) || (coatObject && hybridDeclared != 120u)",
                "hybridRequested.empty()")
    text = once(text, """                hybridEnd > hybridDeclared || hybridEnd + 7u < hybridDeclared ||
                (coatObject && hybridEnd < 117u) ||
                (coatCamera && (hybridEnd < 118u || (hybridDeclared == 360u && hybridEnd != 360u))) ||""",
                """                (coatEvent.empty() ? (hybridEnd > hybridDeclared || hybridEnd + 7u < hybridDeclared)
                                   : !CoatEvent::RecoveryEndpoint(hybridDeclared,hybridEnd)) ||""")
    text = once(text, "hybridEnd == 118u;", "hybridEnd == CoatEvent::trigger;")
    text = once(text, "coatCamera && hybridTick == 118u", "coatCamera && hybridTick == CoatEvent::trigger")
    text = once(text, '((coatEvent == "cut" && hybridTick < 118u) ? (hybridDeclared == 120u ? 360u : 120u) : hybridDeclared)',
                'CoatEvent::RecoveryKey(coatEvent == "cut", hybridTick)')
    text = once(text, "(coatCamera && hybridTick >= 117u && hybridTick <= 119u)",
                "(coatCamera && hybridTick > 0u && hybridTick <= hybridEnd)")
    text = once(text, "const bool change = deterministicTick == 118u;",
                "const bool change = deterministicTick == CoatEvent::trigger;")
    text = once(text, "coatObject && deterministicTick == 119u ?",
                "coatObject && deterministicTick == CoatEvent::trigger + 1u ?")
    text = once(text, "coatObject && deterministicTick == 119u && hybridEnd == 119u",
                "coatObject && deterministicTick == CoatEvent::trigger + 1u && hybridEnd == deterministicTick")
    return once(text, """if (deterministicTick == 1u || (deterministicTick >= 117u && deterministicTick <= 119u) ||
                            deterministicTick == hybridEnd)""", "if (deterministicTick <= hybridEnd)")


def verify_object(stamps, event, tick):
    start = trigger(event)
    check(len(stamps) == int(event in OBJECTS and tick >= start), "Missing or repeated table movement")
    if not stamps:
        return
    obj, = stamps
    rows = obj["entities"]
    check(obj["tick"] == start and obj["delta"] == [0, 0, .8] and
          [r["mesh"] for r in rows] == list(range(58,65)) and len({r["entity"] for r in rows}) == 7,
          "Wrong table assembly or translation")
    for row in rows:
        before = [.634814978, 0., -.151440993 if row["mesh"] < 60 else -.195609003]
        check(row["revisionBefore"] > 0 and row["revisionAfter"] == row["revisionBefore"]+1 and
              np.array_equal(np.float32(row["before"]), np.float32(before)) and
              np.array_equal(np.float32(row["after"]), np.float32(before)+np.float32(obj["delta"])),
              "Unmatched Cooked table transform")


def verify(folder, frame, tick, seed, event):
    """Validate all deterministic camera samples, presentation identities and final GI state."""
    folder = Path(folder)
    start = trigger(event)
    check(tick in ENDPOINTS and frame >= tick and seed > 0, "Bad recovery endpoint")
    camera_event = event in CAMERAS
    declared = 120 if tick <= 120 else 360
    doc = json.loads((folder/"sample.json").read_bytes())
    receipt, d = doc["visualContractReceipt"], doc["renderDiagnostics"]
    pp = d["postProcessActualExecution"]
    manifest = json.loads((events.station.archived_room(folder,doc["assetRoot"])/"renderverse-samples.json").read_bytes())
    room, = [s for s in manifest["samples"] if s["id"] == "authored-living-room"]
    camera, = [b for b in room["cameraBookmarks"] if b["id"] == "hero"]
    tour = json.loads(events.TOUR.read_bytes())["tour"]
    poses = {key: events.pose(camera,tour,key) for key in (0,120,360)}
    log = (folder/"host.log").read_text("utf8", errors="replace")
    def stamps(kind):
        return [json.loads(s) for s in re.findall(r"RVX_COAT_"+kind+r" (\{[^\r\n]*\})",log)]
    frames, cameras, objects = (stamps(k) for k in ("FRAME","CAMERA","OBJECT"))
    check(len(frames) == tick and len(cameras) == (tick if camera_event else 0), "Incomplete event stamps")
    verify_object(objects, event, tick)
    records = list(events.RECORD.iter_unpack((folder/"camera.bin").read_bytes()))
    end, = [i+1 for i,r in enumerate(records) if r[0] == frame]
    check(end >= tick and all(a[0] < b[0] for a,b in zip(records,records[1:])), "Bad journal order")
    track = records[end-tick:end]
    initial_cut = frames[0]["cameraCutRevision"]
    check(initial_cut > 0, "Invalid camera revision")
    for n,(stamp,row) in enumerate(zip(frames,track,strict=True),1):
        changed = camera_event and n >= start
        check(stamp["mode"] == event and stamp["tick"] == n and stamp["frame"] == frame-tick+n and
              stamp["cameraCutRevision"] == initial_cut+int(changed) and stamp["sceneRevision"] > 0,
              f"Stale publication or camera cut at tick {n}")
        if n > 1:
            delta = stamp["sceneRevision"] - frames[n-2]["sceneRevision"]
            if not camera_event and n in (start,start+1):
                check(delta > 0 if n == start else delta >= 0, "Table movement not published")
            else:
                check(delta == 0, f"Unexpected scene change at tick {n}")
        key = (360 if event == "cut" and n < start else 120) if camera_event else 0
        eye,target,base = poses[key]
        expected = base.copy()
        expected[:2] -= (np.array(events.JITTER[phase(event,n)])/[1280,720])[:,None]*base[3]
        vp,inv = (np.array(row[k:k+16]).reshape(4,4).T for k in (2,18))
        check(row[:2] == (frame-tick+n,n-1) and row[37:] == (1000,2560,1440,4,((n-1)^(seed*0x9e3779b9))&0xffffffff)
              and np.max(np.abs(vp@inv-np.eye(4))) < .0005 and np.max(np.abs(vp-expected)) < .000012 and
              np.max(np.abs(row[34:37]-eye)) < .000002, f"Wrong jittered sensor at tick {n}")
        if camera_event:
            c = cameras[n-1]
            check(c["mode"] == event and c["tick"] == n and c["declaredTick"] == declared and
                  c["evaluatedTick"] == key and
                  c["cutBefore"]+int(n==start) == c["cutAfter"] == stamp["cameraCutRevision"] and
                  np.max(np.abs(c["position"]-eye)) < .000002 and np.max(np.abs(c["target"]-target)) < .000002,
                  f"Wrong applied camera at tick {n}")
    cut = camera_event and tick == start
    scene_change = frames[-1]["sceneRevision"] != frames[-2]["sceneRevision"]
    check(receipt["captureTick"] == tick and receipt["deterministicSeed"] == seed and
          doc["presentedFrameSequence"] == receipt["captureCarryingFrameSequence"] == frame and
          frames[-1]["sceneRevision"] == receipt["captureSceneRevision"] == d["renderSceneAppliedRevision"] ==
          d["renderSceneRequiredRevision"] and frames[-1]["cameraCutRevision"] == d["activeCameraCutRevision"],
          "Recovery presentation mismatch")
    check(d["diffuseGIFrameSequence"] == d["diffuseGIHistoryFrameSequence"] == frame and
          d["diffuseGIHistoryCommitted"] and d["diffuseGIHistorySampled"] == (not (cut or scene_change)) and
          pp["historyCommitted"] and pp["historySampled"] == (not cut) and
          (bool(pp["historyResetReasons"] & 32) if cut else pp["historyResetReasons"] == 0),
          "Unexpected GI or presentation history state")
    for key,n in (("currentJitterPixels",tick), ("previousJitterPixels",tick-1)):
        check(np.allclose(pp[key],events.JITTER[phase(event,n)],rtol=0,atol=1e-6), "Unmatched "+key)
    return dict(eye=list(track[-1][34:37]),travel=float(np.linalg.norm(np.subtract(track[-1][34:37],track[0][34:37]))),
                vp=list(track[-1][2:18]),inverse=list(track[-1][18:34]),stamps=cameras,frames=frames,objects=objects)
