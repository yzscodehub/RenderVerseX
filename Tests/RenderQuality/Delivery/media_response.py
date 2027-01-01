"""Verify emitted medium settings, four production passes, real shadow work and paired HDR changes."""
import argparse
from datetime import datetime
from pathlib import Path
import re
import sys

import numpy as np

import display_response as display
import matrix
from matrix import checked_bytes, digest, expect, parse, require, uint
import media_programs
import scene_transport as scene

PREFIX = "media84"
BASE = display.LAB
SCENES = display.NAMES
URBAN = ("off","unshadowed","sun","local","both")
ARMS = dict(room=("off","unshadowed"), station=URBAN, bistro=URBAN, gorge=("off","unshadowed","sun"))
SHADOWED = dict(room=0, station=2, gorge=0, bistro=3)
PASSES = ["FroxelVolumetricInjection","FroxelVolumetricZIntegration",
          "FroxelVolumetricTemporalResolve","FroxelVolumetricOpaqueComposite"]
CASES = [(nick,mode,api) for api in scene.APIS for nick,modes in ARMS.items() for mode in (*modes,"repeat")]
PATTERN = (r"RVX_MEDIA84 frame=(\d+) mode=(\w+) active=([01]) sun=([01]) local=([01]) "
           r"density=(\S+) g=(\S+) maxDistance=(\S+) base=(\S+) falloff=(\S+) temporal=([01]) blend=(\S+)")


# The initial DX12 Bistro unshadowed launch stopped before a process
# receipt or image was written. Reserve a separate physical identity for
# that one replacement in both acquisition and independent replay.
def case_label(case):
    require(case in CASES, "Unknown medium case")
    key = "-".join((PREFIX,*case))
    return key+"-r2" if case==("bistro","unshadowed","dx12") else key


def verify_request(ledger, case, *, fresh):
    if case is None:
        name,args = PREFIX+"-compare",["--compare"]
    else:
        name = case_label(case)
        nick,mode,api = case
        args = ["--scene",nick,"--mode",mode,"--backend",api]
    path = BASE/(name+".json")
    target = path.relative_to(scene.ROOT).as_posix()
    args = ["--prefix",PREFIX,*args,"--output",target]
    feature, = (r for r in ledger["features"] if r["id"]=="gfx-24")
    task, = (t for t in feature["verification"] if t["id"]==name)
    command = (f"& '{Path(sys.executable).as_posix()}' -B -X utf8 Tests/RenderQuality/Delivery/media_response.py "+
               " ".join(args))
    expect(task,command=command,required=True,expectedArtifact=target)
    if fresh:
        require(sys.argv[1:]==args and not path.exists() and path.parent.resolve(strict=True)==BASE and
                not any(t["verificationId"]==name for t in feature["evidence"]), "Occupied or foreign run")
    return name, path, command


def product(ledger, live):
    import joint_run
    proof = joint_run.load_evidence(ledger,"media84-programs",BASE/"media84-programs.json")
    expect(proof,schema="RVX.FroxelProgramIsolation.v1",reference="display82b",after=PREFIX,
           evidenceComplete=True,passed=True,errors=[])
    host = display.product(ledger,PREFIX,live=live)
    expect(proof,executableSha256=host["host"],catalogs=host["packages"])
    expect(proof["sourceArchives"],media84=host["indexSha256"])
    for api in ("DX12","Vulkan"):
        expect(proof["controls"][api]["froxel"],changed=4,unchanged=168,unchangedFromGallery=165)
    host["programSha256"] = digest(checked_bytes(BASE/"media84-programs.json"))
    return host


def paths(case):
    label = case_label(case)
    nick, mode, api = case
    root = scene.CAPTURES/label
    stem = root/(SCENES[nick]+"-deferred")
    return label,root,stem,label+"-"+stem.name


def request(case):
    nick,mode,api = case
    args = display.arguments(paths(case)[2],nick,"reference",api)
    require(args[-1]=="--borderless-window","Wrong presentation request")
    return [*args[:-1],"--medium-study","unshadowed" if mode=="repeat" else mode,args[-1]]


def emitted(text, nick, mode, frame):
    require(mode in ARMS[nick] and text.count("RVX_MEDIA84")==1, "Wrong or duplicated medium request")
    result, = re.findall(PATTERN,text)
    enabled = mode!="off"
    directional = mode in ("sun","both")
    local = mode in ("local","both")
    require(result[:5]==(str(frame),mode,str(int(enabled)),str(int(directional)),str(int(local))),
            "Wrong medium receipt mode or frame")
    expected = {"room":[.025,.30,16.,0.,0.],"gorge":[.0026,.30,130.,1.3,.085]}.get(nick,[.008,.30,80.,0.,0.])
    values = [float(v) for v in result[5:]]
    require(all(np.isfinite(values)) and np.allclose(values,[*expected,1,.90],atol=1e-7,rtol=1e-6),
            "Unexpected medium density, scattering, range, height curve or temporal policy")
    return dict(frame=frame,mode=mode,active=enabled,directional=directional,local=local,density=values[0],
                anisotropy=values[1],rangeMeters=values[2],heightBase=values[3],heightFalloff=values[4],
                temporal=True,blend=values[6])


def surface(d,nick):
    sun = nick!="room"
    casts = SHADOWED[nick]
    expect(d,directionalShadowRequested=sun,directionalShadowProducedCascadeCount=3 if sun else 0,
           directionalShadowResolvedCascadeCount=3 if sun else 0,pointShadowRequestedCount=0,
           spotShadowRequestedCount=casts,localShadowRequestCount=casts,localShadowAtlasReady=bool(casts))
    first = uint(d,"directionalShadowDrawCount")
    second = uint(d,"localShadowCasterDrawCount")
    require(bool(first)==sun and bool(second)==bool(casts), "Surface light or shadow work disappeared")
    return dict(cascades=d["directionalShadowResolvedCascadeCount"],spots=casts,sunDraws=first,localDraws=second)


def observe(case,host):
    nick,mode,api = case
    files = paths(case)
    stem = files[2]
    state = display.inspect_files(files,nick,"reference",api,host,request(case))
    def read(ext):
        return checked_bytes(stem.with_suffix(ext),state["files"][stem.name+ext])
    actual = emitted(read(".log").decode("utf8",errors="replace"),nick,
                     "unshadowed" if mode=="repeat" else mode,state["frame"])
    shadows = surface(parse(read(".json"))["renderDiagnostics"],nick)
    require(state["graph"]["12"]==(PASSES if actual["active"] else []),
            "Incomplete medium execution or work on identity branch")
    state.update(medium=actual,surface=shadows)
    return state


def load_case(ledger, case, host):
    key,path,cmd = verify_request(ledger,case,fresh=False)
    feature, = (f for f in ledger["features"] if f["id"]=="gfx-24")
    entry, = (row for row in feature["evidence"] if row["verificationId"]==key)
    expect(entry,command=cmd,artifact=path.relative_to(scene.ROOT).as_posix())
    raw = checked_bytes(path,entry["artifactSha256"])
    report = parse(raw)
    expect(report,schema="RVX.MediumLaunch.v1",prefix=PREFIX,product=host,evidenceComplete=True,errors=[],
           diagnosticOnly=True,performanceQualification=False,visualApproval=False)
    state = observe(case,host)
    require(display.bindings.fingerprint(state)==display.bindings.fingerprint(report["observation"]),
            "Replayed medium capture changed")
    passed = state["sampled"]["passed"]
    expect(report,passed=passed)
    expect(entry,result="passed" if passed else "failed",exitCode=0 if passed else 1)
    return state,digest(raw)

def hdr_difference(a,b):
    """Compare all native pre-tone samples. Leave the producer scale intact."""
    require(a.shape==b.shape and a.ndim==3 and a.shape[-1]==4 and a.dtype==b.dtype==np.float16,
            "Expected two native HDR inputs")
    total = 0
    signed,absolute,maximum = 0.,0.,0.
    brighter,darker = 0,0
    for begin in range(0,len(a),96):
        first = a[begin:begin+96,:,:3].astype(np.float32)
        last = b[begin:begin+96,:,:3].astype(np.float32)
        require(np.isfinite(first).all() and np.isfinite(last).all(),"Non-finite HDR")
        diff = last-first
        luminance = (diff*display.LUMA).sum(axis=-1)
        darker += int(np.count_nonzero(luminance<0))
        brighter += int(np.count_nonzero(luminance>0))
        total += int(np.any(diff!=0,axis=-1).sum())
        signed += float(luminance.sum(dtype=np.float64))
        absolute += float(np.abs(diff).sum(dtype=np.float64))
        maximum = max(maximum,float(np.abs(diff).max()))
    denom = a.shape[0]*a.shape[1]
    return dict(differentPixels=total,pixels=denom,meanAbsoluteRGB=absolute/(3*denom),
                peakRGB=maximum,brighterPixels=brighter,darkerPixels=darker,signedLuminance=signed/denom)


def response(delta, noise, attenuation):
    # Require a distributed response beyond the measured repeat. An
    # attenuation-only treatment should lower whole-frame energy.
    enough = (delta["differentPixels"]>1 and
              delta["meanAbsoluteRGB"]>noise["meanAbsoluteRGB"])
    if attenuation:
        enough = (enough and delta["darkerPixels"]>1 and
                  delta["signedLuminance"] < -abs(noise["signedLuminance"]))
    return enough


def impacts(before,after,noise=None):
    require(before["runId"]!=after["runId"],"Self comparison")
    require((before["medium"]["mode"]==after["medium"]["mode"])==(noise is None),
            "Repeated treatment or wrong control")
    audit = display.inputs(before,after)
    checks = audit["checks"].copy()
    # HDR is the outcome. Pass 12 changes between disabled and enabled arms only.
    del checks["hdr"]
    checks["graph"] = ({k:v for k,v in before["graph"].items() if k!="12"}==
                       {k:v for k,v in after["graph"].items() if k!="12"})
    checks["surfaceShadows"] = before["surface"]==after["surface"]
    def hdr(state):
        return display.raw_buffers(scene.CAPTURES/state["runId"],state["scene"]+"-deferred",state["metadata"])[0]
    optical = hdr_difference(hdr(before),hdr(after))
    first,old = display.images(before)
    last,new = display.images(after)
    attenuation = before["medium"]["mode"]!="off" or before["scene"]==SCENES["room"]
    visible_effect = response(optical,noise,attenuation) if noise is not None else None
    return dict(before=before["runId"],after=after["runId"],observedChecks=audit,held=checks,
                controlsMatched=all(checks.values()),hasMeasuredResponse=visible_effect,hdr=optical,
                immediate=display.delta(first,last),final=display.delta(old,new))


def compare(result, ledger, host):
    rows = {}
    for case in CASES:
        state,pin = load_case(ledger,case,host)
        rows[case] = state
        result["studies"].append(dict(run=state["runId"],sha256=pin,mode=case[1],medium=state["medium"],
                                      surface=state["surface"],toneMatched=state["sampled"]["passed"]))
    require(len(rows)==38 and len({v["runId"] for v in rows.values()})==38,"Incomplete medium controls")
    # Empty native validation queues can legitimately serialize identically.
    # Bind process identity to the launch and host fields, not pixel uniqueness.
    launches = {v["files"]["launch.json"] for v in rows.values()}
    samples = {v["files"][v["scene"]+"-deferred.json"] for v in rows.values()}
    require(len(launches)==len(samples)==len(rows),"Reused launch or host report")
    matrix.validate_intervals([tuple(datetime.fromisoformat(state[k]) for k in ("start","end"))
                               for state in rows.values()])
    result["repeats"] = []
    for api in scene.APIS:
        for nick,modes in ARMS.items():
            check = impacts(rows[nick,"unshadowed",api],rows[nick,"repeat",api])
            result["repeats"].append(check)
            edges = [("off","unshadowed")]
            if "sun" in modes:
                edges.append(("unshadowed","sun"))
            if "both" in modes:
                edges += [("unshadowed","local"),("sun","both"),("local","both")]
            for start,end in edges:
                result["comparisons"].append(impacts(rows[nick,start,api],rows[nick,end,api],check["hdr"]))
    require(len(result["comparisons"])==26,"Missing medium comparisons")
    result.update(captured=38,controlsMatched=all(v["controlsMatched"] for v in result["comparisons"]+result["repeats"]),
                  allResponsesObserved=all(v["hasMeasuredResponse"] for v in result["comparisons"]),
                  toneMatched=all(v["toneMatched"] for v in result["studies"]))
    return result["controlsMatched"] and result["allResponsesObserved"] and result["toneMatched"]


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--prefix",required=True,choices=[PREFIX])
    cli.add_argument("--scene",choices=list(ARMS))
    cli.add_argument("--mode",choices=[*URBAN,"repeat"])
    cli.add_argument("--backend",choices=scene.APIS)
    cli.add_argument("--compare",action="store_true")
    cli.add_argument("--output",required=True,type=Path)
    args = cli.parse_args()
    selection = (args.scene,args.mode,args.backend)
    require(all((v is None)==args.compare for v in selection) and Path.cwd()==scene.ROOT,"Mixed medium study")
    case = None if args.compare else selection
    ledger = parse(checked_bytes(scene.ROOT/"feature_list.json"))
    key,path,_ = verify_request(ledger,case,fresh=True)
    report = dict(schema="RVX.MediumStudy.v1" if args.compare else "RVX.MediumLaunch.v1",prefix=PREFIX,
                  evidenceComplete=False,passed=False,errors=[],diagnosticOnly=True,
                  visualApproval=False,performanceQualification=False,studies=[],comparisons=[],
                  scope="Native 2K Hero 120. Surface shadows are retained. Numerical response compares pre-tone "
                        "HDR, immediate encoded output and presented RGB8, including the other post effects. "
                        "Full-image mean absolute RGB must exceed the unshadowed repeat difference. Shadow and "
                        "room comparisons must also darken by more than absolute repeat luminance drift. "
                        "An observed response does not establish physical accuracy. No per-froxel "
                        "visibility, multi-scattering, causal attribution or visual approval.")
    try:
        host = report["product"] = product(ledger,live=True)
        if args.compare:
            proof = media_programs.check(ledger)
            require(proof==parse(checked_bytes(BASE/"media84-programs.json",host["programSha256"])),
                    "Changed program measurement")
            passed = compare(report,ledger,host)
        else:
            display.launch_files(paths(case),args.backend,host,request(case))
            result = report["observation"] = observe(case,host)
            passed = result["sampled"]["passed"]
        require(host==product(ledger,live=True),"Product changed during study")
        report.update(passed=passed,evidenceComplete=True)
    except display.ERRORS as exc:
        report["errors"].append(f"{type(exc).__name__}: {exc}")
    matrix.write_output(path,report)
    print(key,report["errors"] or report["passed"])
    return 0 if report["passed"] else 1


if __name__=="__main__":
    raise SystemExit(main())
