"""Bind the gallery host transition before capture, then audit the two independent generations."""
import argparse
import json
import math
from pathlib import Path
import re
import struct

import matrix
from matrix import checked_bytes, checksum, digest, expect, parse, require
import scene_ray_programs as programs
import scene_transport as scene
import transport_cost as cost


OLD, NEW = "gallery56", "gallery56b"
BANDED = "gallery56c"
SEGMENTED = "gallery56d"
SEGMENTS_BEFORE = "9e244e35ba6c7d3cb6fa0e346f118522bcfdd53b4fbee7daed0b39e1ef34f49a"
LAB = scene.ROOT/"build/RVXBatch01"
PROGRAM = "& 'C:/Users/yinzs/.cache/codex-runtimes/codex-primary-runtime/dependencies/python/python.exe' -B -X utf8 Tests/RenderQuality/Delivery/"
BEFORE = "82c865c7caa929fcb49cee95652bc0de2a75d6948d3d8206da20a2d9dc36c611"
BANDS_BEFORE = "5e4a7afe1335652f4c0d84de88bf7fe3450195c27037a4c2024f897525c3d75c"
HOST = scene.EXE.relative_to(scene.BUILD).as_posix()
BISTRO = "bistro-showcase"
GORGE = "rainfall-gorge"
TARGETS = {"host": "RenderVerseSamplesCooked",
           "cook": "RVXGfx25CandidateCookedShadersDX12 RVXGfx25CandidateCookedShadersVulkan"}
ASSETS = sorted((scene.BIN/"Assets"/package/name).relative_to(scene.BUILD).as_posix()
                for package in matrix.PACKAGES.values() for name in ("catalog.json", "renderverse-samples.json"))
ROLES = ("capture-realtime", "capture-cinematic", "uhd-pair", "history", "uhd-spp1")
COUNTERS = (*scene.GI, *scene.WORK)
PATH = re.compile(r"Scene GI paths: frame=(\d+), limit=(\d+), longest=(\d+), shadowLongest=(\d+), "
                  r"unresolved=(\d+), endpointStops=(\d+)$")


def canonical(doc):
    return json.dumps(doc, sort_keys=True, separators=(",", ":"), allow_nan=False)


def rows(ledger, label):
    feature, = (f for f in ledger["features"] if f["id"] == "gfx-24")
    task, = (x for x in feature["verification"] if x["id"] == label)
    proof, = (x for x in feature["evidence"] if x["verificationId"] == label)
    return task, proof


def receipt(ledger, label, command, path, *, failed=False):
    task, proof = rows(ledger, label)
    expected = scene.CAPTURES/label/"study.json" if failed else path
    expect(task, command=command, required=True, expectedArtifact=expected.relative_to(scene.ROOT).as_posix())
    expect(proof, command=command, result="failed" if failed else "passed", exitCode=int(failed),
           artifact=path.relative_to(scene.ROOT).as_posix())
    return checked_bytes(path, proof["artifactSha256"])


def document(ledger, label, command, path=None):
    if path is None:
        path = LAB/(label+".json")
        command = PROGRAM+command+" --output "+path.relative_to(scene.ROOT).as_posix()
    raw = receipt(ledger, label, command, path)
    return parse(raw), digest(raw)


def verify_fixture_command(platform):
    require(platform in ("DX12","Vulkan"), "Unknown fixture platform")
    build = scene.BUILD.as_posix()
    return (f"cmake -DRVX_FIXTURE_MODE=Verify -DRVX_SOURCE_DIR={scene.ROOT.as_posix()} "
            f"-DRVX_BUILD_DIR={build} -DRVX_COOKER={build}/Source/Programs/RVXCook/Release/RVXCook.exe "
            f"-DRVX_BACKEND={platform} -P Tests/CMake/ShowcaseShaderFixture.cmake")


def published_fixture(log, platform, header, verified, pin):
    # A fresh Ensure prints its publication nonce. Only a subsequent Verify
    # prints the digest. Bind both records to the same archived proof.
    target = b"RVXGfx25CandidateCookedShaders"+platform.encode("ascii")
    matches = re.findall(re.escape(target)+rb": published 170 shaders, transaction directory "
                         rb"[^\r\n]+/\."+platform.encode("ascii")+rb"-([a-f0-9]{20})\r?$",log,re.M)
    require(len(matches)==1 and header==b"RVX.ShowcaseShaderFixture.v2 "+platform.encode("ascii")+b" "+matches[0],
            "Wrong publication transaction")
    require(verified.count(target+b": verified")==1 and
            re.findall(rb"RVX_SHADER_FIXTURE_SHA256=([0-9a-f]{64})\b",verified)==[pin.encode("ascii")],
            "Fixture verification did not identify the archived publication")


def generation_inputs(ledger, prefix):
    root = LAB/(prefix+"-inputs")
    index, pin = document(ledger, prefix+"-input-archive",
        PROGRAM+f"transport_cost.py --prefix {prefix} --archive --output build/RVXBatch01/{prefix}-inputs/index.json",
        root/"index.json")
    expect(index, schema="RVX.SceneTransportCostInputs.v1", prefix=prefix)
    files = index["files"]
    require(len(files) == 353 and {f.relative_to(root).as_posix() for f in root.rglob("*") if f.is_file()}
            == set(files) | {"index.json"}, "Incomplete or mixed archive "+prefix)
    cost.replay_root(prefix, prefix+"-input-archive", ledger)
    out = dict(hostSha256=files[HOST], archiveSha256=pin, inputCount=len(files))
    for role, target in TARGETS.items():
        label = prefix+"-"+role
        log = receipt(ledger, label, "cmake --build build/win_x64_release --config Release --parallel 6 --target "+target,
                      LAB/(label+".log"))
        out[role+"LogSha256"] = digest(log)
        if role == "host":
            require(scene.EXE.name.encode() in log, "No sample target in host build")
        elif prefix in (BANDED,SEGMENTED):
            for platform in ("DX12","Vulkan"):
                label = ("vk56d-" if prefix==SEGMENTED else "vk56c-")+"fixture-"+platform.lower()
                result = receipt(ledger,label,verify_fixture_command(platform),LAB/(label+".log"))
                name = f"Tests/Fixtures/Gfx25CandidateShaders/{platform}.sha256"
                header = checked_bytes(root/name,files[name]).splitlines()[0]
                published_fixture(log,platform,header,result,files[name])
                out[platform+"VerifyLogSha256"] = digest(result)
        else:
            actual = re.findall(rb"RVX_SHADER_FIXTURE_SHA256=([0-9a-f]{64})\b", log)
            require(sorted(h.decode() for h in actual) == sorted(files[f"Tests/Fixtures/Gfx25CandidateShaders/{p}.sha256"]
                    for p in ("DX12", "Vulkan")), "Unbound cook receipts")
    return out, files


def generation(ledger, prefix):
    out, files = generation_inputs(ledger, prefix)
    saved, out["programsSha256"] = document(ledger, prefix+"-programs",
        f"scene_ray_programs.py --before adapt56final --after {prefix} --spirv-reference align56c --visibility-only")
    expect(saved, schema="RVX.SceneRayPrograms.v1", before="adapt56final", after=prefix, spirvReference="align56c",
           visibilityOnly=True, assets={k: files[k] for k in ASSETS}, passed=True, errors=[])
    require(len(saved["hosts"]) == 2 and saved["hosts"][1] == files[HOST], "Program proof uses a different host")
    return out, files, saved


def seal(left, right):
    require(len(left) == len(right) == 353 and left.keys() == right.keys(), "Different archive paths")
    require(left[HOST] != right[HOST], "Host was not replaced")
    require(len(ASSETS) == 8 and all(left[k] == right[k] for k in ASSETS), "Different catalog or manifest")
    return {k: left[k] for k in ASSETS}


def programs_for(archives, records):
    import pack_equivalence as material
    results = {}
    for platform in ("DX12", "Vulkan"):
        tables = []
        for prefix in (OLD, NEW):
            info = archives[prefix]
            _, stages = material.archive(dict(archive=str(LAB/(prefix+"-inputs")), archiveSha256=info["archiveSha256"],
                                               executableSha256=info["hostSha256"]), platform.lower())
            tables.append(stages)
        results[platform] = programs.identical(*tables)
        # Include loader identity, request, permutation, bytecode and reflection in the comparison digest.
        fields = ("asset", "entry", "target", "export", "defines", *programs.shaders.FIELDS, "runtimeIdentity")
        identity = {name:{k:item[k] for k in fields} for name,item in tables[0].items()}
        results[platform].update(abi=17, identitySha256=digest(canonical(identity).encode()))
    require(canonical(records[OLD]["platforms"]) == canonical(records[NEW]["platforms"])
            and records[OLD]["hosts"][0] == records[NEW]["hosts"][0], "Different reference programs")
    return results


def failure_trace(text):
    paths = [PATH.search(line) for line in text.splitlines() if "Scene GI paths:" in line]
    require(all(paths) and "RVX_GI_LOBE_BOUNDS" not in text, "Malformed old diagnostic")
    event, = re.findall(r"GI GPU validation: frame=(\d+), rays=(\d+), invalid=(\d+), hits=(\d+), "
                        r"transmission=(\d+), categoryMask=(\d+), firstPixel=(\d+), instance=(\d+), value=(\d+)", text)
    frame, rays, invalid, hits, transmission, category, pixel, instance, value = map(int, event)
    require((invalid, category, pixel, instance, value) == (2, 32, 77595616, 0, 0) and
            0 < transmission <= hits <= rays and any(tuple(map(int, m.groups())) == (frame,32,32,25,0,0) for m in paths)
            and f"GI GPU transport failed: frame={frame}, rays={rays}, invalid={invalid}" in text,
            "Wrong legacy failure signature")
    return dict(frame=frame, rays=rays, hits=hits, invalid=invalid, transmission=transmission,
                categoryMask=category, firstPixel=pixel, limit=32, longest=32, shadowLongest=25)


def old_failure(ledger, entry, plan, api, host):
    label = f"{OLD}-uhd-spp4-{api}"
    expect(entry, label=label)
    root, stem = scene.CAPTURES/label, BISTRO+"-deferred"
    err = receipt(ledger, label, plan["command"], LAB/(label+".err"), failed=True)
    require((label+"-"+stem+" exited 1").encode() in err, "Different failed launch")
    files = entry["files"]
    require({p.name for p in root.iterdir()} == set(files) ==
            {stem+s for s in ("-launch.json", "-native.json", ".json", ".log")}, "Changed failed partial inventory")
    raw = {k:checked_bytes(root/k, v) for k,v in files.items()}
    launch = parse(raw[stem+"-launch.json"])
    expect(launch, runId=label+"-"+stem, executableSha256=host.upper(), readyTimeoutMs=1200000, exitCode=1)
    expect(parse(raw[stem+".json"]), validationRunId=launch["runId"], backend=api, width=3840, height=2160,
           sampleName=BISTRO, showcaseProfile="cinematic", requestedRenderPath="direct", **{"pass":False})
    scene.check_native(parse(raw[stem+"-native.json"]), api)
    text = raw[stem+".log"].decode("utf-8-sig", "replace")
    scene.check_log(text, api)
    return dict(label=label, errorSha256=digest(err), files=files, failure=failure_trace(text))


def base(compare, prefix=NEW):
    require(prefix in (NEW, BANDED, SEGMENTED), "Unknown host transition")
    version = {NEW:"v1",BANDED:"v2",SEGMENTED:"v3"}[prefix]
    kind = "Controls" if compare else "Pair"
    return dict(schema=f"RVX.GalleryHost{kind}.{version}",
                prefix=prefix, baseline=OLD, evidenceComplete=False, passed=False, errors=[],
                performanceQualification=False, visualApproval=False)


def inspect(ledger):
    """Pre-capture proof. Never consult the new identity, captures or stability result."""
    frozen = parse(checked_bytes(LAB/"gallery56-narrow/before.json", BEFORE))
    plans = {p["id"]:p for p in frozen["plans"]}
    feature, = (f for f in ledger["features"] if f["id"] == "gfx-24")
    for label, plan in plans.items():
        if label not in frozen["unstarted"]:
            current, = (p for p in feature["verification"] if p["id"] == label)
            require(canonical(current) == canonical(plan), "Changed prior plan "+label)
    report = base(False)
    archives, files, records = {}, {}, {}
    for prefix in (OLD, NEW):
        archives[prefix], files[prefix], records[prefix] = generation(ledger, prefix)
    manifests = seal(files[OLD], files[NEW])
    platforms = programs_for(archives, records)
    failures = {api: old_failure(ledger, entry, plans[entry["label"]], api, archives[OLD]["hostSha256"])
                for api,entry in zip(scene.APIS, frozen["failures"], strict=True)}
    report.update(beforeSha256=BEFORE, archives=archives, catalogFiles=manifests, platforms=platforms,
                  programsEqual=True, manifestsEqual=True, previousFailures=failures, passed=True, evidenceComplete=True)
    return report


def pair_label(prefix):
    return prefix+("-host-pair-r2" if prefix in (BANDED,SEGMENTED) else "-host-pair")


def device_loss(log):
    loss = "Vulkan timeline semaphore wait failed: VK_ERROR_DEVICE_LOST"
    free = "Vulkan Validation: vkFreeCommandBuffers()"
    watchdog = "Engine shutdown watchdog expired:"
    # The sample's failureMessage repeats the cause and its diagnostic.
    # Match the actual RHI error, not those quoted copies in the summary.
    events = list(re.finditer(r"^(?:\[\d{2}:\d{2}:\d{2}\] \[RHI\] \[error\] )?"+
                             re.escape(loss)+r"\r?$",log,re.M))
    require(len(events)==1 and free in log and watchdog in log,
            "Missing predecessor device-loss signature")
    require(events[0].start() < log.index(free) < log.index(watchdog), "Unexpected device-loss event order")
    return dict(deviceLost=True, pendingCommandBufferFree=True, shutdownWatchdogExpired=True)


def previous_capture(ledger, archive):
    frozen = parse(checked_bytes(LAB/"vk56c-original/before.json", BANDS_BEFORE))
    dated = {row["id"]:row for row in frozen["plans"]}
    require(len(dated) == len(frozen["plans"]), "Repeated predecessor plan")
    runs = frozen["runs"]
    labels = {api:f"{NEW}-uhd-spp4-{api}" for api in scene.APIS}
    require(set(runs) == set(labels.values()), "Wrong predecessor capture inventory")
    for api, label in labels.items():
        root = scene.CAPTURES/label
        plan, _ = rows(ledger, label)
        require(canonical(plan) == canonical(dated[label]), "Changed predecessor plan")
        command = capture_command(NEW, "uhd-spp4", api)
        expect(plan, command=command)
        acquired = {path.name for path in root.iterdir()}
        require(acquired == set(runs[label]), "Changed predecessor capture files")
        complete = api == "dx12"
        wanted = {"study.json"} if complete else set()
        for name in scene.SCENES:
            stem = name+"-deferred"
            wanted.update(stem+suffix for suffix in (".json", "-native.json", "-launch.json", ".log"))
            if complete or name != GORGE:
                wanted.add(stem+".ppm")
        require(acquired == wanted, "Incomplete or mixed predecessor capture")
        for name, pin in runs[label].items():
            checked_bytes(root/name, pin)

    successful = scene.CAPTURES/labels["dx12"]/"study.json"
    data, success_pin = document(ledger, labels["dx12"], capture_command(NEW, "uhd-spp4", "dx12"), successful)
    expect(data, backend="dx12", runId=labels["dx12"], executableSha256=archive["hostSha256"].upper(),
           width=3840, height=2160, sceneGISamples=4, sceneGI="lit", captureTick=120)
    require(len(data["results"]) == 4 and {r["scene"] for r in data["results"]} == scene.SCENES.keys(),
            "Incomplete predecessor DX12 captures")

    label = labels["vulkan"]
    err = receipt(ledger, label, capture_command(NEW, "uhd-spp4", "vulkan"), LAB/(label+".err"), failed=True)
    root, stem = scene.CAPTURES/label, GORGE+"-deferred"
    exit_code = -1073740791
    actual_run = label+"-"+stem
    require(f"{actual_run} exited {exit_code}".encode() in err, "Wrong predecessor Vulkan failure")
    launch = parse(checked_bytes(root/(stem+"-launch.json"), runs[label][stem+"-launch.json"]))
    expect(launch, runId=actual_run, executableSha256=archive["hostSha256"].upper(),
           readyTimeoutMs=1200000, exitCode=exit_code)
    sample = parse(checked_bytes(root/(stem+".json"), runs[label][stem+".json"]))
    expect(sample, validationRunId=actual_run, backend="vulkan", width=3840, height=2160,
           sampleName=GORGE, showcaseProfile="cinematic", requestedRenderPath="direct", **{"pass":False})
    native = parse(checked_bytes(root/(stem+"-native.json"), runs[label][stem+"-native.json"]))
    expect(native, schema="RVX.VulkanValidation", schemaVersion=1, available=True, readComplete=True,
           validationEnabled=True, messengerCreated=True, passed=False)
    require(matrix.uint(native, "errorCount") > 0, "Missing predecessor native validation errors")
    log = checked_bytes(root/(stem+".log"), runs[label][stem+".log"]).decode("utf-8-sig", "replace")
    return dict(beforeSha256=BANDS_BEFORE, runs=runs, dx12StudySha256=success_pin,
                failed=dict(runId=actual_run, scene=GORGE, exitCode=exit_code, errorSha256=digest(err),
                            presentedFrame=matrix.uint(sample, "presentedFrameSequence"), **device_loss(log)))


def inspect_banded(ledger):
    """Replay A→B first, then authenticate the one allowed B→C program transition."""
    import gallery_bands
    prior, prior_pin = document(ledger, NEW+"-host-pair", "gallery_host_pair.py --prefix "+NEW)
    require(canonical(prior) == canonical(inspect(ledger)), "Changed initial host-pair proof")
    bands, bands_pin = document(ledger, BANDED+"-programs", gallery_bands.command_arguments())
    require(canonical(bands) == canonical(gallery_bands.inspect(ledger)), "Changed banded program proof")
    current, _ = generation_inputs(ledger, BANDED)
    binding_keys = ("hostSha256", "archiveSha256", "inputCount")
    for prefix, binding in ((NEW, prior["archives"][NEW]), (BANDED, current)):
        expect(bands["archives"][prefix], **{key:binding[key] for key in binding_keys})
    require(current["hostSha256"] != prior["archives"][OLD]["hostSha256"],
            "Banded host reuses the original executable")
    expect(bands, catalogFiles=prior["catalogFiles"])
    current["programsSha256"] = bands_pin
    report = base(False, BANDED)
    report.update(priorHostPairSha256=prior_pin, bandProgramsSha256=bands_pin,
                  catalogFiles=prior["catalogFiles"], archives=dict(prior["archives"], **{BANDED:current}),
                  platforms=bands["platforms"], programsEqual=False, manifestsEqual=True,
                  previousCapture=previous_capture(ledger, prior["archives"][NEW]),
                  passed=True, evidenceComplete=True)
    return report



def bistro_loss(text):
    events = ("GI GPU transport failed: frame=1096, rays=0, invalid=1",
              "RenderContext: failed to retire the presentation image acquired by an abandoned frame",
              "FrameSynchronizer: Graphics completion timeline was lost",
              "Vulkan device idle wait failed: VK_ERROR_DEVICE_LOST",
              "Vulkan Validation: vkFreeCommandBuffers()",
              "Engine shutdown watchdog expired: 1 Worlds remain")
    positions = [text.find(value) for value in events]
    require(min(positions)>=0 and positions==sorted(positions) and
            text.count("VUID-vkFreeCommandBuffers-pCommandBuffers-00047")>=10,
            "Missing Bistro device-loss or failure ordering")
    return dict(deviceLost=True,pendingCommandBufferFree=True,shutdownWatchdogExpired=True)


def c_failure(ledger,archive):
    frozen = parse(checked_bytes(LAB/"vk56d-original/before.json",SEGMENTS_BEFORE))
    expect(frozen,stage=BANDED,product=archive["archiveSha256"])
    tasks = {v["id"]:v for v in frozen["plans"]}
    records = {v["verificationId"]:v for v in frozen["outcomes"]}
    plans = {BANDED+"-"+role+"-"+api:(role,api) for role in (*ROLES,"uhd-spp4") for api in scene.APIS}
    fail = BANDED+"-uhd-spp4-vulkan"
    require(tasks.keys()==records.keys()==plans.keys()==frozen["runs"].keys() and
            len(frozen["plans"])==len(frozen["outcomes"])==12,"Unexpected C study set")
    for key,(role,api) in plans.items():
        folder = scene.CAPTURES/key
        task,record = rows(ledger,key)
        require(task==tasks[key] and record==records[key],"Changed C task or outcome")
        command = capture_command(BANDED,role,api)
        pins = frozen["runs"][key]
        require({entry.name for entry in folder.iterdir()}==set(pins),"Changed C artifacts")
        for file,pin in pins.items():
            checked_bytes(folder/file,pin)
        if key!=fail:
            data,_ = document(ledger,key,command,folder/"study.json")
            expect(data,runId=key,backend=api,executableSha256=archive["hostSha256"].upper())
            require(len(data["results"])==4,"Invalid C control set")
    error = receipt(ledger,fail,capture_command(BANDED,"uhd-spp4","vulkan"),LAB/(fail+".err"),failed=True)
    root = scene.CAPTURES/fail
    stem = BISTRO+"-deferred"
    actual = fail+"-"+stem
    code = -1073740791
    require(f"{actual} exited {code}".encode() in error,"Missing original process failure")
    pins = frozen["runs"][fail]
    def read(suffix):
        return checked_bytes(root/(stem+suffix),pins[stem+suffix])
    require(len(pins)==4 and not (root/"study.json").exists(),"Unexpected completed C cohort")
    expect(parse(read("-launch.json")),runId=actual,exitCode=code,executableSha256=archive["hostSha256"].upper(),
           readyTimeoutMs=1200000)
    sample = parse(read(".json"))
    expect(sample,validationRunId=actual,backend="vulkan",width=3840,height=2160,sampleName=BISTRO,
           frameCount=1098,presentedFrameSequence=1097,submittedFrameSequence=1097,
           showcaseProfile="cinematic",requestedRenderPath="direct",**{"pass":False})
    expect(parse(read("-native.json")),schema="RVX.VulkanValidation",available=True,validationEnabled=True,
           readComplete=True,errorCount=10,passed=False)
    attempt = parse(checked_bytes(LAB/(fail+".json"),frozen["attemptSha256"]))
    expect(attempt,exitCode=1,command=tasks[fail]["command"],end=records[fail]["recordedAt"])
    interval = frozen["events"]
    expect(interval,start=attempt["start"],end=attempt["end"])
    require({(v["provider"],v["id"]) for v in interval["events"]}=={("Display",4101),("nvlddmkm",153)}
            and all(attempt["start"]<v["time"]<attempt["end"] for v in interval["events"]),
            "Missing corresponding C driver reset")
    return dict(beforeSha256=SEGMENTS_BEFORE,completedLaunches=44,events=interval,
                failed=dict(runId=actual,scene=BISTRO,exitCode=code,errorSha256=digest(error),
                            presentedFrame=1097,**bistro_loss(read(".log").decode("utf-8-sig","replace"))))


def inspect_d(ledger):
    import gallery_bands
    label = pair_label(BANDED)
    prior,pin = document(ledger,label,"gallery_host_pair.py --prefix "+BANDED)
    require(canonical(prior)==canonical(inspect_banded(ledger)),"C archives or transition changed")
    programs,receipt_pin = document(ledger,SEGMENTED+"-programs",gallery_bands.recovery_command())
    require(canonical(programs)==canonical(gallery_bands.inspect_recovery(ledger)),"Changed queue-fix programs")
    current,_ = generation_inputs(ledger,SEGMENTED)
    for prefix,data in ((BANDED,prior["archives"][BANDED]),(SEGMENTED,current)):
        expect(programs["archives"][prefix],**{k:data[k] for k in ("archiveSha256","hostSha256","inputCount")})
    require(all(data["hostSha256"]!=current["hostSha256"] for data in prior["archives"].values()),
            "Reused an earlier sample host")
    expect(programs,catalogFiles=prior["catalogFiles"])
    current["programsSha256"] = receipt_pin
    result = base(False,SEGMENTED)
    result.update(baseline=BANDED,priorHostPairSha256=pin,catalogFiles=prior["catalogFiles"],
                  archives=dict(prior["archives"],**{SEGMENTED:current}),platforms=programs["platforms"],
                  programsEqual=True,manifestsEqual=True,previousCapture=c_failure(ledger,prior["archives"][BANDED]),
                  passed=True,evidenceComplete=True)
    return result


def path_events(text, terminal, lobes):
    """Join the two conditional diagnostics by frame. Neither one is a per-frame log."""
    paths, ranges = {}, {}
    for line in text.splitlines():
        if "Scene GI paths:" in line:
            m = PATH.search(line)
            require(m and line.count("Scene GI paths:") == 1, "Malformed path diagnostic")
            frame, limit, longest, shadow, unresolved, stops = map(int, m.groups())
            require(0 < frame <= terminal and frame not in paths and limit == 64 and
                    max(longest, shadow) <= limit and unresolved == stops == 0, "Invalid path diagnostic")
            paths[frame] = (longest, shadow)
        if "Scene GI range:" in line:
            m = re.search(r"Scene GI range: frame=(\d+), incidentPeak=([^,]+), storedPeak=(\S+)$", line)
            require(m, "Malformed HDR range diagnostic")
            frame, incident, stored = int(m[1]), float(m[2]), float(m[3])
            require(0 < frame <= terminal and frame not in ranges and math.isfinite(incident) and
                    incident > 0 and math.isclose(incident/16, stored, rel_tol=2e-5), "Invalid HDR range")
            ranges[frame] = dict(incidentPeak=incident, storedPeak=stored)
    long_paths = {k:v for k,v in paths.items() if max(v) > 32}
    if lobes is not None:
        obs = {r["frame"]:(r["pathMax"], r["shadowMax"]) for r in lobes["observations"]}
        require(terminal in obs and len(obs) == len(lobes["observations"]) and
                {k:v for k,v in obs.items() if max(v) > 32} == long_paths and
                all(paths[k] == obs[k] for k in paths.keys() & obs.keys()), "Lobe and path records disagree")
    return dict(messages=len(paths), longest=max((v[0] for v in paths.values()), default=None),
                shadowLongest=max((v[1] for v in paths.values()), default=None),
                over32=sorted(long_paths), transportOver32=sorted(k for k,v in paths.items() if v[0] > 32),
                hdrRangeEvents={str(k):v for k,v in sorted(ranges.items())})


def references(ledger, prefix, archive):
    import cinematic_uhd as uhd
    runs = [f"{prefix}-{role}-{api}" for role in ROLES[:2] for api in scene.APIS]
    hero, qpin = document(ledger, prefix+"-hero-r2",
                         f"scene_transport.py --gallery-release {prefix} --runs "+" ".join(runs))
    large, upin = document(ledger, prefix+"-uhd", "cinematic_uhd.py --prefix "+prefix)
    for data in (hero, large):
        expect(data, passed=True, errors=[], executableSha256=archive["hostSha256"].upper(), adapter=matrix.GPU,
               archiveSha256=archive["archiveSha256"], visualApproval=False, performanceQualification=False)
    expect(hero, schema="RVX.SceneTransport.v1", requested=runs, short=False)
    expect(large, schema="RVX.CinematicUHD.v1", prefix=prefix, heroSha256=qpin, sourceCommit=hero["sourceCommit"],
           width=3840, height=2160, evidenceComplete=True)
    original, pin = scene.history.registered_matrix(LAB/"matrix.json", ledger)
    expect(hero, baselineSha256=pin, sourceCommit=original["sourceCommit"])
    return dict(hero=hero, large=large, q=scene.validate_matrix(hero["frames"]), u=uhd.coverage(large["frames"]),
                baseline=dict(original, catalogs=hero["catalogs"]), heroSha256=qpin, uhdSha256=upin,
                files=parse(checked_bytes(LAB/(prefix+"-inputs/index.json"), archive["archiveSha256"]))["files"])


def capture_command(prefix, role, api):
    import cinematic_uhd as uhd
    import profile_stability as stability
    require(prefix in (OLD, NEW, BANDED, SEGMENTED) and api in scene.APIS and role in (*ROLES, "uhd-spp4"),
            "Unexpected gallery generation, role or backend")
    run = f"{prefix}-{role}-{api}"
    if role == "capture-cinematic":
        # A single 2K Hero is neither a history window nor a UHD sample.
        return uhd.command(run, api, False)
    if role == "capture-realtime":
        return uhd.hero_command(run, api, "diffuse")
    if role == "history":
        return stability.command(run, api, 2, True)
    return stability.command(run, api, {"uhd-spp1":1, "uhd-pair":2, "uhd-spp4":4}[role], False)


def read_run(ledger, prefix, role, api, ref):
    import cinematic_uhd as uhd
    import profile_stability as stability
    run = f"{prefix}-{role}-{api}"
    root = scene.CAPTURES/run
    large, window = role.startswith("uhd-"), role == "history"
    realtime = role == "capture-realtime"
    spp = 1 if realtime or role == "uhd-spp1" else 4 if role == "uhd-spp4" else 2
    command = capture_command(prefix, role, api)
    study, pin = document(ledger, run, command, root/"study.json")
    hero = ref["hero"]
    platform = scene.history.BACKENDS[api]
    folder = programs.shaders.FIXTURES/platform
    shader = scene.BUILD/folder
    expect(study, runId=run, backend=api, executableSha256=hero["executableSha256"], sourceCommit=hero["sourceCommit"],
           cookedShaderRoot=str(shader), captureTick=120, sceneGISamples=spp)
    # Resolve the old fixture against its own archive even when current container metadata has changed.
    expected = {str(Path(k).relative_to(folder)):v for k,v in ref["files"].items() if folder in Path(k).parents}
    require(len(study["shaders"]) == len(expected) == 171 and
            {r["path"]:checksum(r["sha256"], "shader") for r in study["shaders"]} == expected and
            study["shaderFixtureSha256"].lower() == ref["files"][folder.with_suffix(".sha256").as_posix()],
            "Capture not bound to its own archived shaders")
    if role in ROLES[:3]:
        saved = ref["large"] if large else hero
        proof, = (r for r in saved["studies"] if r["runId"] == run)
        expect(proof, backend=api, command=command, studySha256=pin)
        if large:
            uhd.check_study(study, run, api, hero)
        else:
            expect(study, **matrix.COMMON, schema="RVX.RealSceneStudy", width=2560, height=1440, probe="none",
                   shortDiagnostic=False, showcaseProfile="realtime" if realtime else "cinematic",
                   sceneGI="diffuse" if realtime else "lit", visualApproval=False)
    else:
        stability.study_contract(study, run, api, hero, spp, window)
    names = {"study.json"}
    require(tuple(r["scene"] for r in study["results"]) == uhd.SCENES, "Changed four-scene order")
    data = {}
    for item in study["results"]:
        name = item["scene"]
        stem = name+"-deferred"
        names.update(stem+s for s in (".log", ".ppm", ".json", "-launch.json", "-native.json"))
        if window:
            names.add(stem+"-window.json")
            names.update(stem+f"-frame-{t}.ppm" for t in stability.TICKS[:-1])
        if role in ROLES[:3]:
            if large:
                check = uhd.frame(study, item, hero, ref["q"][name,api,"lit"], shader)
                saved_frame = ref["u"][name,api]
            else:
                check = scene.frame(study, item, ref["baseline"], shader, False)
                saved_frame = ref["q"][name,api,study["sceneGI"]]
            require(canonical(json.loads(json.dumps(check))) == canonical(saved_frame), "Changed reference "+run)
        else:
            previous = ref["u"][name,api] if large else ref["q"][name,api,"lit"]
            check = stability.load_capture(study, item, previous, shader, hero["catalogs"][name])
        data[name] = observation(study, item, check, pin)
    require({p.name for p in root.iterdir()} == names, "Wrong capture inventory "+run)
    return data


def observation(study, item, check, pin):
    import profile_stability as stability
    import pack_equivalence as material
    run, api, name = study["runId"], study["backend"], item["scene"]
    root, stem = scene.CAPTURES/run, name+"-deferred"
    text = checked_bytes(root/(stem+".log"), item["logSha256"]).decode("utf-8-sig", "replace")
    sample = parse(checked_bytes(root/(stem+".json"), item["reportSha256"]))
    view = sample["visualContractReceipt"]
    exe = view["renderExecutionReceipt"]
    post = exe["postProcess"]
    bindings = material.materials(sample)
    bounds = stability.lobe_bounds(text, run, check["frame"], check["work"])
    events = path_events(text, check["frame"], bounds)
    controls = dict(scene=name, backend=api, camera=view["cameraBookmarkId"], fixedTime=check["fixedTime"],
                    viewIdentity=exe["viewIdentity"], profileHash=exe["profileHash"], profile=study["showcaseProfile"],
                    seed=view["deterministicSeed"], extent=[study["width"], study["height"]],
                    mode=study["sceneGI"], spp=study["sceneGISamples"], manifest=view["manifestContentSha256"],
                    queue=stability.queue_config(text, api), catalog=item["catalogSha256"].lower(),
                    materials=bindings["orderedContentSha256"], materialCount=bindings["count"],
                    graph=check["graphSha256"] if "graphSha256" in check else material.fingerprint(check["passes"]),
                    draws={k:v for k,v in check["draws"].items() if k not in COUNTERS},
                    lights={k:exe["lighting"][k] for k in ("sceneLightStateHash", "primaryDirectionalLightId")},
                    tables={k:check["work"][k] for k in (*scene.LIGHTS, *scene.TABLES, "lightContentKey", "litReflections")},
                    post={k:post[k] for k in ("inputColorDomain", "exposureMode", "finalOutputFormat", "hdrInputReady",
                                              "toneMappingTransfer", "currentJitterPixels", "previousJitterPixels")})
    local = dict(frame=exe["frameIdentity"], exposure=post["exposureStateContentHash"],
                 revisions=material.fingerprint(bindings["contentRevisions"]), fullMetadata=bindings["fullMetadataSha256"])
    endpoint = dict(tick=120, image=stem+".ppm", imageSha256=item["imageSha256"], frame=check["frame"],
                    work={k:check["work"][k] for k in COUNTERS}, exposure=local["exposure"], controls={})
    frames = []
    for row in check.get("frames", []):
        gi = row["diffuseGI"]
        work = dict(zip(scene.GI, (gi[k] for k in ("rays", "hits", "reflectedRays", "invalidSamples", "failureMask")),
                        strict=True), **{k:row["sceneGI"][k] for k in scene.WORK})
        fields = ("cameraIdentity", "jitterX", "jitterY", "visibleObjects", "opaqueDraws", "transparentDraws",
                  "shadowDraws", "localShadowDraws", "drawPlanHash", "executedObjectIdHash", "transparentOrderHash",
                  "sceneGIRequest", "sceneGISamples", "taaExecuted", "historySampled", "historyCommitted")
        frames.append(dict(tick=row["tick"], image=row["image"], imageSha256=row["imageSha256"],
                           frame=row["frameSequence"], exposure=gi["exposureStateContentHash"], work=work,
                           controls={k:row[k] for k in fields}))
    if frames:
        require(frames[-1]["work"] == endpoint["work"], "Window counters differ from the last presentation")
    result = dict(run=run, studySha256=pin, runId=item["runId"], logSha256=item["logSha256"],
                reportSha256=item["reportSha256"], launchSha256=item["launchSha256"], controls=controls,
                local=local, events=events, bounds=bounds, frames=frames or [endpoint])
    if "traceBands" in check:
        result["traceBands"] = check["traceBands"]
    return result


def differences(a, b):
    return [k for k in sorted(a.keys() | b.keys()) if k not in a or k not in b or canonical(a[k]) != canonical(b[k])]


def frame_pair(key, a, b, left, right):
    import profile_stability as stability
    import numpy as np
    expect(right, tick=left["tick"], image=left["image"])
    extent = tuple(a["controls"]["extent"])
    require(list(extent) == b["controls"]["extent"], "Incompatible dimensions")
    images = [stability.native_image(s["run"], r["image"], r["imageSha256"], extent)
              for s,r in ((a,left),(b,right))]
    distinct = int(np.count_nonzero(np.any(images[0] != images[1], axis=2)))
    require((distinct == 0) == (left["imageSha256"].lower() == right["imageSha256"].lower()),
            "Pixel equality and image pins disagree")
    delta = {k:right["work"][k]-left["work"][k] for k in COUNTERS}
    controls = differences(left["controls"], right["controls"])
    return dict(id=key+"-"+str(left["tick"]), tick=left["tick"], images=[left["imageSha256"],right["imageSha256"]],
                differentPixels=distinct, pixelCount=extent[0]*extent[1], rgb8Exact=not distinct,
                physicalExact=not any(delta.values()), workDelta=delta, previousWork=left["work"],
                frames=[left["frame"],right["frame"]], exposureIdentityExact=left["exposure"] == right["exposure"],
                controlDifferences=controls, hdrExact=None)


def pairing(role, api, name, a, b):
    key = f"{role}-{api}-{name}"
    controls = differences(a["controls"], b["controls"])
    frames = [frame_pair(key, a, b, x, y) for x,y in zip(a["frames"], b["frames"], strict=True)]
    require([r["tick"] for r in frames] == (list(range(113,121)) if role == "history" else [120]),
            "Wrong tick coverage")
    identity = ("studySha256", "runId", "logSha256", "launchSha256", "reportSha256", "events")
    return dict(id=key, scene=name, backend=api, role=role, frames=frames, controlDifferences=controls,
                controlValues={k:[a["controls"].get(k), b["controls"].get(k)] for k in controls},
                controlsMatched=not controls and not any(r["controlDifferences"] for r in frames),
                localIdentityDifferences=differences(a["local"], b["local"]),
                sources=[{k:r[k] for k in identity} for r in (a,b)])


def summarize(report):
    cases = report["pairs"]
    required = {f"{role}-{api}-{name}" for role in ROLES for api in scene.APIS for name in scene.SCENES}
    require(len(cases) == 40 and {p["id"] for p in cases} == required, "Missing or duplicate control launches")
    frames = [r for p in cases for r in p["frames"]]
    require(len(frames) == len({r["id"] for r in frames}) == 96, "Wrong frame count")
    for key in ("runId", "launchSha256", "reportSha256"):
        require(len({s[key].lower() for p in cases for s in p["sources"]}) == 80, "Reused control "+key)
    drift = [p["id"] for p in cases if not p["controlsMatched"]]
    pixels = [r["id"] for r in frames if not r["rgb8Exact"]]
    physical = [r["id"] for r in frames if not r["physicalExact"]]
    require(len(report["extended"]) == 8 and set(report["extended"]) ==
            {name+"-"+api for name in scene.SCENES for api in scene.APIS}, "Missing UHD 4 spp capture")
    short = [api for api in scene.APIS if not report["extended"][BISTRO+"-"+api]["events"]["transportOver32"]]
    if short:
        report["errors"].append("No observed Bistro transport longer than 32 on "+", ".join(short))
    if drift:
        report["errors"].append("Comparison controls differ in "+str(len(drift))+" launches")
    report.update(launchPairs=len(cases), framePairs=len(frames), controlsMatched=not drift, controlFailures=drift,
                  rgb8Exact=not pixels, rgb8Failures=pixels, physicalExact=not physical, physicalFailures=physical,
                  observedEquivalent=not (drift or pixels or physical), hdrMeasured=False, hdrExact=None,
                  bistroOver32=not short, bistroFailures=short, evidenceComplete=True, passed=not report["errors"])


def compare(ledger, report):
    prefix = report["prefix"]
    require(prefix in (NEW, BANDED, SEGMENTED), "Unknown host transition")
    pair, pair_pin = document(ledger, pair_label(prefix), "gallery_host_pair.py --prefix "+prefix)
    rebuilt = {NEW:inspect,BANDED:inspect_banded,SEGMENTED:inspect_d}[prefix](ledger)
    require(canonical(pair) == canonical(rebuilt), "Host pair proof changed")
    saved, pin = document(ledger, prefix+"-stability", "profile_stability.py --prefix "+prefix)
    expect(saved, schema="RVX.CinematicStability.v1", prefix=prefix, evidenceComplete=True, passed=True,
           performanceQualification=False, visualApproval=False, numericEvidenceValid=True, errors=[],
           archiveSha256=pair["archives"][prefix]["archiveSha256"], lobeEndpoints=8)
    refs = {p:references(ledger,p,pair["archives"][p]) for p in (OLD, prefix)}
    expect(saved, heroSha256=refs[prefix]["heroSha256"], uhdSha256=refs[prefix]["uhdSha256"])
    expect(refs[prefix]["hero"], catalogs=refs[OLD]["hero"]["catalogs"])
    report.update(hostPairSha256=pair_pin, stabilitySha256=pin, pairs=[], extended={},
                  scope="Same-backend registered captures. RGB8 and physical counters have separate equality results. "
                        "No raw HDR frames or camera matrices. HDR range messages are conditional. Controls use "
                        "the registered camera, schedule, jitter, submissions and available receipts. Only final "
                        "presentations expose ordered materials. A pass validates the evidence, controls and long "
                        "Bistro paths. It does not certify pixel, transport or linear HDR equivalence.")
    for api in scene.APIS:
        for role in ROLES:
            left, right = (read_run(ledger, p, role, api, refs[p]) for p in (OLD, prefix))
            for name in scene.SCENES:
                report["pairs"].append(pairing(role, api, name, left[name], right[name]))
        shots = read_run(ledger, prefix, "uhd-spp4", api, refs[prefix])
        for name, shot in shots.items():
            key = name+"-"+api
            source = saved["cases"][key]["uhd"]["samples"]["4"]
            expect(source, runId=shot["runId"], frame=shot["local"]["frame"]["frameSequence"],
                   logSha256=shot["logSha256"], reportSha256=shot["reportSha256"], launchSha256=shot["launchSha256"],
                   imageSha256=shot["frames"][-1]["imageSha256"], spp=4, extent=[3840,2160])
            require(shot["bounds"] and canonical(source["lobeBounds"]) == canonical(shot["bounds"]),
                    "Different registered lobe history "+key)
            extended = {k:shot[k] for k in ("runId", "studySha256", "logSha256", "events", "bounds")}
            if prefix in (BANDED,SEGMENTED) and api == "vulkan":
                bands = shot["traceBands"]
                expect(bands, frame=source["frame"], width=3840, height=2160, spp=4,
                       count=8, mask=255, pixels=3840*2160)
                expect(source, traceBands=bands)
                extended["traceBands"] = bands
            else:
                require("traceBands" not in shot and "traceBands" not in source, "Unexpected band telemetry")
            report["extended"][key] = extended
    summarize(report)


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--prefix", required=True, choices=[NEW, BANDED, SEGMENTED])
    cli.add_argument("--compare", action="store_true")
    cli.add_argument("--output", type=Path, required=True)
    args = cli.parse_args()
    label = args.prefix+"-host-controls" if args.compare else pair_label(args.prefix)
    require(args.output.absolute() == LAB/(label+".json"), "Unexpected host report path")
    report = base(args.compare, args.prefix)
    try:
        ledger = parse(checked_bytes(scene.ROOT/"feature_list.json"))
        if args.compare:
            compare(ledger, report)
        else:
            report = {NEW:inspect,BANDED:inspect_banded,SEGMENTED:inspect_d}[args.prefix](ledger)
    except (ValueError, KeyError, TypeError, IndexError, AttributeError, OverflowError, OSError, RuntimeError,
            struct.error) as error:
        report["errors"].append(f"{type(error).__name__}: {error}")
        report.update(evidenceComplete=False, passed=False)
    matrix.write_output(args.output, report)
    print(label, report["passed"], report["errors"])
    return 0 if report["passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
