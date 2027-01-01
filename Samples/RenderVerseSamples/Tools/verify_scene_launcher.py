"""Run the installed PowerShell launcher in an empty directory and inspect its eight-tick output."""

import argparse
from datetime import datetime, timezone
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

import verify_scene_migration as migration
from matrix import checked_bytes, digest, expect, parse, require, uint, write_output

BASE, LAB = migration.BASE, migration.LAB
ENTRY = "Samples/RenderVerseSamples/Tools/verify_scene_launcher.py"
CHECKS = {"dx12": "realtime", "vulkan": "uhd"}


def task(batch, tag, api, package, pin, make_id):
    require(re.fullmatch(r"launch09[a-z0-9]+",batch) and tag in migration.TAGS and api in CHECKS and
            package.is_absolute() and "'" not in str(package) and "\n" not in str(package) and "\r" not in str(package) and
            re.fullmatch(r"ship09-make-"+tag+r"(?:-r[0-9]+)?",make_id) and re.fullmatch(r"[a-f0-9]{64}",pin),
            "Invalid launcher check")
    key = "-".join((batch,tag,api))
    args = ["--batch",batch,"--tag",tag,"--backend",api,"--package",package.as_posix(),
            "--manifest-sha256",pin,"--make-id",make_id,"--output","build/RVXBatch01/"+key+".json"]
    cmd = f"& '{Path(sys.executable).as_posix()}' -B -X utf8 {ENTRY} "+" ".join(
        "'"+v+"'" if j and args[j-1]=="--package" else v for j,v in enumerate(args))
    return key,args,cmd


def check_report(report,tag,api,package,run,*,policy=None,product=None):
    scene = migration.TAGS[tag]
    profile = CHECKS[api]
    quality,mode,spp,w,h = migration.TARGETS[profile]
    frame = uint(report,"presentedFrameSequence",minimum=8)
    expect(report,sampleName=scene,requestedBackend=api,backend=api,submittedFrameSequence=frame,assetLoaded=True,
           width=w,height=h,quality="high",requestedRenderPath="direct",showcaseProfile=quality,
           actualRenderPath="direct+virtual-geometry" if tag in migration.joint.SELECTION else "direct",
           fallbackReasons=[],diagnostics=True,screenshotPath=str(run/"frame.ppm"),**{"pass":True})
    expect(report["readiness"],waitRequested=True,ready=True,maximumFrames=2400,minimumFrames=8)
    root = package/"Assets"/migration.bundle.SCENES[scene][0]
    expect(report["runtimeComposition"],runtimeOnlyComposition=True,cookedShaderProvider=True,
           qualifiedCookedShaderProvider=True,cookedResourcePolicy=True,sourceShaderFallbackEnabled=False,
           cookedShaderRoot=str(package/"Shaders"/migration.BACKENDS[api]),cookedResourceRoot=str(root))
    expect(report["visualContractReceipt"],captureTick=8,captureCarryingFrameSequence=frame,satisfied=True,
           observedPipeline="deferred",cameraBookmarkId="hero")
    exe = report["visualContractReceipt"]["renderExecutionReceipt"]
    expect(exe,backend=api,available=True,graphComposed=True,executionSucceeded=True,presented=True,succeeded=True)
    view = report["visualContractReceipt"]
    expect(view,deterministicQualification=False,fixedTimeNumerator=1,fixedTimeDenominator=60)
    expect(exe["frameIdentity"],frameSequence=frame,
           sceneRevision=uint(view,"captureSceneRevision",minimum=1),
           surfaceGeneration=uint(view,"captureSurfaceGeneration",minimum=1),
           configurationRevision=uint(view,"captureConfigurationRevision",minimum=1))
    camera = uint(view,"captureCameraEntityPacked",minimum=1)
    expect(exe["viewIdentity"],sceneRuntimeId=uint(view,"captureSceneRuntimeId",minimum=1),
           cameraEntityPacked=camera,role="main",subViewIndex=0)
    d = report["renderDiagnostics"]
    expect(d,renderSceneFrameSequence=frame,activeCameraIdentity=camera,nativeValidationEnabled=False,diffuseGIRequested=True,diffuseGICompleted=True,diffuseGIInvalidSamples=0,diffuseGIFailureMask=0,
           completedPresentedFrameSequence=frame,diffuseGIFrameSequence=frame,
           sceneGIRequest=mode,sceneGISamples=spp,materialUsedFallback=False)
    rays = uint(d,"diffuseGIRays",minimum=1)
    receivers = uint(d["sceneGI"],"receivers",minimum=1)
    reflected = uint(d,"litReflectionRays",bits=32)
    expect(d["sceneGI"],litReflections=mode=="lit",shadowTruncated=0)
    require(receivers<=w*h and rays>=spp*receivers+reflected and (reflected>0)==(mode=="lit"),
            "Incomplete GI or missing requested reflection work")
    if tag in migration.joint.SELECTION:
        expect(d,virtualGeometryRequested=True,virtualGeometryBatchCount=1)
        uint(d,"virtualGeometryCommandCount",minimum=1)
        vg = d["virtualGeometry"]
        expect(vg,frameSequence=frame,meshIndex=migration.joint.SELECTION[tag])
        uint(vg,"visibleTriangles",minimum=1)
    account = migration.verify_limits(d,tag,w,policy)
    return dict(name=scene,api=api,profile=profile,frame=frame,extent=[w,h],workAccount=account,
                path=report["actualRenderPath"],rays=rays,receivers=receivers,reflected=reflected,
                **migration.opaque_source_order(d,product or {},tag))


def run_check(ledger,opts,key,product):
    package = opts.package
    destination = LAB/(key+"-evidence")
    require(not destination.exists(),"Occupied launcher evidence")
    command = shutil.which("pwsh")
    require(command is not None,"PowerShell 7 is required")
    ps = Path(command).resolve(strict=True)
    script = package/"Launch.ps1"
    cmd = [str(ps),"-NoLogo","-NoProfile","-NonInteractive","-ExecutionPolicy","Bypass","-File",str(script)]
    if opts.backend=="vulkan":
        cmd.extend(("-Backend","Vulkan","-Profile","cinematic","-UHD"))
    cmd.append("-SelfCheck")
    with tempfile.TemporaryDirectory(prefix="RVX launch check ") as td:
        sandbox = Path(td).resolve(strict=True)
        require(sandbox.parent==Path(tempfile.gettempdir()).resolve(strict=True) and
                not sandbox.is_relative_to(BASE) and not sandbox.is_relative_to(package) and
                not any(sandbox.iterdir()),"Wrong temporary launch location")
        work = sandbox/"External working directory"
        work.mkdir()
        parent = migration.child_environment(os.environ,sandbox,key,opts.backend,migration.joint.current_commit(),work/"unused")
        for name in ("TEMP","LOCALAPPDATA","APPDATA"):
            Path(parent[name]).mkdir(parents=True)
        # The application must not receive the developer's validation paths.
        for k in list(parent):
            if k.startswith("RVX_"):
                del parent[k]
        destination.mkdir()
        log = destination/"launcher.log"
        start = datetime.now(timezone.utc).isoformat()
        with log.open("xb") as output:
            process = subprocess.run(cmd,env=parent,cwd=work,stdout=output,stderr=subprocess.STDOUT,
                                     creationflags=subprocess.CREATE_NO_WINDOW,timeout=1400)
        end = datetime.now(timezone.utc).isoformat()
        if process.returncode:
            # Preserve the failed native report before its isolated work directory expires.
            pattern = "RVX-"+migration.TAGS[opts.tag]+"-"
            candidates = [p for p in (sandbox/"Temp").iterdir()
                          if re.fullmatch(pattern+"[0-9a-f]{32}",p.name) and p.is_dir()]
            if len(candidates)==1:
                failed = candidates[0]/"report.json"
                if failed.is_file() and failed.resolve(strict=True)==failed and failed.stat().st_size <= 64 << 20:
                    with (destination/"rejected-report.json").open("xb") as record:
                        record.write(checked_bytes(failed))
        require(process.returncode==0,"Packaged launcher exited "+str(process.returncode))
        text = checked_bytes(log).decode("utf-8",errors="replace")
        require(text.count("RVX package self-check passed")==1,"Missing explicit launcher completion")
        if CHECKS[opts.backend]=="uhd":
            migration.uhd.check_extent(text,opts.backend)
        run, = [p for p in (sandbox/"Temp").iterdir() if p.is_dir() and
                re.fullmatch("RVX-"+migration.TAGS[opts.tag]+"-[a-f0-9]{32}",p.name)]
        require(run.resolve(strict=True).parent==sandbox/"Temp" and not run.is_symlink(),"Redirected evidence")
        raw = checked_bytes(run/"report.json")
        report = parse(raw)
        result = check_report(report,opts.tag,opts.backend,package,run,
                              policy=product["budgetPolicy"],product=product)
        image = checked_bytes(run/"frame.ppm")
        w,h = result["extent"]
        header = f"P6\n{w} {h}\n255\n".encode()
        require(image.startswith(header) and len(image)==len(header)+3*w*h,"Invalid screenshot")
        pixels = migration.np.frombuffer(image,dtype=migration.np.uint8,offset=len(header)).reshape(-1,3)
        require(int(pixels.max())-int(pixels.min())>8 and migration.np.any(pixels!=pixels[0]),
                "Uniform launcher screenshot")
        for name,data in (("report.json",raw),("frame.ppm",image)):
            with (destination/name).open("xb") as dest:
                dest.write(data)
            checked_bytes(destination/name,digest(data))
        return dict(observation=result,command=cmd,scriptSha256=digest(checked_bytes(script)),
                    executableSha256=product["host"],manifestSha256=opts.manifest_sha256,
                    start=start,end=end,workingDirectory=str(work),
                    files={p.name:digest(checked_bytes(p)) for p in destination.iterdir()})


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--batch",required=True)
    parser.add_argument("--tag",required=True,choices=list(migration.TAGS))
    parser.add_argument("--backend",required=True,choices=list(CHECKS))
    parser.add_argument("--package",required=True,type=Path)
    parser.add_argument("--manifest-sha256",required=True)
    parser.add_argument("--make-id",required=True)
    parser.add_argument("--output",required=True,type=Path)
    opts = parser.parse_args()
    key,argv,cmd = task(opts.batch,opts.tag,opts.backend,opts.package,opts.manifest_sha256,opts.make_id)
    require(Path.cwd()==BASE and sys.argv[1:]==argv and opts.output.absolute()==LAB/(key+".json") and
            not opts.output.exists() and LAB.resolve(strict=True)==LAB,"Changed invocation or occupied target")
    ledger = parse(checked_bytes(BASE/"feature_list.json"))
    active = migration.joint.active(ledger)
    plan, = [s for s in active["verification"] if s["id"]==key]
    expect(plan,required=True,command=cmd,expectedArtifact=argv[-1])
    require(not any(s["verificationId"]==key for s in active["evidence"]),"Repeated launcher check")
    result = dict(schema="RVX.SceneLauncherCheck.v1",passed=False,evidenceComplete=False,errors=[],
                  performanceQualification=False,shippingQualification=False,
                  scope="Eight-tick run via the packaged PowerShell entry point. Full native and "
                        "module observations are recorded separately by the migration matrix.")
    try:
        source = migration.check_package(ledger,opts.package,opts.manifest_sha256,opts.tag,opts.make_id)
        migration.check_campaign_release(source,opts.batch)
        result.update(**run_check(ledger,opts,key,source))
        require(migration.check_package(ledger,opts.package,opts.manifest_sha256,opts.tag,opts.make_id)==source,
                "Changed package after self-check")
        result.update(passed=True,evidenceComplete=True)
    except migration.ERRORS as exc:
        result["errors"].append(f"{type(exc).__name__}: {exc}")
    write_output(opts.output,result)
    print(key,result["errors"] or "Verified")
    return 0 if result["passed"] else 1


if __name__=="__main__":
    raise SystemExit(main())
