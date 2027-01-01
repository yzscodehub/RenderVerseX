"""Reconstruct the source and contracted distant Gorge surfaces from immutable receipts."""
from collections import Counter
from hashlib import sha256
import json
import mmap
from pathlib import Path
import re
import sys

import numpy as np

HERE = Path(__file__).resolve().parent
previous_path = sys.path.copy()
try:
    sys.path.insert(0,str(HERE.parent))
    import gorge
    import rock_cut
    import rock_raster as raster
    from cooked import require
    from stage import ROOT, digest
finally:
    sys.path[:] = previous_path

# These original run receipts bind their historical binary and dependency
# hashes. A later Release build is not an input to this offline analysis.
RUNS = {
    "dx12":("cut-checked-dx12","7a16e811a4e11889358d6803544bd2b749797fd35b3ca762bed73ec77f39b4d6"),
    "vulkan":("gorge-cut-vulkan","b8f5689882849d42fb5180790a3e6e4eabfd60414cf4e1d1cd2c7af7ff7d8875"),
}
HISTORICAL_EXE = "2052492e2a85a2ca178279bae6128a97735d52defb2712f4e195145254426d17"
POLICIES = ("original","budget")


def pin(pins,path,expected=None):
    require(path.resolve(strict=True)==path and ROOT in path.parents and path.is_file(),"Foreign or missing input")
    key = path.relative_to(ROOT).as_posix()
    if key not in pins:
        pins[key] = digest(path)
    require(expected is None or pins[key]==expected,"Changed input: "+key)
    return pins[key]


def attributes(blob,vertices):
    prefix = "mesh.211."
    begin = gorge.geo._locate(blob,b"RVX_MESH_211_BEGIN")
    end = gorge.geo._locate(blob,b"RVX_MESH_211_INDEX_DATA_BEGIN",begin)
    fields = gorge.geo._fields(blob[begin:end])
    require(int(fields[prefix+"vertexCount"])==vertices,"Vertex population mismatch")
    result = {}
    for i in range(int(fields[prefix+"attributeCount"])):
        key = f"{prefix}attribute.{i}."
        name = fields[key+"name"]
        if name not in ("uv","normal"):
            continue
        n = 2 if name=="uv" else 3
        require(name not in result and fields[key+"type"]=="Float" and fields[key+"normalized"]=="0" and
                int(fields[key+"components"])==n and int(fields[key+"byteSize"])==4*n*vertices,
                "Wrong source layout for "+name)
        marker = f"RVX_MESH_211_ATTRIBUTE_{i}_DATA_BEGIN name={name}".encode()
        start = gorge.geo._locate(blob,marker,end)
        offset = gorge.geo._locate(blob,b"\n",start)+1
        array = np.frombuffer(blob,"<f4",n*vertices,offset).reshape(vertices,n).astype(np.float64)
        require(np.isfinite(array).all(),"Nonfinite source "+name)
        result[name] = array
    require(result.keys()=={"uv","normal"},"Incomplete source streams")
    return result["uv"],result["normal"]


def transform_normals(normal,matrix):
    # Match AppendSurface: float32 inverse transpose, then normalize each
    # transformed vertex separately. Cofactors are columns, as in GLM.
    m = np.asarray(matrix,dtype=np.float32)[:3,:3]
    a,b,c = m.T
    cofactor = np.column_stack((np.cross(b,c),np.cross(c,a),np.cross(a,b)))
    determinant = np.dot(a,cofactor[:,0])
    require(np.isfinite(determinant) and determinant>0,"Invalid instance orientation")
    inverse_t = cofactor*(np.float32(1)/determinant)
    x,y,z = np.asarray(normal,dtype=np.float32).T
    vectors = x[:,None]*inverse_t[:,0]+y[:,None]*inverse_t[:,1]+z[:,None]*inverse_t[:,2]
    length = np.sqrt(np.sum(vectors*vectors,axis=1))
    require(np.isfinite(length).all() and np.all(length>0),"Unusable surface normal")
    return (vectors/length[:,None]).astype(np.float64)


def contract(original,groups,levels,vertices):
    require(len(groups)==len(levels) and len(groups)>0,"Missing group selections")
    seen = np.zeros(len(original),dtype=bool)
    keep = np.ones(len(original),dtype=bool)
    faces = original.copy()
    mapping = np.arange(vertices,dtype=np.intp)
    for group,level in zip(groups,levels,strict=True):
        ids = group.ordinals
        require(level in raster.LEVELS and ids.ndim==1 and ids.dtype.kind in "ui" and len(ids)>0 and
                ids.min()>=0 and ids.max()<len(original) and not seen[ids].any() and len(np.unique(ids))==len(ids),
                "Foreign or duplicated triangle ordinal")
        seen[ids] = True
        if level=="original":
            continue
        pairs = getattr(group,level+"_pairs")
        require(pairs is not None and len(pairs)>0 and pairs.min()>=0 and pairs.max()<vertices and
                len(np.unique(pairs))==2*len(pairs),"Invalid collapse pair")
        mapping[pairs[:,1]] = pairs[:,0]
        remapped = mapping[original[ids]]
        mapping[pairs[:,1]] = pairs[:,1]
        valid = np.all(remapped!=remapped[:,[1,2,0]],axis=1)
        require(np.array_equal(remapped[valid],getattr(group,level)),"Changed contraction survivors")
        faces[ids] = remapped
        keep[ids] = valid
    require(seen.all() and keep.any(),"Incomplete source partition")
    return faces[keep],np.flatnonzero(keep)


def reconstruct(meshes,records,normal,groups,details,expected):
    instances = []
    offset = original_base = budget_base = vertex_base = 0
    hashes = {key:sha256() for key in POLICIES}
    for ordinal,record in enumerate(records):
        index = record["meshIndex"]
        mesh = meshes[index]
        original = mesh.triangles
        block = details[offset:offset+len(groups[index])]
        require(len(block)==len(groups[index]) and all(
            (r["mesh"],r["instance"],r["group"])==(index,ordinal,i) for i,r in enumerate(block)),
            "Unbound node or simplification group")
        offset += len(block)
        if index == 211:
            world_matrix = np.asarray(record["worldMatrix"],dtype="<f4").astype(np.float64)
            world = gorge.transform(mesh.positions,world_matrix).astype(np.float64)
            budget,kept = contract(original,groups[index],[r["level"] for r in block],len(world))
            instances.append(dict(ordinal=ordinal,world=world,normals=transform_normals(normal,world_matrix),
                                  original=original,budget=budget,kept=kept,
                                  originalBase=original_base,budgetBase=budget_base))
        else:
            require(index==212 and all(r["level"]=="original" for r in block),"Unexpected control contraction")
            budget = original
        for policy,faces in (("original",original),("budget",budget)):
            hashes[policy].update((faces+vertex_base).astype("<u4"))
        vertex_base += len(mesh.positions)
        original_base += len(original)
        budget_base += len(budget)
    require(offset==len(details) and len(instances)==9 and budget_base<original_base and
            all(hashes[p].hexdigest()==expected[p] for p in POLICIES),"Global source-order IB mismatch")
    return instances


def validate_buffers(buffers,receipt):
    depth,material = buffers["depth"],buffers["material"]
    foreground = depth<1
    require(np.isfinite(depth).all() and depth.min()>=0 and depth.max()<=1 and
            int(foreground.sum())==receipt["supportedPixels"]>0 and
            np.array_equal(foreground,material!=0),"Depth/material coverage drift")
    actual = {str(k):int(np.count_nonzero(material==k)) for k in (11,12)}
    require(sum(actual.values())==receipt["supportedPixels"] and min(actual.values())>0 and
            actual==receipt["surface"]["materials"],"Unexpected material population")
    for key in ("normal","uv","velocity"):
        require(np.isfinite(buffers[key]).all(),"Nonfinite hardware attachment "+key)
    require(np.all(buffers["normal"][:,:,3][foreground]==1),"Invalid foreground normal alpha")


def hardware(folder,backend,policy,receipt,prepared,pins):
    view,cut,visible,stable,selected,details = prepared
    arm = folder/("distant-"+policy)
    require((receipt["backend"],receipt["view"],receipt["policy"])==(backend,"distant",policy),
            "Mismatched historical replay")
    for name,key in (("view.bin","viewHash"),("cut.bin","cut"),("selection.json","selection"),("host.log","log")):
        pin(pins,arm/name,receipt[key])
    pin(pins,arm/"result.json")
    require(json.loads((arm/"result.json").read_bytes())==receipt and (arm/"view.bin").read_bytes()==view and
            (arm/"cut.bin").read_bytes()==cut and json.loads((arm/"selection.json").read_bytes())==details,
            "Reconstructed camera, selection or cut differs")
    require(receipt["levels"]==dict(Counter(r["level"] for r in details)) and
            receipt["peakBoundPixels"]==max(r["errorPixels"] for r in details)<=raster.BUDGET and
            receipt["selectedIndexHash"]==selected and receipt["visibleHash"]==sha256(visible).hexdigest() and
            (receipt["gpuIndices"],receipt["gpuCommands"])==stable[1:],"Different source or stable index payload")
    log = (arm/"host.log").read_text(encoding="utf8")
    require(re.findall(r"Selected GPU: ([^\r\n]+)",log)==["NVIDIA GeForce RTX 4070 Ti"] and
            re.search(r"\[\s*PASSED\s*\]\s+1 test\.",log) and
            not re.search(r"\[(?:error|critical)\]",log,re.I),"Unclean historical execution")
    result, = re.findall(r"^RVX_VG_RESULT (.+)$",log,re.MULTILINE)
    ordered, = re.findall(r"^RVX_VG_STABLE (.+)$",log,re.MULTILINE)
    surface, = re.findall(r"^RVX_VG_SURFACE (.+)$",log,re.MULTILINE)
    files = receipt["buffers"]
    require(result.split()==list(map(str,(len(visible),np.count_nonzero(visible[:,0]),receipt["actualTriangles"],
            receipt["supportedPixels"],receipt["visibleHash"],files["depth.bin"],files["material.bin"]))) and
            3*receipt["actualTriangles"]==int(visible[:,0].sum()) and ordered.split()==list(map(str,stable)) and
            json.loads(surface)==receipt["surface"] and all(receipt["surface"][k]==0 for k in
            ("depthDiff","coverageDiff","materialDiff","normalDiff","uvDiff","velocityDiff","invalidPixels")),
            "Unmatched original hardware evidence")
    require(files.keys()=={k+".bin" for k in raster.FORMATS}=={p.name for p in (arm/"buffers").iterdir()},
            "Unexpected attachment inventory")
    for name,value in files.items():
        pin(pins,arm/"buffers"/name,value)
    buffers = raster.read_buffers(arm)
    validate_buffers(buffers,receipt)
    return buffers


def load():
    pins = {}
    for path in [Path(__file__).resolve(),Path(gorge.geo.__file__).resolve(),Path(rock_cut.lod.__file__).resolve(),
                 *(HERE.parent/name for name in ("gorge.py","rock_cut.py","rock_raster.py","resident.py",
                                                  "leaves.py","cooked.py","stage.py"))]:
        pin(pins,path)
    sources = (gorge.MESH,gorge.MODEL,gorge.MANIFEST,rock_cut.COLLAPSES,rock_cut.COMPANION)
    for path in sources:
        pin(pins,path)
    meshes,records,_,bookmarks = gorge.inputs()
    camera = raster.camera(bookmarks,"distant")
    current,previous = gorge.cameras(camera,"motion")
    reports = {}
    for backend,(tag,identity) in RUNS.items():
        root = gorge.HOME/tag
        pin(pins,root/"result.json",identity)
        report = json.loads((root/"result.json").read_bytes())
        pin(pins,root/"inputs.json",report["inputs"])
        inputs = json.loads((root/"inputs.json").read_bytes())
        history = inputs["pins"]
        require(report["schema"]=="RVX.Gorge.NativeCut.v1" and report["clean"] and report["mixed"] and
                report["backend"]==inputs["backend"]==backend and inputs["pixelBudget"]==raster.BUDGET and
                inputs["instances"]==records and inputs["generatedCamera"]==camera and
                history[raster.EXE.relative_to(ROOT).as_posix()]==HISTORICAL_EXE,"Wrong historical inputs")
        for path in sources:
            pin(pins,path,history[path.relative_to(ROOT).as_posix()])
        for name,value in history.items():
            if name.endswith(".py"):
                pin(pins,ROOT/name,value)
        reports[backend] = report
    with gorge.MESH.open("rb") as stream,mmap.mmap(stream.fileno(),0,access=mmap.ACCESS_READ) as data:
        uv,normal = attributes(data,len(meshes[211].positions))
    groups = rock_cut.build(meshes)
    prepared = {p:raster.prepare(meshes,records,groups,current,previous,p) for p in POLICIES}
    instances = reconstruct(meshes,records,normal,groups,prepared["budget"][-1],{p:prepared[p][4] for p in POLICIES})
    buffers = {}
    for backend,report in reports.items():
        root = gorge.HOME/RUNS[backend][0]
        buffers[backend] = {}
        for policy in POLICIES:
            row, = (r for r in report["results"] if r["view"]=="distant" and r["policy"]==policy)
            buffers[backend][policy] = hardware(root,backend,policy,row,prepared[policy],pins)
    return dict(uv=uv,instances=instances,current=current,previous=previous,buffers=buffers,pins=pins)
