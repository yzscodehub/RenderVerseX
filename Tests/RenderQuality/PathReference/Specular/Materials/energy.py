"""Independent checks of selected-lobe strength, screen/probe energy and transmission."""
import argparse
from pathlib import Path

import numpy as np

import sample_terms as shots
from sample_terms import HOME, capture, require, evidence, host, derived, VIEWS, probe

SCHEMA = "RVX.Specular.MaterialChecks.v1"
SENSOR = capture.station.LIVE
SEEDS = capture.SEEDS
TERMS = ("beauty",*VIEWS)


ulp = capture.readback.half_spacing


def summarize(delta, bound):
    require(delta.size and np.isfinite(delta).all() and np.isfinite(bound).all() and
            (delta>=0).all() and (bound>0).all(), "Invalid comparison range")
    return dict(samples=int(delta.size),mae=float(delta.mean()),p99=float(np.percentile(delta,99)),
                maximum=float(delta.max()),worstFraction=float(np.max(delta/bound)),outside=int((delta>bound).sum()))


def geometry(row,depth,chosen):
    """Project centres using the actual view inverse; bound FP32 dot/division roundoff."""
    yp,xp=np.nonzero(chosen)
    ndc=np.stack(((4*xp+2.5)/1280-1,1-(4*yp+2.5)/720,depth[chosen],np.ones(len(yp))),-1)
    inv=np.array(row["controls"]["camera"]["inverse"],np.float64).reshape(4,4).T
    h=ndc@inv.T
    # Texel normalization and two affine operations, then a four-term dot.
    # This bound is for comparing to the GPU projection, not geometric bias.
    eps=2.**-24
    input_error=np.array([5*eps,5*eps,0,0])
    radius=(np.abs(ndc)@np.abs(inv.T))*8*eps + input_error@np.abs(inv.T)
    w=h[:,3,None]
    require((w>radius[:,3,None]).all(),"Singular projection")
    xyz=h[:,:3]/w
    error=(radius[:,:3]+np.abs(xyz)*radius[:,3,None])/(w-radius[:,3,None])+np.abs(xyz)*3*eps
    distance=np.abs(xyz-np.array(probe.CENTER))/probe.EXTENT
    blend=probe.BLEND/min(probe.EXTENT)
    actual=np.clip((1-distance.max(axis=1))/blend,0,1)
    bound=(error/probe.EXTENT).max(axis=1)/blend+12*eps
    return actual,bound


def energy(scene, baseline, incoming, screen, local, residual):
    """All vectors are already pre-exposed. Carry storage rounding through the two lerps."""
    c0,c,p = (v[:,3] for v in (incoming,screen,local))
    require(all(((a>=0)&(a<=1)).all() for a in (c0,c,p)), "Unbounded confidence or box weight")
    # The original screen confidence is shaped only without a local sample.
    shaped = np.where(p>1e-6,c0,c0*c0)
    before = summarize(np.abs(c-shaped),ulp(c)+2*ulp(c0)+2e-6)
    raw = (1.-c)*(1.-np.where(p>1e-6,p,0))
    route = summarize(np.abs(raw-residual),.5/219+ulp(c)+ulp(p)+3e-6)
    p,c = p[:,None],c[:,None]
    i,s,l = (v[:,:3] for v in (incoming,screen,local))
    lobe = baseline+p*(l-baseline)
    expected = np.maximum(0,i-baseline+lobe+c*(s-lobe))
    # One spacing per decoded half, plus a small FP32 operation bound.
    error_lobe=(1-p)*ulp(baseline)+p*ulp(l)+ulp(p)*np.abs(l-baseline)
    error_route=(1-c)*error_lobe+c*ulp(s)+ulp(c)*np.abs(s-lobe)
    tolerance=ulp(scene)+ulp(i)+ulp(baseline)+error_route+4e-6*(1+i+baseline+s+l)
    blend=summarize(np.abs(scene-expected),tolerance)
    return dict(confidence=before,residual=route,hdr=blend)


def load(label,api,kind,term,pins):
    doc=evidence.bind(label,pins)
    box=kind[1]=="p"
    fraction=kind[0]=="f"
    fast=term=="fast"
    name="beauty" if fast else term
    suite="-".join(("fractional" if fraction else "unit", "box" if box else "ibl",
                    "fast" if fast else "raw", name))
    require(doc["schema"]==shots.SCHEMA and doc["suite"]==suite and doc["backend"]==api and
            doc["box"]==box and doc["glass"]==(name=="beauty") and doc["sensor"]==str(SENSOR) and
            (doc["samples"],doc["mode"],doc["adaptive"])==((8,3,True) if fast else (16,0,False)),
            "Unmatched mode, room or physical path")
    capture.verify(doc["pins"])
    program = evidence.bind(doc["package"],pins)
    hp = HOME/doc["build"]/"result.json"
    require(hp.resolve(strict=True)==hp and (hp.relative_to(capture.ROOT).as_posix(),capture.digest(hp)) in
            evidence.receipts() and doc["pins"].get(str(hp))==capture.digest(hp),"Unbound material binary")
    pins[hp]=capture.digest(hp)
    require(capture.read(hp)["imageSHA256"]==doc["stage"][host.EXE] and
            program.get("diagnosticTerm","beauty")==name and
            all(doc["stage"]["Shaders/"+key]==v for key,v in program["shaders"].items()) and
            capture.finish.inventory(HOME/label/"app")==doc["stage"],"Changed shader or archive")
    expected = capture.PACKAGE
    if fraction:
        evidence.bind("spec-mat-asset",pins)
        expected,more=derived.validate("spec-mat-asset")
        for k,v in more.items():
            require(pins.setdefault(k,v)==v,"Derived package conflict")
    require({p.relative_to(expected).as_posix():capture.digest(p) for p in expected.rglob("*") if p.is_file()} ==
            {k.removeprefix(capture.station.ROOM.as_posix()+"/"):v for k,v in doc["stage"].items()
             if k.startswith(capture.station.ROOM.as_posix()+"/")},"Non-equivalent material archive")
    entries={}
    for row in doc["runs"]:
        folder=evidence.frame(HOME/label,row,pins)
        pose,seed=row["pose"],row["seed"]
        require(row["name"]==f"{pose}-120-{seed}" and row["tick"]==120 and
                Path(capture.read(folder/"sample.json")["assetRoot"])==SENSOR/capture.station.ROOM and
                Path(capture.read(folder/"command.json")["args"][0])==SENSOR/host.EXE,
                "Mismatched actual resource or sensor path")
        require(row["measured"]==shots.observations(folder,row,box,doc["glass"]) and
                row["signal"]==capture.readback.validate(folder,row["frame"],doc["mode"],doc["samples"],fast),
                "Unmatched material signals")
        require((pose,seed) not in entries,"Duplicate material shot")
        entries[pose,seed] = (row,folder,evidence.track(folder,row))
    require(list(entries)==[(p,s) for p in (("fixed","move") if fast else ("fixed",)) for s in SEEDS],
            "Incomplete material series")
    return doc,entries


def unchanged(a,b):
    return np.array_equal(a,b)


def verify_terms(group,box):
    beauty,folder,trajectory = group["beauty"]
    signals={k:capture.readback.read(d) for k,(_,d,_) in group.items()}
    original=signals["beauty"]
    for key,(row,d,track) in group.items():
        require(trajectory==track and row["measured"]["receipt"]==beauty["measured"]["receipt"] and
                all(unchanged(original[n],signals[key][n]) for n in
                    ("material","guide","depth","tag","route","weight","raw","baseline","history")),
                "Term replays differ before the observed blend: "+key)
    selected=original["eligible"]
    terms={key:p["scene"][selected].astype(np.float64) for key,p in signals.items()}
    baseline=original["baseline"][selected,:3].astype(np.float64)
    result=energy(terms["beauty"][:,:3],baseline,terms["incoming"],terms["screen"],terms["local"],
                  original["weight"][selected].astype(np.float64))
    p=terms["local"][:,3]
    expected,uncertainty=geometry(beauty,original["depth"],selected)
    if not box:
        expected[:]=0
    result["volume"]=summarize(np.abs(p-expected),uncertainty+ulp(p))
    result["coverage"]=dict(outside=int((p==0).sum()),transition=int(((p>0)&(p<1)).sum()),
                            inside=int((p==1).sum()))
    require(all(result["coverage"].values()) if box else (p==0).all(), "Inadequate probe coverage")
    full=selected.copy()
    full[selected] = p==1
    require(not original["weight"][full].any() and not original["raw"][full].any() and
            not original["history"][full].any() and not original["reason"][full].any() and
            unchanged(original["scene"][full],original["output"][full]), "Full local coverage retraced or added energy")
    require(not terms["local"][p==0,:3].any() and (not box or np.any(terms["local"][p==1,:3]>0)),
            "Local material term unavailable or leaking")
    result["primaryGlass"] = {k:beauty["measured"]["glass"][k]
                              for k in ("rgbChanged","sampledRgbChanged","alphaChanged","changed")}
    s = beauty["signal"]
    result["secondary"]=dict(rays=s["rays"],proposals=s["proposals"],through=s["through"],thin=s["thin"],
                             nearestThin=s["sampled"]["thin"],skipped=s["zero"])
    require(0<s["thin"]<=s["through"] and s["sampled"]["thin"]>0,
            "No real secondary paths through thin material")
    return result


def material_sites(signal):
    # Resource slots need not agree between installations. Identify the three
    # real receiving roles by their distinct minimum clearcoat roughness.
    roles={}
    for slot in np.unique(signal["material"][signal["eligible"]]):
        mask=signal["eligible"] & (signal["material"]==slot)
        rough=float(signal["guide"][:,:,2][mask].min())
        role, = [name for name,r in (("Floor",.38729833),("TableWood",.2236068),("Paneling",.44721359))
                 if abs(r-rough)<.001]
        require(role not in roles,"Ambiguous material group")
        roles[role]=mask
    require(len(roles)==3,"Missing selected coat role")
    return roles


def strength(original, derived_room):
    a,b = [capture.readback.read(v[1]) for v in (original,derived_room)]
    require(original[-1]==derived_room[-1] and np.array_equal(a["depth"],b["depth"]),
            "Strength changed deterministic camera or device depth")
    ref,trial=material_sites(a),material_sites(b)
    result = {}
    for _,(name,factor) in derived.FACTORS.items():
        src,dst=ref[name],trial[name]
        require(np.all(a["tag"][src]==-1) and np.all(b["tag"][dst]==-factor),"Wrong real material factor")
        same = src & dst & (a["guide"]==b["guide"]).all(axis=-1)
        active = same&a["active"]&b["active"]
        path=active & (a["raw"][:,:,3] == b["raw"][:,:,3])
        require(int(path.sum())>0,"No matching full-budget paths for "+name)
        before=a["raw"][path,:3].astype(np.float64)
        after=b["raw"][path,:3].astype(np.float64)
        require((before>0).any() and (after>0).any(),"Empty strength measurement")
        test=summarize(np.abs(before*factor-after),factor*ulp(before)+ulp(after)+2.e-7)
        test.update(factor=factor,control=int(src.sum()),trial=int(dst.sum()),receiver=int(same.sum()),
                    active=int(active.sum()),matched=int(path.sum()),unmatchedPath=int((active&~path).sum()),
                    ratio=float(after.sum()/before.sum()))
        result[name]=test
    return result


def report_fast(row,folder,track):
    p=capture.readback.read(folder)
    protected=p["eligible"]&~p["active"]
    require(protected.any() and not p["beta"][protected].any() and not p["history"][protected].any() and
            not p["raw"][protected].any() and unchanged(p["output"][protected],p["scene"][protected]),
            "Residual-free samples carried a filtered signal")
    s=row["signal"]
    require(s["reduced"]>0 and s["reuse"]>0 and s["through"]>0 and s["zero"]>0,"Incomplete filtered trial")
    return {**{k:s[k] for k in ("rays","proposals","active","reduced","reuse","zero","through","thin")},
            "sampledProtected":int(protected.sum()),"primaryChanged":row["measured"]["glass"]["rgbChanged"]}


def main(tag,prefix,api):
    root=capture.destination(tag)
    backend={"dx":"dx12","vk":"vulkan"}[api]
    pins={p:capture.digest(p) for p in (Path(__file__).resolve(),Path(shots.__file__),Path(evidence.__file__))}
    root.mkdir()
    labels={k:{term:f"{prefix}-{term}-{k}-{api}" for term in TERMS} for k in ("ue","fe","up","fp")}
    fast=f"{prefix}-fast-fp-{api}"
    data=dict(schema=SCHEMA,backend=backend,labels=labels,fastSeries=fast,passed=False,measurements={},strength={},fast={})
    try:
        groups={k:{term:load(s,backend,k,term,pins) for term,s in labels[k].items()} for k in labels}
        fast_doc,filtered=load(fast,backend,"fp","fast",pins)
        b=groups["ue"]["beauty"][0]
        require(all(d["build"]==b["build"] and d["commit"]==b["commit"] for v in groups.values() for d,_ in v.values())
                and fast_doc["build"]==b["build"] and fast_doc["package"]==b["package"],
                "Unmatched observer build")
        for k,arms in groups.items():
            for term,(doc,_) in arms.items():
                recipe=evidence.bind(doc["package"],pins)
                require(recipe.get("sourcePackage",doc["package"])==b["package"], "Different reference shader set")
        checks={}
        for seed in SEEDS:
            for k,arms in groups.items():
                group={term:rows["fixed",seed] for term,(_,rows) in arms.items()}
                name=f"{k}-{seed}"
                result=verify_terms(group,k[1]=="p")
                data["measurements"][name]=result
                for metric in ("volume","confidence","residual","hdr"):
                    checks[name+"-"+metric]=result[metric]["outside"]==0
                print(name,result["coverage"],result["secondary"],flush=True)
            for where in ("p","e"):
                name=f"{where}-{seed}"
                trial=strength(*[groups[n+where]["beauty"][1]["fixed",seed] for n in ("u","f")])
                data["strength"][name]=trial
                for role,test in trial.items():
                    checks[name+"-"+role]=test["outside"]==0
            for pose in ("fixed","move"):
                data["fast"][f"{pose}-{seed}"]=report_fast(*filtered[pose,seed])
        capture.verify(pins)
        data.update(passed=True,checks=checks,qualified=all(checks.values()),
                    exceptions=[k for k,v in checks.items() if not v],pins={str(k):v for k,v in pins.items()})
        print(backend,"exceptions",data["exceptions"])
    except Exception as error:
        data["failure"]=f"{type(error).__name__}: {error}"
        raise
    finally:
        capture.write_json(root/"result.json",data)


if __name__=="__main__":
    cli=argparse.ArgumentParser(description=__doc__)
    cli.add_argument("tag")
    cli.add_argument("--prefix",required=True)
    cli.add_argument("--api",required=True,choices=("dx","vk"))
    main(**vars(cli.parse_args()))
