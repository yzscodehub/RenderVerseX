"""Generate metre-scale workshop architecture using verified Poly Haven PBR materials."""
import argparse
import copy
import hashlib
import json
import math
import shutil
import struct
from pathlib import Path

from generate_external_asset_catalog_v4 import asset_content_id, dependency_identity, sorted_records, sha256


def build(source, output):
    source = source.resolve(strict=True)
    if output.exists():
        raise ValueError("Use a new room output directory; existing assets are not overwritten")
    receipt = json.loads((source / "acquisition-2k.json").read_text(encoding="utf-8-sig"))
    for record in receipt["files"]:
        path = (source / record["path"]).resolve(strict=True)
        if not path.is_relative_to(source) or path.stat().st_size != record["byteCount"] or sha256(path) != record["sha256"]:
            raise ValueError("Surface acquisition bytes changed")
    output.mkdir(parents=True)
    document = {"asset":{"version":"2.0","generator":"RenderVerseX workshop architecture v1"},
        "scene":0,"scenes":[{"nodes":[]}],"nodes":[],"meshes":[],"materials":[],
        "images":[],"textures":[],"samplers":[],"buffers":[],"bufferViews":[],"accessors":[]}
    for asset_id in ("concrete_floor_painted", "painted_plaster_wall"):
        root = source / asset_id
        material_source = json.loads((root / f"{asset_id}_2k.gltf").read_text())
        image_base, texture_base, sampler_base = len(document["images"]), len(document["textures"]), len(document["samplers"])
        for original in material_source["images"]:
            path = (root / original["uri"]).resolve(strict=True)
            if not path.is_relative_to(source): raise ValueError("Material image escapes source root")
            relative = Path("textures") / asset_id / path.name
            (output / relative).parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(path, output / relative)
            document["images"].append({"uri":relative.as_posix()})
        document["samplers"].extend(material_source.get("samplers", []))
        for texture in material_source["textures"]:
            value = copy.deepcopy(texture)
            value["source"] += image_base
            if "sampler" in value: value["sampler"] += sampler_base
            document["textures"].append(value)
        material = copy.deepcopy(material_source["materials"][0])
        def remap(value):
            if isinstance(value, dict):
                for key, child in value.items():
                    if key.endswith("Texture") and isinstance(child, dict): child["index"] += texture_base
                    else: remap(child)
            elif isinstance(value, list):
                for child in value: remap(child)
        remap(material)
        material["name"] = asset_id
        document["materials"].append(material)
    document["materials"] += [
        {"name":"PaintedSteel","pbrMetallicRoughness":{"baseColorFactor":[0.08,0.10,0.11,1],"metallicFactor":0.75,"roughnessFactor":0.42}},
        {"name":"BayMarking","pbrMetallicRoughness":{"baseColorFactor":[0.75,0.48,0.035,1],"metallicFactor":0,"roughnessFactor":0.65}},
        {"name":"RoofGlass","alphaMode":"BLEND","doubleSided":True,
         "pbrMetallicRoughness":{"baseColorFactor":[0.94,0.97,1,1],"metallicFactor":0,"roughnessFactor":0.08},
         "extensions":{"KHR_materials_transmission":{"transmissionFactor":0.92},"KHR_materials_ior":{"ior":1.5},
                       "KHR_materials_volume":{"thicknessFactor":0.02,"attenuationColor":[0.9,0.97,1],"attenuationDistance":8}}}]
    document["extensionsUsed"] = ["KHR_materials_transmission","KHR_materials_ior","KHR_materials_volume"]
    binary = bytearray()
    def accessor(values, components, kind, component_type=5126):
        while len(binary)%4: binary.append(0)
        offset = len(binary)
        code = "f" if component_type == 5126 else "I"
        flat = [x for value in values for x in value] if components > 1 else values
        binary.extend(struct.pack("<" + code*len(flat), *flat))
        view = len(document["bufferViews"])
        document["bufferViews"].append({"buffer":0,"byteOffset":offset,"byteLength":len(binary)-offset})
        result = {"bufferView":view,"componentType":component_type,"count":len(values),"type":kind}
        if kind == "VEC3":
            result["min"] = [min(v[i] for v in values) for i in range(3)]
            result["max"] = [max(v[i] for v in values) for i in range(3)]
        document["accessors"].append(result)
        return len(document["accessors"])-1
    def plane(name, center, u, v, material):
        cross = [u[1]*v[2]-u[2]*v[1],u[2]*v[0]-u[0]*v[2],u[0]*v[1]-u[1]*v[0]]
        length = math.sqrt(sum(x*x for x in cross))
        normal = [x/length for x in cross]
        positions = [[center[i]+a*u[i]+b*v[i] for i in range(3)] for a,b in ((-1,-1),(1,-1),(1,1),(-1,1))]
        # The downloaded architectural surfaces cover two physical metres.
        su,sv = math.sqrt(sum(x*x for x in u)),math.sqrt(sum(x*x for x in v))
        primitive = {"attributes":{"POSITION":accessor(positions,3,"VEC3"),
            "NORMAL":accessor([normal]*4,3,"VEC3"),"TEXCOORD_0":accessor([[0,0],[su,0],[su,sv],[0,sv]],2,"VEC2")},
            "indices":accessor([0,1,2,0,2,3],1,"SCALAR",5125),"material":material}
        mesh = len(document["meshes"])
        document["meshes"].append({"name":name,"primitives":[primitive]})
        document["scenes"][0]["nodes"].append(len(document["nodes"]))
        document["nodes"].append({"name":name,"mesh":mesh})
    def box(name,c,s,material):
        x,y,z=[a/2 for a in s]
        for label,delta,u,v in (
            ("top",(0,y,0),(x,0,0),(0,0,-z)),("bottom",(0,-y,0),(x,0,0),(0,0,z)),
            ("front",(0,0,z),(x,0,0),(0,y,0)),("back",(0,0,-z),(-x,0,0),(0,y,0)),
            ("right",(x,0,0),(0,0,-z),(0,y,0)),("left",(-x,0,0),(0,0,z),(0,y,0))):
            plane(name+"-"+label,[c[i]+delta[i] for i in range(3)],u,v,material)
    plane("epoxy-floor",(0,0,0),(7,0,0),(0,0,-5),0)
    plane("back-wall",(0,2.25,-5),(7,0,0),(0,2.25,0),1)
    plane("left-wall",(-7,2.25,0),(0,0,-5),(0,2.25,0),1)
    plane("right-wall",(7,2.25,0),(0,0,5),(0,2.25,0),1)
    box("entry-left",(-6,2.25,5),(2,4.5,.2),1)
    box("entry-right",(6,2.25,5),(2,4.5,.2),1)
    box("entry-header",(0,4.05,5),(10,.9,.2),1)
    plane("ceiling-left",(-4,4.5,0),(3,0,0),(0,0,5),1)
    plane("ceiling-right",(4,4.5,0),(3,0,0),(0,0,5),1)
    plane("skylight",(0,4.5,0),(1,0,0),(0,0,5),4)
    for z in (-3.5,0,3.5): box("roof-beam"+str(z),(0,4.25,z),(14,.25,.16),2)
    for x in (-1.8,1.8): plane("bay-line"+str(x),(x,.004,0),(.035,0,0),(0,0,-3),3)
    box("bench-top",(-4.4,.95,-3.8),(3.2,.1,1),2)
    for x in (-5.8,-3):
        for z in (-4.15,-3.45): box("bench-leg"+str((x,z)),(x,.45,z),(.07,.9,.07),2)
    document["buffers"]=[{"uri":"scene.bin","byteLength":len(binary)}]
    (output/"scene.bin").write_bytes(binary)
    (output/"scene.gltf").write_text(json.dumps(document, separators=(",",":"))+"\n",encoding="utf-8")
    repo = Path(__file__).resolve().parents[2]
    notice = (repo/"Samples/RenderVerseSamples/Assets/LICENSE.generated-fixtures.txt").read_text()
    notice += "\nArchitectural textures: CC0, Powered by Poly Haven.\nhttps://polyhaven.com/license\n"
    notice += "\n".join(a["sourceUrl"] for a in receipt["assets"])+"\n"
    (output/"LICENSE.txt").write_text(notice,encoding="utf-8")
    files = sorted_records([{"path":p.relative_to(output).as_posix(),"purpose":
        "runtime-root" if p.name=="scene.gltf" else "license" if p.name=="LICENSE.txt" else "runtime-dependency",
        "byteCount":p.stat().st_size,"sha256":sha256(p)} for p in output.rglob("*") if p.is_file()])
    entry={"id":"workshop-room-v1","kind":"model","path":"scene.gltf","usagePolicy":"optional-nightly",
        "qualificationEligible":False,"redistributable":True,"license":{"spdxId":"LicenseRef-RenderVerseX-Generated AND CC0-1.0","file":"LICENSE.txt","coverage":"complete-declared-package"},
        "source":{"name":"Authored automotive workshop","uri":"repo://Scripts/Assets/generate_workshop_room.py","author":"RenderVerseX contributors; Poly Haven material authors","version":"1"},
        "attribution":"Powered by Poly Haven; concrete_floor_painted and painted_plaster_wall material authors retained in surface acquisition receipt.",
        "modificationNotice":"Generated 14x10 metre architecture using unmodified downloaded material textures.",
        "files":files,"contentIdentity":dependency_identity(files),"assetContentId":asset_content_id(files)}
    (output/"catalog.json").write_text(json.dumps({"schemaId":"RVX.SampleAssetCatalog","schemaVersion":4,"assets":[entry]},indent=2)+"\n",encoding="utf-8")
    print(f"Generated {len(document['meshes'])} architectural surfaces: {output}")


if __name__ == "__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--surfaces",type=Path,required=True)
    parser.add_argument("--output",type=Path,required=True)
    args=parser.parse_args()
    build(args.surfaces,args.output)
