"""DX12 masked Gorge experiment. Only DiffuseGIAnyHit may differ from Release."""
import argparse
import json
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys

HERE = Path(__file__).resolve().parent
GI = HERE.parents[2]/"DynamicGI"
sys.path.insert(0,str(GI/"Reflections/Fallback"))
from cook_retrace import COOK, ROOT, SOURCE, TREE, RAY, check, inventory, once, parts, sha, write

HOME = ROOT/"build/N0"
FIXTURE = TREE/"Tests/Fixtures/Gfx25CandidateShaders/DX12"
MARKER = ".rvx-gfx25-candidate-dx12-shaders"
BODY = HERE/"AlphaHit.hlsli"
ENTRY = "DiffuseGIAnyHit"
SCHEMA = "RVX.Gorge.AlphaCook.v1"
ORIGINAL = '''[shader("anyhit")]
void DiffuseGIAnyHit(inout GIPayload payload,BuiltInTriangleIntersectionAttributes hit)
{
    GIResolvedSurface surface; float alpha;
    if (!GIResolve(hit,surface,alpha)) { payload.valid=0; return; }
    RayTracingInstanceMaterialMetadata m=GIMaterials[InstanceID()];
    if ((m.Flags & RT_MATERIAL_ALPHA_TEST)!=0 && alpha<m.MaterialFactors.z) IgnoreHit();
}'''

# RVXSHD2 DX12 reflection v1 in binding order: name, register, kind, array length.
BINDINGS = (("GIMaterials",8,8,1),("GIGeometry",9,8,1),("GITextures",10,4,256),
            ("GIIndices",266,8,128),("GIUVs",394,8,128),("GINormals",522,8,128),
            ("GITangents",650,8,128),("GIDiagnostics",778,1,1))


def shader(text):
    body = BODY.read_text(encoding="utf8").rstrip()
    check(not any(s in body for s in ("#include","register(","GIResolve(","GINormals","GITangents"))
          and "GorgeResolveAlpha" not in text,"Unexpected alpha shader dependency")
    start = text.index("    if (m.SourceMaterialValid != 1")
    end = text.index("    uint3 indices; if (!GILoadIndices",start)
    check(text[start:end] in body and body.count("GISample(")==1 and
          text.count("bool GISample(")==text.count("bool GILoadIndices(")==1,"GI admission or sampler drift")
    return once(text,ORIGINAL,body)


def selection(spec):
    rows = [p for p in spec["programs"] if p["asset"]==RAY and p["entry"]==ENTRY
            and p["stage"]=="AnyHit" and "DX12" in p["backends"]]
    check(len(rows)==1,"Missing or duplicate DX12 AnyHit")
    return {**spec,"programs":rows}


def field(name):
    return struct.pack("<I",len(name))+name.encode("ascii")


def reflection(rows):
    return (struct.pack("<II",1,len(rows))+
            b"".join(field(name)+struct.pack("<4I",0,slot,kind,n) for name,slot,kind,n in rows)+bytes(12))


def validate(control,candidate):
    key = b"".join(map(field,(RAY,ENTRY,"lib_6_3",ENTRY)))
    check(len(control)==len(candidate)==4 and control[0]==candidate[0]==key and
          control[1]==candidate[1]==bytes(4) and control[2]!=candidate[2] and
          all(row[2].startswith(b"DXBC") for row in (control,candidate)), "AnyHit identity or bytecode drift")
    check(control[3]==reflection(BINDINGS),"Unexpected original reflection")
    # Permit no reordering, extra resources, range changes or trailing bytes.
    for removed in ((),(522,),(650,),(522,650)):
        if candidate[3]==reflection([b for b in BINDINGS if b[1] not in removed]):
            return list(removed)
    raise ValueError("Unexpected AnyHit binding delta")


def check_package(stock,shaders,changed,key):
    check(MARKER in stock and re.fullmatch("DX12/[0-9a-f]{16}\\.rvxshader",key) and key in stock and
          stock.keys()==shaders.keys() and changed=={key:shaders[key]} and
          {k:v for k,v in shaders.items() if v!=stock[k]}==changed,"Only AnyHit may change")


def compile_one(root,catalog,name):
    output = root/name
    command = list(map(str,(COOK,"--source",root/"source","--output",output,"--shader-catalog",catalog,
                            "--shader-backend","DX12","--fail-on-errors")))
    write(root/(name+"-command.json"),command)
    with (root/(name+".log")).open("xb") as log:
        subprocess.run(command,cwd=root,stdout=log,stderr=subprocess.STDOUT,timeout=480,check=True,
                       creationflags=subprocess.CREATE_NO_WINDOW)
    program, = output.rglob("*.rvxshader")
    check(program.parent==output/"DX12","Unexpected shader output")
    return program.relative_to(output).as_posix(),program


def main(tag):
    check(Path.cwd().resolve()==ROOT and HOME.resolve(strict=True)==HOME and
          re.fullmatch("[a-z][a-z0-9-]{0,40}",tag),"Expected fresh N0 tag")
    root = HOME/tag
    root.mkdir()
    result = dict(schema=SCHEMA,backend="dx12",status="invalid",passed=False,asset=RAY,entry=ENTRY,
                  scope="Gorge NativePlan only: 887 instances, 388 masked, UV0, packed UInt32, 42/6 textures")
    try:
        inputs = (Path(__file__).resolve(),BODY,HERE.parent/"NativePlan.h",COOK,
                  GI/"Reflections/Fallback/cook_retrace.py",GI/"catalog_parity.py",GI/"room.py",GI/"probes.py")
        pins = {p:sha(p) for p in inputs}
        result["pins"] = {p.relative_to(ROOT).as_posix():h for p,h in pins.items()}
        stock = result["stock"] = inventory(FIXTURE)
        original = result["originalSources"] = inventory(SOURCE)
        source = root/"source"
        shutil.copytree(SOURCE,source)
        check(inventory(source)==original and MARKER in stock,"Incomplete source or DX12 fixture")
        catalog = root/"alpha.rvxshadercatalog.json"
        write(catalog,selection(json.loads((source/"Programs.rvxshadercatalog.json").read_bytes())))
        result["catalogSha256"] = sha(catalog)
        key,stock_file = compile_one(root,catalog,"control")
        control = parts(stock_file,"DX12")
        check(inventory(source)==original and key in stock and control==parts(FIXTURE/key,"DX12"),
              "Fresh AnyHit differs from fixture")
        path = source/RAY
        path.write_text(shader(path.read_text(encoding="utf-8-sig")),encoding="utf8",newline="\n")
        expected = result["privateSources"] = {**original,RAY:sha(path)}
        other,candidate = compile_one(root,catalog,"candidate")
        check(other==key,"AnyHit filename drift")
        result["removedBindings"] = validate(control,parts(candidate,"DX12"))
        package = root/"Shaders"
        shutil.copytree(FIXTURE,package)
        shutil.copyfile(candidate,package/key)
        result.update(control={key:sha(stock_file)},changed={key:sha(candidate)},shaders=inventory(package))
        check_package(stock,result["shaders"],result["changed"],key)
        check(inventory(source)==expected and inventory(SOURCE)==original and inventory(FIXTURE)==stock and
              sha(catalog)==result["catalogSha256"] and all(sha(p)==h for p,h in pins.items()),"Cook inputs drifted")
        result.update(status="measured",passed=True)
        print("Verified DX12 AnyHit",key,"removed",result["removedBindings"],flush=True)
    except Exception as exc:
        result["error"] = f"{type(exc).__name__}: {exc}"
        raise
    finally:
        write(root/"result.json",result)


if __name__=="__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    main(**vars(parser.parse_args()))
