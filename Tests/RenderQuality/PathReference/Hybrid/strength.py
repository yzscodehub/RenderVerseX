"""Single-frame mixed coat test. Never publish this striped diagnostic as a beauty frame."""
import argparse
import json
from pathlib import Path
import re
import shutil
import subprocess

import numpy as np

from stabilize import (HOME, STOCK, SEEDS, alignment, analyze, capture, confidence, cook, destination,
                       digest, finish, planes, read, require, verify, write_json)

SCHEMA = "RVX.PathReference.HybridStrength.v1"


def fixture(text):
    # Lanes 0/1 isolate the consumer, 2/3/4 exercise old or invalid markers,
    # 5 remains the unit control. Lane 6 changes the physical producer before
    # lobe selection, including its baseline, response and transmission.
    text = cook.base.once(text,"    const float clearcoatFactor = saturate(material.ClearcoatParams.x);",
        """    const uint testLane = (pixel.x / 4u) % 7u;
    const float clearcoatFactor = saturate(material.ClearcoatParams.x) * (testLane == 6u ? 0.5 : 1.0);""")
    return cook.base.once(text,"    SpecularResponse[pixel] = float4(ambient.specular.selectedResponse, selectedTag);",
        """    float testTag = selectedTag;
    if (selectedTag < 0.0)
    {
        if (testLane == 0u) testTag *= 0.25;
        if (testLane == 1u) testTag *= 0.5;
        if (testLane == 2u) testTag = 0.0;
        if (testLane == 3u) testTag = 1.0;
        if (testLane == 4u) testTag = -1.25;
    }
    SpecularResponse[pixel] = float4(ambient.specular.selectedResponse, testTag);""")


def check_signal(base, new):
    # Only common surfaces with identical shading direction and sampling
    # budget support a paired transport ratio. Keep rejected counts visible.
    same = (base["guide"]==new["guide"]).all(axis=-1) & (base["depth"]==new["depth"])
    lane = np.arange(same.shape[1])[None,:] % 7
    out = {}
    for i,tag in enumerate((-.25,-.5,0,1,-1.25,-1,-.5)):
        selected = (lane==i) & base["eligible"]
        match = selected & same & (new["guide"][...,3]==2)
        require(match.sum()>1000 and np.all(new["tag"][match]==tag), "Marker contract drift on lane "+str(i))
        valid = tag in (-.25,-.5,-1)
        require(np.all(new["eligible"][match]==valid), "Old or out-of-range weight accepted")
        item = dict(count=int(match.sum()),differentSurface=int(selected.sum()-match.sum()),tag=tag)
        if valid:
            both = match & (base["weight"]>0) & (new["weight"]>0)
            before = base["traced"][both].astype(np.float32)
            now = new["traced"][both].astype(np.float32)
            err = np.abs(now + tag * before)
            require(both.sum()>1000 and (before.max(axis=1)>0).sum()>1000 and
                    np.all(err<=planes._ulp(now)+abs(tag)*planes._ulp(before)+1.e-7),
                    "Coat term must vary linearly with strength")
            item.update(paired=int(both.sum()),peak=float(err.max()))
        else:
            require(not new["traced"][match].any() and
                    np.array_equal(new["output"][match],new["scene"][match]),"Fallback pixel changed")
        out[str(i)]=item
    return out


def run(tag,variant,base):
    root = destination(tag)
    pins = {}
    require(all(re.fullmatch("[a-z][a-z0-9-]{0,36}",s) for s in (variant,base)),"Bad input tags")
    policy,proof = [analyze.bound(HOME/t/"result.json",pins) for t in (variant,base)]
    require(proof["passed"] and policy["passed"] and proof["schema"]=="RVX.PathReference.StabilizedCoat.v1"
            and policy["schema"]==confidence.SCHEMA and proof["variant"]==variant,"Unverified control")
    api = policy["backend"]
    target = {"dx12":"DX12","vulkan":"Vulkan"}[api]
    pair = read(HOME/policy["pair"]/"result.json")
    previous, = [v for v in proof["runs"] if v["name"]=="fixed-120-2603-hybrid"]
    folder = HOME/base/previous["name"]
    for table in (policy["pins"],proof["pins"]):
        for p,v in table.items():
            require(pins.setdefault(Path(p),v)==v,"Mixed sources")
    for name,sha in previous["files"].items():
        pins[folder/name]=sha
    pins[Path(__file__).resolve()] = digest(Path(__file__))
    score = read(HOME/proof["score"]/"result.json")
    exe = HOME/score["host"]/capture.host.EXE
    commit = subprocess.check_output(["git","rev-parse","HEAD"],text=True,creationflags=subprocess.CREATE_NO_WINDOW).strip()
    require(cook.inventory(HOME/variant/"source")==policy["sources"] and digest(STOCK)==pins[STOCK] and
            digest(exe)==pins[exe] and commit==score["commit"],"Wrong fixture host")
    verify(pins)
    root.mkdir()
    result = dict(schema=SCHEMA,passed=False,backend=api,variant=variant,base=base)
    try:
        source = root/"source"
        shutil.copytree(HOME/variant/"source",source)
        spec = read(source/"Programs.rvxshadercatalog.json")
        _,two,_ = cook.selection(spec,target)
        entry = two["programs"][0]
        require(entry["asset"]==cook.DEFERRED,"Wrong lighting permutation")
        catalog = root/"surface.rvxshadercatalog.json"
        write_json(catalog,{**spec,"programs":[entry]})
        control = cook.pilot.compile_one(root,catalog,target,"control")
        program = pair["producer"]
        require(control.relative_to(root/"control").as_posix()==program and
                cook.parts(control,target)==cook.parts(HOME/variant/"Shaders"/program,target),"Control drift")
        shader = source/cook.DEFERRED
        shader.write_text(fixture(shader.read_text(encoding="utf-8-sig")),encoding="utf8",newline="\n")
        changed = cook.pilot.compile_one(root,catalog,target,"mixed")
        cook.compatible(cook.parts(control,target),cook.parts(changed,target))
        require(cook.inventory(source)=={**policy["sources"],cook.DEFERRED:digest(shader)} and
                changed.relative_to(root/"mixed").as_posix()==program,"Unexpected emitter change")
        app = root/"app"
        files = finish.room.stage(app,HOME/variant/"Shaders")
        require(cook.inventory(app/"Shaders")==policy["shaders"],"Unbound private shader set")
        shutil.copyfile(exe,app/exe.name)
        shutil.copyfile(changed,app/"Shaders"/program)
        files[exe.name],files["Shaders/"+program]=digest(exe),digest(changed)
        require(finish.inventory(app)==files and all(files["Assets/AuthoredLivingRoomCooked/"+
                p.relative_to(capture.PACKAGE).as_posix()]==h for p,h in pins.items()
                if p.is_relative_to(capture.PACKAGE)),"Wrong scene assets")
        row=capture.launch(root,app,api,"fixed",120,SEEDS[0],"hybrid",commit)
        current = root/row["name"]
        require(analyze.journal(folder,previous)==analyze.journal(current,row),"Different pose")
        result["work"]=alignment.controls(previous["controls"],row["controls"])
        header,fields=planes._decode(current)
        result["counters"]=planes._counters(header,(current/"host.log").read_text(encoding="utf8",errors="replace"),
                                           row["frame"],"hybrid")
        result["routes"]=planes._routes(fields)
        result["energy"]=planes._composition("hybrid",fields)
        result["lanes"]=check_signal(planes.read(folder),fields)
        for p in (control,changed,catalog,shader):
            pins[p]=digest(p)
        verify(pins)
        require(finish.inventory(app)==files and finish.inventory(current)==row["files"],"Changed mixed capture")
        result.update(passed=True,row=row,pins={str(p):v for p,v in pins.items()})
        print(api,"verified physical half-strength samples",result["lanes"]["6"]["paired"])
    finally:
        write_json(root/"result.json",result)


if __name__=="__main__":
    cli=argparse.ArgumentParser(description=__doc__)
    cli.add_argument("tag")
    cli.add_argument("--variant",required=True)
    cli.add_argument("--base",required=True)
    run(**vars(cli.parse_args()))
