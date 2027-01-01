"""Launch one relocated, externally pinned package and replay the actual fixed-camera frame."""
import argparse
import ctypes
from datetime import datetime, timezone
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile
import time

import numpy as np

import make_scene_package as bundle

BASE = bundle.REPO.resolve()
QUALITY = BASE/"Tests/RenderQuality"
sys.path.extend([str(QUALITY/"Delivery"),str(QUALITY/"VirtualGeometry/Delivery")])

import budget_parity as budget
import cinematic_uhd as uhd
import history_parity as history
import joint_run as joint
import matrix
from matrix import checked_bytes, checksum, digest, expect, parse, require, uint
import scene_transport as transport

QUALIFICATION_PREFIX = joint.ORDERED_QUALIFICATION_PREFIX
OPAQUE_SOURCE_ORDER = joint.OPAQUE_SOURCE_ORDER
COOKED_ORDER_PACKETS = "recordedCookedOrderPackets"
OPAQUE_ORDER_FIELDS = (OPAQUE_SOURCE_ORDER, COOKED_ORDER_PACKETS)
HOST_INPUT = transport.EXE.relative_to(transport.BUILD).as_posix()
LAB = BASE/"build/RVXBatch01"
TAGS = {"room":"authored-living-room","station":"roadside-station","gorge":"rainfall-gorge","bistro":"bistro-showcase"}
TARGETS = {"realtime":("realtime","diffuse",1,2560,1440),
           "cinematic":("cinematic","lit",2,2560,1440),
           "uhd":("cinematic","lit",2,3840,2160)}
BACKENDS = {"dx12":"DX12","vulkan":"Vulkan"}
ERRORS = (ValueError,KeyError,TypeError,IndexError,AttributeError,OverflowError,OSError,RuntimeError,
          subprocess.SubprocessError,struct.error)
TOOLS = "Samples/RenderVerseSamples/Tools/"
SCRIPT = f"& '{Path(sys.executable).as_posix()}' -B -X utf8 {TOOLS}verify_scene_migration.py"
NATIVE = {"dx12":"RVX_DX12_DEBUG_QUEUE_REPORT_PATH","vulkan":"RVX_VULKAN_VALIDATION_REPORT_PATH"}


def qualification_archive(ledger, prefix):
    key = prefix+"-input-archive"
    path = joint.registered_archive(ledger,prefix)
    bound = joint.load_evidence(ledger,key,path)
    expect(bound,schema="RVX.SceneTransportCostInputs.v1",prefix=prefix)
    files = bound["files"]
    require(type(files) is dict and len(files)==357 and HOST_INPUT in files,
            "Missing final executable or shader set")
    return files, history.registered_hash(path,ledger,key)


def qualified_inputs(ledger, host, commit):
    """Resolve the checked manifest's executable against the sealed release inputs."""
    require(re.fullmatch(r"[0-9a-f]{64}",host), "Invalid package executable digest")
    prefix = joint.QUALIFICATION_PREFIX
    source, archive_pin = qualification_archive(ledger,prefix)
    ancestry = {}
    if host != source[HOST_INPUT]:
        previous, previous_pin = source, archive_pin
        prefix = QUALIFICATION_PREFIX
        source, archive_pin = qualification_archive(ledger,prefix)
        import cooker_receipts
        publications = cooker_receipts.verify(previous,source,HOST_INPUT)
        ancestry = dict(priorArchiveSha256=previous_pin, priorExecutableSha256=previous[HOST_INPUT],
                        cookerPublications=publications)
    require(source[HOST_INPUT]==host, "Package executable is outside the qualified releases")

    key = joint.preparation_label(prefix)
    path = LAB/(key+".json")
    joint.registered_task(ledger,prefix,"prepare")
    prepared = joint.load_evidence(ledger,key,path)
    expect(prepared,schema="RVX.JointSceneInputs.v1",prefix=prefix,reference="gallery56d",
           indexSha256=archive_pin,host=host,commit=commit,passed=True,errors=[],evidenceComplete=True,
           finalExactPerBackend=172,**ancestry)
    import media_programs
    media_programs.validate_final(ledger,prepared)
    require(set(prepared["cases"])==set(joint.SELECTION),"Missing joint inputs")
    identity = dict(archiveSha256=archive_pin,prepareSha256=history.registered_hash(path,ledger,key))
    # Historical observations are replayed against their original field set.
    if prefix == QUALIFICATION_PREFIX:
        identity["qualificationPrefix"] = prefix
    return source, prepared, identity


def release_identity(product):
    return tuple(product[k] for k in ("host", "archiveSha256", "prepareSha256", "version"))


def check_make_release(product, make_id):
    revision = re.search(r"-r([0-9]+)$",make_id)
    ordered = revision is not None and int(revision[1]) >= 3
    require(product.get("qualificationPrefix") == (QUALIFICATION_PREFIX if ordered else None),
            "Make revision and qualified executable generation differ")


def check_campaign_release(product, batch):
    revision = re.fullmatch(r"(?:ship|origin|launch)09r([0-9]+)",batch)
    if revision is not None:
        expected = QUALIFICATION_PREFIX if int(revision[1]) >= 3 else None
        require(product.get("qualificationPrefix") == expected,
                "Campaign and qualified executable generation differ")


def opaque_source_order(diagnostics, product, tag):
    prefix = product.get("qualificationPrefix")
    if prefix is None:
        require(not set(OPAQUE_ORDER_FIELDS) & diagnostics.keys(),
                "Unexpected opaque source order on the historical release")
        return {}
    require(prefix == QUALIFICATION_PREFIX and all(key in diagnostics for key in OPAQUE_ORDER_FIELDS),
            "Missing qualified opaque source order")
    order_hash = uint(diagnostics,OPAQUE_SOURCE_ORDER,minimum=1)
    packets = uint(diagnostics,COOKED_ORDER_PACKETS,bits=32,minimum=1)
    direct = uint(diagnostics,"gpuDrivenOpaqueDirectDrawCount",bits=32)
    require(packets <= direct + int(tag in joint.SELECTION),"Cooked order exceeds recorded opaque sources")
    return {OPAQUE_SOURCE_ORDER:order_hash, COOKED_ORDER_PACKETS:packets}


def versioned_package(package, pin, tag, ledger):
    scene = TAGS[tag]
    require(package.is_absolute() and package.resolve(strict=True)==package and
            not package.is_relative_to(BASE) and package.name==scene and not package.is_symlink(),
            "Use the standalone package, outside the source tree")
    manifest = package/bundle.MANIFEST
    doc = parse(checked_bytes(manifest,pin))
    selection = tag in joint.SELECTION
    expect(doc,schema="RVX.LocalCookedScene",schemaVersion=1,scene=scene,backend="DX12",profile="realtime",
           platform="windows-x64",virtualGeometry=selection)
    require(re.fullmatch(r"[0-9a-f]{64}",pin), "Manifest pin must come from the independent make result")
    index = {r["path"]:r["sha256"] for r in doc["files"]}
    require(len(index)==len(doc["files"]), "Duplicate package file")
    source, prepared, identity = qualified_inputs(ledger,index[bundle.HOST],joint.current_commit())
    # Prove that the portable tree has both measured backends including the
    # marker files and ordered compiler inventory, not just self-consistent shaders.
    prefix = "Tests/Fixtures/Gfx25CandidateShaders/"
    shaders = {"Shaders/"+k[len(prefix):]:h for k,h in source.items() if k.startswith(prefix)}
    require(len(shaders)==348 and {k:v for k,v in index.items() if k.startswith("Shaders/")}==shaders,
            "Packaged shader publication differs from the final one")
    for name in ("catalog.json","renderverse-samples.json"):
        rel = "Assets/"+bundle.SCENES[scene][0]+"/"+name
        require(index[rel]==source[transport.BIN.relative_to(transport.BUILD).as_posix()+"/"+rel],
                "Packaged scene catalog differs from the final one")
    descriptor = None
    if selection:
        entry = prepared["cases"][tag]
        descriptor = parse(checked_bytes(package/"Geometry/descriptor.json",entry["descriptorSha256"]))
        require(descriptor==entry["description"] and index["Geometry/geometry.rvpages"]==descriptor["pagesSha256"],
                "Different page stream or re-authored descriptor")
        expect(descriptor,meshIndex=joint.SELECTION[tag],scene=scene,maxResidentPages=12,maxInFlight=4)
    recorded = bundle.verify(package,pin,scene)
    expect(recorded,version=doc["version"],fileCount=len(index),manifestSha256=pin)
    return dict(**recorded,package=str(package),host=index[bundle.HOST],descriptor=descriptor,
                budgetPolicy=bundle.budget_policy(doc),
                **identity,
                localDlls=sorted(k for k in index if k.lower().endswith(".dll")),use=doc["assetUse"])


def selected_limit(policy, width):
    require(width in (2560, 3840) and isinstance(policy, dict)
            and policy in ({"qhd":4096, "uhd":4096}, {"qhd":4096, "uhd":6144})
            and all(type(n) is int for n in policy.values()), "Unexpected measured budget policy")
    return policy["uhd" if width == 3840 else "qhd"]


def verify_limits(d, tag, width, policy):
    """The five work limits constrain accounted memory, not total hardware usage."""
    if tag not in joint.SELECTION:
        require(policy is None and not {"workBudget", "shutdownWorkBudget", "gpuSceneBudget"} & d.keys(),
                "Unexpected budget on an ordinary scene")
        return None
    mib = selected_limit(policy, width)
    current, final = d["workBudget"], d["shutdownWorkBudget"]
    occupied = budget.check_snapshot(current, mib << 20)
    after = budget.check_snapshot(final, mib << 20)
    expect(final, epoch=current["epoch"], activeLeases=0)
    require(occupied and not after and not any(final["used"].values()) and
            current["byClass"]["geometry"]["resident"] > 0, "Missing or unreleased scene resources")
    for field in (*budget.COUNTERS, "peakDevice"):
        require(final[field] >= current[field], "Decreasing work account "+field)
    for field in budget.METRICS:
        require(final["peak"][field] >= current["peak"][field], "Decreasing measured peak "+field)
    # The transient pool and geometry totals can overlap. Check the table
    # charge against its own class without adding it twice to the device sum.
    table = budget.amounts(d["gpuSceneBudget"],budget.TABLE_CHARGES)
    geometry = current["byClass"]["geometry"]
    require(table["rejections"] == 0 and
            table["residentBytes"] >= uint(d,"gpuSceneAllocationBytes",minimum=1),
            "Missing or rejected GPUScene table allocation")
    for kind in ("resident","staging"):
        require(table["estimated"+kind.title()+"Bytes"] <= table[kind+"Bytes"] <= geometry[kind],
                "Inconsistent GPUScene table charge")
    return dict(limitMiB=mib, presentedPoolBytes=occupied, presentationPeak=current["peakDevice"],
                gpuSceneBudget=table,
                finalPeak=final["peakDevice"], outstandingLeases=final["activeLeases"],
                poolRejections=final["poolRejections"], deniedUploads=final["deniedUploads"])


def arguments(package,tag,profile,api,stem,*,policy=None):
    scene = TAGS[tag]
    quality,mode,spp,width,height = TARGETS[profile]
    root = package/"Shaders"/BACKENDS[api]
    common = ["--sample",scene,"--backend",api,"--cooked-shader-root",str(root),
              "--showcase-profile",quality,"--pipeline","deferred","--quality","high",
              "--render-path","direct","--view","hero","--width",str(width),"--height",str(height),
              "--scene-gi",mode,"--scene-gi-samples",str(spp)]
    if tag in joint.SELECTION:
        common.extend(("--virtual-geometry",str(package/"Geometry/descriptor.json"),
                       "--render-budget-mib",str(selected_limit(policy,width))))
        if width==2560:
            common.append("--geometry-surfaces")
    return common+["--smoke","--frames","120","--capture-tick","120","--fixed-delta","0.0166666666666667",
                   "--wait-ready","--ready-timeout-ms","1200000","--ready-max-frames","2400",
                   "--report",str(stem)+".json","--screenshot",str(stem)+".ppm",
                   "--diagnostics","--validation","--borderless-window"]


def child_environment(parent, scratch, key, api, commit, stem):
    """Forward no developer variables, project paths, user caches or credentials."""
    root = Path(parent["SystemRoot"])
    env = dict(SystemRoot=str(root),WINDIR=str(root),SYSTEMDRIVE=root.drive,COMSPEC=str(root/"System32/cmd.exe"),
               PATH=os.pathsep.join(str(t)for t in (root/"System32",root)),
               TEMP=str(scratch/"Temp"),TMP=str(scratch/"Temp"),USERPROFILE=str(scratch/"Profile"),
               HOME=str(scratch/"Profile"),LOCALAPPDATA=str(scratch/"Profile/AppData/Local"),
               APPDATA=str(scratch/"Profile/AppData/Roaming"),PROGRAMDATA=parent["PROGRAMDATA"],
               RVX_VALIDATION_RUN_ID=key,RVX_VALIDATION_PRESET=matrix.PRESET,RVX_VALIDATION_SOURCE_COMMIT=commit)
    env[NATIVE[api]] = str(stem)+"-native.json"
    return env


def child_modules(proc):
    """Sample modules only from our still-running cooked child.

    The Windows handle belongs to Popen. Do not enumerate other processes
    or request access to another process in the session.
    """
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    size = ctypes.c_uint32
    pointer = ctypes.c_void_p
    read = kernel.K32EnumProcessModules
    read.argtypes = [pointer,ctypes.POINTER(pointer),size,ctypes.POINTER(size)]
    read.restype = ctypes.c_int
    name_of = kernel.K32GetModuleFileNameExW
    name_of.argtypes = [pointer,pointer,ctypes.c_wchar_p,size]
    name_of.restype = size
    handles = (pointer*2048)()
    count = size()
    if not read(int(proc._handle),handles,ctypes.sizeof(handles),ctypes.byref(count)):
        return []
    require(0<count.value<=ctypes.sizeof(handles) and count.value%ctypes.sizeof(pointer)==0,
            "Invalid child module inventory")
    paths = []
    name = ctypes.create_unicode_buffer(32768)
    for raw in handles[:count.value//ctypes.sizeof(pointer)]:
        n = name_of(int(proc._handle),raw,name,len(name))
        if not n:
            continue  # Modules may unload while the process is alive.
        require(n<len(name),"Truncated child module path")
        paths.append(Path(name.value))
    return paths


def module_path(path):
    """Resolve existing junctions and retain a spelling for vanished modules."""
    require(path.is_absolute(), "Relative module path")
    try:
        return path.resolve(strict=True), True
    except OSError:
        return path.resolve(strict=False), False


def vulkan_manifest_registrations():
    """Read 64-bit Khronos registrations and adapter ICD declarations."""
    if os.name != "nt":
        return
    import winreg

    access = winreg.KEY_READ | winreg.KEY_WOW64_64KEY
    base = r"SOFTWARE\Khronos\Vulkan"
    for hive, label in ((winreg.HKEY_LOCAL_MACHINE, "HKLM"), (winreg.HKEY_CURRENT_USER, "HKCU")):
        for kind in ("Drivers", "ExplicitLayers", "ImplicitLayers"):
            section = base + "\\" + kind
            try:
                with winreg.OpenKey(hive, section, 0, access) as handle:
                    for index in range(winreg.QueryInfoKey(handle)[1]):
                        name, value, kind_ = winreg.EnumValue(handle, index)
                        if kind_ == winreg.REG_DWORD and value == 0:
                            yield Path(os.path.expandvars(name)), label + "\\" + section
            except OSError:
                continue

    adapters = r"SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}"
    try:
        with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, adapters, 0, access) as handle:
            for index in range(winreg.QueryInfoKey(handle)[0]):
                child = winreg.EnumKey(handle, index)
                if not re.fullmatch(r"[0-9]{4}", child):
                    continue
                try:
                    with winreg.OpenKey(handle, child, 0, access) as adapter:
                        names, kind = winreg.QueryValueEx(adapter, "VulkanDriverName")
                except OSError:
                    continue
                if kind in (winreg.REG_SZ, winreg.REG_EXPAND_SZ):
                    names = [names]
                elif kind != winreg.REG_MULTI_SZ:
                    continue
                for name in names:
                    yield Path(os.path.expandvars(name)), "HKLM\\" + adapters + "\\" + child + "\\VulkanDriverName"
    except OSError:
        pass


def registered_vulkan_modules(registrations):
    result = {}
    for manifest, registration in registrations:
        if not manifest.is_absolute() or manifest.suffix.lower() != ".json":
            continue
        try:
            path = manifest.resolve(strict=True)
            data = checked_bytes(path)
            doc = parse(data)
            entries = [doc.get("ICD"), doc.get("layer"), *doc.get("layers", [])]
            for entry in entries:
                if type(entry) is not dict or not isinstance(entry.get("library_path"), str):
                    continue
                library = Path(os.path.expandvars(entry["library_path"]))
                library = library if library.is_absolute() else path.parent/library
                if library.suffix.lower() != ".dll":
                    continue
                normalized, resolved = module_path(library)
                if resolved:
                    pin = dict(manifest=str(path), manifestSha256=digest(data), registration=registration)
                    pins = result.setdefault(normalized, [])
                    if pin not in pins:
                        pins.append(pin)
        except (OSError, ValueError, TypeError, AttributeError, RuntimeError):
            # A stale, foreign or unreadable registration never classifies a module.
            continue
    for pins in result.values():
        pins.sort(key=lambda r: (r["manifest"], r["registration"], r["manifestSha256"]))
    return result


def audit_modules(paths, product, *, windows_root=None, registered=None):
    """Check app-local provenance and classify other observed paths by source."""
    package = Path(product["package"])
    system = Path(os.environ["SystemRoot"]) if windows_root is None else windows_root
    roots = tuple(module_path(system/name)[0] for name in ("System32", "SysWOW64", "WinSxS"))
    if registered is None:
        registered = registered_vulkan_modules(vulkan_manifest_registrations())
    expected = {bundle.HOST.lower(),*(name.lower() for name in product["localDlls"])}
    found = set()
    extras = set()
    sources = {}
    for item in paths:
        canonical, resolved = module_path(item)
        require(not item.is_relative_to(BASE) and not canonical.is_relative_to(BASE),
                "A module was loaded from the source or build tree")
        name = canonical.name.lower()
        record = dict(path=str(canonical), name=name, resolved=resolved)
        if item.name.lower() in expected or name in expected:
            require(resolved and item.parent==package and canonical.parent==package and
                    item.name.lower()==name, "App-local binary was resolved outside the package: "+name)
            record["source"] = "package"
            found.add(name)
        else:
            require(not item.is_relative_to(package) and not canonical.is_relative_to(package),
                    "Unpackaged binary alongside the executable")
            extras.add(item.name.lower())
            if resolved and canonical in registered:
                record.update(source="registered-vulkan", registrations=registered[canonical])
            elif resolved and any(canonical.is_relative_to(root) for root in roots):
                record["source"] = "windows"
            else:
                record["source"] = "unclassified"
        sources[canonical] = record
    require(found==expected,"Unobserved application binaries: "+str(sorted(expected-found)))
    modules = [sources[k] for k in sorted(sources)]
    return dict(verified=sorted(found), externalNames=sorted(extras), modules=modules,
                unclassifiedPaths=[r["path"] for r in modules if r["source"]=="unclassified"])


def launch(key, product, tag, profile, api, stem, commit):
    package = Path(product["package"])
    args = arguments(package,tag,profile,api,stem,policy=product["budgetPolicy"])
    with tempfile.TemporaryDirectory(prefix="RenderVerseX relocated ") as temp:
        sandbox = Path(temp).resolve(strict=True)
        require(sandbox.parent==Path(tempfile.gettempdir()).resolve(strict=True) and
                not sandbox.is_relative_to(BASE) and not sandbox.is_relative_to(package) and
                not any(sandbox.iterdir()),"Expected a new independent temporary directory")
        env = child_environment(os.environ,sandbox,key,api,commit,stem)
        for name in ("TEMP","LOCALAPPDATA","APPDATA"):
            Path(env[name]).mkdir(parents=True)
        work = sandbox/"Unrelated working directory"
        work.mkdir()
        start = datetime.now(timezone.utc).isoformat()
        begin = time.monotonic()
        sampled = set()
        observations = 0
        with stem.with_suffix(".log").open("xb") as log, subprocess.Popen(
                [str(package/bundle.HOST),*args],cwd=work,env=env,stdout=log,stderr=subprocess.STDOUT,
                creationflags=subprocess.CREATE_NO_WINDOW) as child:
            try:
                while True:
                    try:
                        child.wait(timeout=.75)
                        break
                    except subprocess.TimeoutExpired:
                        if time.monotonic()-begin>1500:
                            raise TimeoutError("Relocated scene exceeded its independent process deadline")
                        if child.poll() is None:
                            snapshot = child_modules(child)
                            if snapshot:
                                sampled.update(snapshot)
                                observations += 1
            finally:
                if child.poll() is None:
                    child.kill()
                    child.wait(timeout=30)
            code = child.returncode
        raw = dict(runId=key,processId=child.pid,start=start,end=datetime.now(timezone.utc).isoformat(),exitCode=code,
                   executable=str(package/bundle.HOST),executableSha256=product["host"],arguments=args,
                   environment=env,workingDirectory=str(work),freshDirectory=True,moduleSamples=observations,
                   modulePaths=sorted(str(x) for x in sampled),argumentsFromUnrelatedDirectory=True)
        matrix.write_output(stem.parent/"launch.json",raw)
        require(code==0, f"Relocated {profile} {api} failed ({code})")


def replay_geometry(d, passes, frame, data, width):
    descriptor = data["descriptor"]
    geometry = passes[4]
    audit = width==2560 and descriptor is not None
    for part in joint.VIRTUAL:
        require(sum(values.count(part) for values in passes.values())==int(descriptor is not None) and
                geometry.count(part)==int(descriptor is not None), "Missing or unsolicited virtual geometry stage")
    require(sum(values.count(joint.AUDIT) for values in passes.values())==int(audit),
            "Unexpected surface capture")
    if descriptor is None:
        require("geometryPageActivity" not in d and "geometrySurfaces" not in d, "Unexpected page or surface data")
        return None
    if audit:
        joint.graph_order(passes,True)
        planes = joint.surfaces(d,frame,1)
    else:
        order = [*joint.VIRTUAL[:2],"GBufferPass",joint.VIRTUAL[2],"CameraVelocityPass"]
        require([geometry.index(x) for x in order]==sorted(geometry.index(x) for x in order),
                "Virtual geometry outside GBuffer/capture sequence")
        planes = None
    ev,binding = joint.binding_for(d,descriptor,frame,1,d["presentedMaterialBindings"])
    activity = joint.page_publication(ev,binding,d["geometryPageActivity"],
                                     uint(d["workBudget"],"epoch",minimum=1),descriptor["maxInFlight"])
    # Rebuild the compact source order from the *relocated* model and
    # replay clipping from the read-back matrix and each leaf decision.
    package = Path(data["package"])
    scene = descriptor["scene"]
    root = package/"Assets"/bundle.SCENES[scene][0]
    catalog = parse(checked_bytes(root/"catalog.json"))
    entry, = (row for row in catalog["assets"] if row["id"]==transport.SCENES[scene][0])
    source, = (row for row in entry["files"] if row["path"].endswith(".rvdeps/meshes.rva"))
    pages = package/"Geometry/geometry.rvpages"
    model,mesh = root/entry["path"],root/source["path"]
    require(model.resolve(strict=True).is_relative_to(root) and mesh.resolve(strict=True).is_relative_to(root),
            "Redirected model in package")
    replay = joint.command_replay.replay(ev,pages,model,mesh,mesh_index=descriptor["meshIndex"])
    expect(replay,passed=True,hasVisibleWork=True,pagesSha256=descriptor["pagesSha256"],clusterSize=128)
    visibility = joint.visibility_replay.verify_visibility(
        ev,binding["localToClipBits"],pages,world_bits=binding["worldMatrixBits"],
        view_projection_bits=binding["viewProjectionBits"])
    expect(visibility,passed=True)
    return dict(mesh=ev["meshIndex"],generation=ev["streamGeneration"],material=binding["materialSlot"],
                validIndexBytes=uint(replay,"validIndexBytes",minimum=1),visibility=visibility,
                visibilityDigest=ev["visibilityDigest"],commandDigest=ev["commandDigest"],indexDigest=ev["indexDigest"],
                active=ev["nonEmptyCommands"],commands=ev["submittedCommands"],triangles=ev["visibleTriangles"],
                leaves=ev["visibleLeaves"],source=ev["modelDigest"],publication=activity,surfaces=planes)


def packet_totals(summary,tag):
    # These are two different counters. Northline executes 112 GBuffer
    # packets for 114 direct opaque submissions across both capture profiles.
    plan,done = {"room":(62,62),"station":(132,112),"bistro":(2567,2113),"gorge":(887,424)}[tag]
    expect(summary,available=True,status="completed",plannedPacketCount=plan,executedPacketCount=done)
    return done


def verify_frame(sample,product,api,tag,profile,key,stem,commit):
    name = TAGS[tag]
    package = Path(product["package"])
    root = package/"Assets"/bundle.SCENES[name][0]
    catalog = root/"catalog.json"
    manifest = root/"renderverse-samples.json"
    quality,mode,spp,width,height = TARGETS[profile]
    paged = tag in joint.SELECTION
    scene_id,_,_,(visible,total,transparent) = transport.SCENES[name]
    frame = uint(sample,"presentedFrameSequence",minimum=120)
    expect(sample,schemaId="RVX.SampleReport",sampleName=name,validationRunId=key,requestedBackend=api,backend=api,
           width=width,height=height,requestedRenderPath="direct",assetId=scene_id,assetLoaded=True,
           actualRenderPath="direct+virtual-geometry" if paged else "direct",showcaseProfile=quality,
           quality="high",submittedFrameSequence=frame,screenshotPath=str(stem)+".ppm",diagnostics=True,
           fallbackReasons=[],**{"pass":True})
    expect(sample["readiness"],waitRequested=True,ready=True,timeoutMs=1200000,maximumFrames=2400,minimumFrames=120)
    expect(sample["runtimeComposition"],runtimeOnlyComposition=True,cookedShaderProvider=True,
           qualifiedCookedShaderProvider=True,sourceShaderFallbackEnabled=False,cookedResourcePolicy=True,
           cookedResourceRoot=str(root),cookedShaderRoot=str(package/"Shaders"/BACKENDS[api]),
           shaderProgramProvider="CookedShaderArtifactV2",diagnostic="")
    matrix.asset_location(sample,str(catalog),declared_root=str(root),manifest=str(manifest))
    assets = history.check_assets(sample,root)
    require(set(assets)=={item["id"] for item in parse(checked_bytes(catalog))["assets"]}==
            set(bundle.SCENE_ASSETS[name]),"Missing or unexpected local asset")
    manifest_bytes = checked_bytes(manifest)
    fixed = matrix.read_fixed_time(parse(manifest_bytes),name)
    view = sample["visualContractReceipt"]
    expect(view,satisfied=True,captureTick=120,captureCarryingFrameSequence=frame,cameraBookmarkId="hero",
           requestedPipeline="deferred",observedPipeline="deferred",quality="high",fixedTimeNumerator=1,
           fixedTimeDenominator=60,manifestContentSha256=digest(manifest_bytes),deterministicSeed=fixed["deterministicSeed"])
    exe = view["renderExecutionReceipt"]
    expect(exe,backend=api,graphComposed=True,available=True,executionSucceeded=True,presented=True,succeeded=True)
    expect(exe["build"],sourceCommit=commit,preset=matrix.PRESET)
    expect(exe["frameIdentity"],frameSequence=frame,sceneRevision=view["captureSceneRevision"],
           surfaceGeneration=view["captureSurfaceGeneration"],configurationRevision=view["captureConfigurationRevision"])
    packets = packet_totals(exe["deferredOpaque"],tag)
    d = sample["renderDiagnostics"]
    expect(d,completedPresentedFrameSequence=frame,renderSceneFrameSequence=frame,engineRequiredSceneFrameSequence=frame,
           engineRequiredSceneRevision=view["captureSceneRevision"],activeCameraIdentity=view["captureCameraEntityPacked"],
           renderPolicyRequestFrameSequence=frame,renderPolicyPlanFrameSequence=frame,renderPolicyReportFrameSequence=frame,
           nativeValidationEnabled=True,nativeValidationAvailable=True,nativeValidationReadComplete=True,
           nativeValidationErrorCount=0,nativeValidationWarningCount=0,nativeValidationCorruptionCount=0,
           materialUsedFallback=False,presentedMaterialBindingsAvailable=True,presentedMaterialBindingsOverflow=False,
           opaqueMaterialBindingsAvailable=True,visibleObjectCount=visible,
           **dict.fromkeys(history.NO_LOSS,0),**dict.fromkeys((*history.STAGED,*history.EXECUTED),transparent))
    joint.opaque_lane(d,total,paged)
    materials = d["presentedMaterialBindings"]
    require(materials and all(not x["fallbackUsed"] and x["frameSequence"]==x["presentationSequence"]==frame
                              for x in materials),"Unpresented materials")
    passes = transport.owners(exe,d,frame,mode=="diffuse" and tag!="gorge")
    reference = dict(sceneGIRequest=mode,sceneGISamples=spp,sceneGI=d["sceneGI"],diffuseGIFeatureId=13,
                     presentedFrameSequence=frame)
    if width==3840:
        work = uhd.counters(d,reference,name,frame,exe["lighting"])
    else:
        work = transport.counters(d,reference,name,mode,spp,frame,exe["lighting"])
    history_key = transport.check_history(exe,d,frame)
    if quality=="cinematic":
        uhd.presentation(exe,d,frame,name,passes[2])
    if tag=="gorge":
        require("ObjectVelocityPass" in passes[4] and "RiverSurface" in passes[6] and
                d["vegetationVelocityDraws"]>0 and len(passes[12])==4,"Missing real Gorge passes")
    account = verify_limits(d,tag,width,product["budgetPolicy"])
    vg = replay_geometry(d,passes,frame,product,width)
    return dict(frame=frame,assetId=scene_id,assets=assets,actualPath=sample["actualRenderPath"],
                directDraws=d["gpuDrivenOpaqueDirectDrawCount"],deferredPackets=packets,transparentDraws=transparent,
                materialCount=len(materials),exposure=history_key,work=work,geometry=vg,passes=passes,workAccount=account,
                **opaque_source_order(d,product,tag))


def compare_pixels(current, prior):
    require(current.dtype==prior.dtype==np.uint8 and current.shape==prior.shape and current.shape[-1]==3,
            "Incompatible image samples")
    require(int(current.max())-int(current.min())>8 and np.any(current!=current.reshape(-1,3)[0]),
            "Empty or uniform presented image")
    diff = np.abs(np.subtract(current,prior,dtype=np.int16))
    hist = np.bincount(diff.max(axis=-1).ravel(),minlength=256)
    count = int(hist.sum())
    return dict(pixels=count,differentPixels=count-int(hist[0]),meanAbsChannel=float(diff.mean()),
                p99MaxChannel=int(np.searchsorted(np.cumsum(hist),(99*count+99)//100)),
                maximum=int(diff.max()),meanRGB=current.reshape(-1,3).mean(axis=0).tolist())


def picture(ledger,stem,tag,api,profile):
    def unpack(raw):
        return uhd.pixels(raw) if profile=="uhd" else rgb_qhd(raw)
    def rgb_qhd(raw):
        require(raw.startswith(matrix.HEADER) and len(raw)==len(matrix.HEADER)+2560*1440*3,"Bad 2K P6 frame")
        return np.frombuffer(raw,np.uint8,offset=len(matrix.HEADER)).reshape(-1,3)
    quality = TARGETS[profile][0]
    proof = "gallery56d-uhd" if profile=="uhd" else "gallery56d-hero-r2"
    reference = joint.load_evidence(ledger,proof,LAB/(proof+".json"))
    expect(reference,passed=True,errors=[],visualApproval=False,performanceQualification=False)
    match, = (x for x in reference["frames"] if x["scene"]==TAGS[tag] and x["backend"]==api and x["profile"]==quality)
    first = unpack(checked_bytes(Path(match["image"]),match["imageSha256"])).reshape(-1,3)
    seen = checked_bytes(stem.with_suffix(".ppm"))
    current = unpack(seen).reshape(-1,3)
    return dict(imageSha256=digest(seen),reference=match["runId"],referenceSha256=match["imageSha256"],
                versusGallery=compare_pixels(current,first),width=TARGETS[profile][3],height=TARGETS[profile][4])


def case_id(batch, tag, profile, api):
    require(re.fullmatch(r"ship09[a-z0-9]+",batch) and tag in TAGS and
            profile in TARGETS and api in BACKENDS,"Unexpected migration request")
    return "-".join((batch,tag,profile,api))


def make_arguments(batch, tag, profile, api, package, checked, make_id):
    name = case_id(batch,tag,profile,api)
    require(re.fullmatch(r"ship09-make-"+tag+r"(?:-r[0-9]+)?",make_id) and
            re.fullmatch("[a-f0-9]{64}",checked) and package.is_absolute() and
            not any(c in str(package) for c in ("'","\n","\r","\x00")), "Invalid package source")
    return ["--batch",batch,"--tag",tag,"--profile",profile,"--backend",api,"--package",package.as_posix(),
            "--manifest-sha256",checked,"--make-id",make_id,"--output","build/RVXBatch01/"+name+".json"]


def command(argv):
    return SCRIPT+" "+" ".join(("'"+value+"'") if i and argv[i-1]=="--package" else value
                               for i,value in enumerate(argv))


def registered(ledger,key,argv,*,fresh):
    spec, = (v for v in joint.active(ledger)["verification"] if v["id"]==key)
    path = LAB/(key+".json")
    expect(spec,command=command(argv),required=True,expectedArtifact=path.relative_to(BASE).as_posix())
    require(BASE/argv[-1]==path,"Wrong output")
    if fresh:
        require(sys.argv[1:]==argv and not path.exists() and path.parent.resolve(strict=True)==LAB and
                not any(v["verificationId"]==key for v in joint.active(ledger)["evidence"]),
                "Run invocation or existing evidence conflict")
    return path


def evidence(product, tag, profile, api, key, commit, stem, ledger):
    folder = stem.parent
    require(folder.resolve(strict=True)==folder and not folder.is_symlink(),"Unexpected capture path")
    suffixes = (".json",".ppm","-native.json",".log")
    names = {stem.name+k for k in suffixes} | {"launch.json"}
    require({p.name for p in folder.iterdir()}==names, "Missing or unexpected package validation files")
    raw = {k:checked_bytes(folder/(stem.name+k)) for k in suffixes}
    launch_raw = checked_bytes(folder/"launch.json")
    launch_info = parse(launch_raw)
    package = Path(product["package"])
    scratch = Path(launch_info["workingDirectory"]).parent
    require(scratch.is_absolute() and scratch.name.startswith("RenderVerseX relocated ") and
            not scratch.is_relative_to(BASE) and not scratch.is_relative_to(package), "Not an independent launch")
    expected = child_environment(os.environ,scratch,key,api,commit,stem)
    expect(launch_info,runId=key,executable=str(package/bundle.HOST),executableSha256=product["host"],
           arguments=arguments(package,tag,profile,api,stem,policy=product["budgetPolicy"]),environment=expected,exitCode=0,
           workingDirectory=str(scratch/"Unrelated working directory"),freshDirectory=True)
    uint(launch_info,"moduleSamples",minimum=1)
    modules = audit_modules([Path(x) for x in launch_info["modulePaths"]],product)
    start,end = (datetime.fromisoformat(launch_info[k]) for k in ("start","end"))
    require(start.tzinfo and end.tzinfo and start<end, "Invalid process interval")
    text = raw[".log"].decode("utf-8-sig","replace")
    transport.check_log(text,api)
    require(matrix.check_log(stem.with_suffix(".log"))==digest(raw[".log"]), "Invalid or changed launch log")
    if profile=="uhd":
        uhd.check_extent(text,api)
    transport.check_native(parse(raw["-native.json"]),api)
    sample = parse(raw[".json"])
    result = verify_frame(sample,product,api,tag,profile,key,stem,commit)
    frame = picture(ledger,stem,tag,api,profile)
    require(frame["imageSha256"]==digest(raw[".ppm"]), "Changed screenshot")
    return dict(processId=uint(launch_info,"processId",minimum=1),
                start=launch_info["start"],end=launch_info["end"],modules=modules,
                files={**{stem.name+k:digest(data) for k,data in raw.items()},"launch.json":digest(launch_raw)},
                picture=frame,frame=result)


def check_package(ledger, path, digest_pin, tag, make_id):
    built = joint.load_evidence(ledger,make_id,LAB/(make_id+".log"))
    expect(built,scene=TAGS[tag],manifestSha256=digest_pin)
    product = versioned_package(path,digest_pin,tag,ledger)
    expect(product,version=built["version"],fileCount=built["fileCount"])
    check_make_release(product,make_id)
    return product


def review_all(ledger,batch):
    groups,receipts,intervals = {},[],[]
    locations,profiles,sessions,releases = set(),set(),set(),set()
    commit = joint.current_commit()
    for tag,name in TAGS.items():
        checked = None
        for profile in TARGETS:
            for api in BACKENDS:
                key = case_id(batch,tag,profile,api)
                saved = joint.load_evidence(ledger,key,LAB/(key+".json"))
                expect(saved,schema="RVX.ScenePackageRun.v1",evidenceComplete=True,passed=True,errors=[],
                       scene=name,backend=api,profile=profile,commit=commit,visualApproval=False,
                       performanceQualification=False,shippingQualification=False)
                product = saved["package"]
                site = Path(product["package"])
                pin,source = product["manifestSha256"], saved["madeBy"]
                argv = make_arguments(batch,tag,profile,api,site,pin,source)
                registered(ledger,key,argv,fresh=False)
                if not checked:
                    checked = check_package(ledger,site,pin,tag,source)
                    check_campaign_release(checked,batch)
                    releases.add(release_identity(checked))
                    groups[name] = dict(directory=str(site),manifestSha256=pin,packageFiles=checked["fileCount"])
                    locations.add(site)
                    profiles.add(pin)
                require(product==checked, "Package changed across runs")
                stem = LAB/(key+"-evidence")/"frame"
                actual = evidence(product,tag,profile,api,key,commit,stem,ledger)
                normalized = json.loads(json.dumps(actual,allow_nan=False))
                require(saved["observation"]==normalized,"Original migration receipt changed")
                intervals.append(tuple(datetime.fromisoformat(actual[k]) for k in ("start","end")))
                sessions.add(parse(checked_bytes(stem.parent/"launch.json",actual["files"]["launch.json"]))["workingDirectory"])
                order = {k:actual["frame"][k] for k in OPAQUE_ORDER_FIELDS if k in actual["frame"]}
                receipts.append(dict(key=key,scene=name,api=api,profile=profile,fileSha256=history.registered_hash(
                    LAB/(key+".json"),ledger,key),processId=actual["processId"],start=actual["start"],end=actual["end"],
                    direct=actual["frame"]["directDraws"],virtualGeometry=actual["frame"]["geometry"],
                    picture=actual["picture"],modules=actual["modules"],workAccount=actual["frame"]["workAccount"],
                    rays=actual["frame"]["work"]["diffuseGIRays"],
                    reflections=actual["frame"]["work"]["litReflectionRays"],**order))
    matrix.validate_intervals(intervals)
    require(len(locations)==len(profiles)==4 and len(receipts)==len(sessions)==24,"Incomplete relocation coverage")
    require(len(releases)==1,"Mixed qualified package releases")
    return dict(packages=groups,launches=receipts,processCount=len(receipts))


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--batch",required=True)
    cli.add_argument("--tag",choices=TAGS)
    cli.add_argument("--profile",choices=TARGETS)
    cli.add_argument("--backend",choices=BACKENDS)
    cli.add_argument("--package",type=Path)
    cli.add_argument("--manifest-sha256")
    cli.add_argument("--make-id")
    cli.add_argument("--compare",action="store_true")
    cli.add_argument("--output",type=Path,required=True)
    opts = cli.parse_args()
    ledger = parse(checked_bytes(BASE/"feature_list.json"))
    require(Path.cwd()==BASE and re.fullmatch("ship09[a-z0-9]+",opts.batch),"Wrong task root or batch")
    batch,tag,profile,api = opts.batch,opts.tag,opts.profile,opts.backend
    site,pin,source = opts.package,opts.manifest_sha256,opts.make_id
    require(all((x is None)==opts.compare for x in (tag,profile,api,site,pin,source)), "Mixed review/launch options")
    if opts.compare:
        key = batch+"-review"
        argv = ["--batch",batch,"--compare","--output","build/RVXBatch01/"+key+".json"]
    else:
        key = case_id(batch,tag,profile,api)
        argv = make_arguments(batch,tag,profile,api,site,pin,source)
    path = registered(ledger,key,argv,fresh=True)
    record = dict(schema="RVX.ScenePackageReview.v1" if opts.compare else "RVX.ScenePackageRun.v1",
                  batch=batch,passed=False,evidenceComplete=False,errors=[],visualApproval=False,
                  performanceQualification=False,shippingQualification=False,
                  scope="One ordinary native process per scene, backend and profile. The launches are not timed. "
                        "Application binaries are checked against periodic module snapshots and imported DLLs. "
                        "External module paths are classified by location and registered Vulkan manifests. "
                        "Unclassified paths are recorded without system or driver provenance. "
                        "Gallery differences include changes since the earlier ordinary GI generation. "
                        "The relocated Release showcase is separate from the Shipping consumer.")
    try:
        if opts.compare:
            record.update(**review_all(ledger,batch))
        else:
            data = check_package(ledger,site,pin,tag,source)
            check_campaign_release(data,batch)
            commit = joint.current_commit()
            stem = LAB/(key+"-evidence")/"frame"
            require(not os.path.lexists(stem.parent),"Occupied evidence folder")
            stem.parent.mkdir()
            record.update(package=data,scene=TAGS[tag],profile=profile,backend=api,commit=commit,madeBy=source)
            launch(key,data,tag,profile,api,stem,commit)
            record["observation"] = evidence(data,tag,profile,api,key,commit,stem,ledger)
            require(data==check_package(ledger,site,pin,tag,source),"Changed package after launch")
        record.update(passed=True,evidenceComplete=True)
    except ERRORS as error:
        record["errors"].append(f"{type(error).__name__}: {error}")
    matrix.write_output(path,record)
    print(key,record["errors"] or "Verified")
    return 0 if record["passed"] else 1


if __name__=="__main__":
    raise SystemExit(main())
