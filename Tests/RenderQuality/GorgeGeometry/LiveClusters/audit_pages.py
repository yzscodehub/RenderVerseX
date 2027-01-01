"""Cross-check every Gorge V2 page against V1 and the pinned cooked LOD0 meshes."""
import argparse
from collections import Counter
import hashlib
import mmap
from pathlib import Path
import re
import struct
import sys

import numpy as np

HERE = Path(__file__).resolve().parent
VG = HERE.parents[1]/"VirtualGeometry"
previous = sys.path.copy()
try:
    sys.path[:0] = [str(VG),str(HERE.parent)]
    import gorge
    import leaves
    from cooked import require
    from stage import ROOT, digest, save
finally:
    sys.path[:] = previous

HOME = ROOT/"build/N0"
INPUT = ROOT/"build/DXRecovery"
HEADER = struct.Struct("<8s8I2Q32s32s8s")
PAGE = struct.Struct("<8IQ2I32s")
PAGE_TRIANGLES = 4096
MESH_COUNT = 395
TRIANGLES = 2075964
WALL = 211
SOURCE = "d26acb330b34e52aa8b5205dedfbf959070e4f9ee52333cacafc53d0323b93c6"


def source_meshes():
    # Decode each cooked mesh once, including meshes outside the two rock cohorts.
    # Give _read_mesh a single record so its marker searches remain linear.
    require(gorge.SOURCE == SOURCE and gorge.MESH.resolve(strict=True) == gorge.MESH, "Wrong Gorge source")
    meshes = []
    with gorge.MESH.open("rb") as stream, mmap.mmap(stream.fileno(),0,access=mmap.ACCESS_READ) as data:
        require(hashlib.sha256(data).hexdigest() == SOURCE, "Changed cooked mesh archive")
        locate = gorge.geo._locate
        start = locate(data,b"\nRVX_MESH_0_BEGIN\n")
        require(data[:start].startswith(b"RVX_MESH_PREBAKE_V1\n") and
                int(gorge.geo._fields(data[:start])["meshCount"]) == MESH_COUNT, "Wrong mesh inventory")
        for index in range(MESH_COUNT):
            stop = (locate(data,f"\nRVX_MESH_{index+1}_BEGIN\n".encode(),start+1)
                    if index+1 < MESH_COUNT else len(data))
            blob = data[start:stop]
            start = stop
            fields = gorge.geo._fields(blob[:locate(blob,f"RVX_MESH_{index}_INDEX_DATA_BEGIN".encode())])
            key = f"mesh.{index}."
            mesh = gorge.geo._read_mesh(blob,index)
            stride = {"UInt16":2,"UInt32":4}[mesh.index_type]
            require(fields[key+"subMesh.0.indexOffset"] == fields[key+"subMesh.0.baseVertex"] == "0" and
                    int(fields[key+"indexCount"]) == 3*len(mesh.triangles) and
                    int(fields[key+"indexDataSize"]) == 3*len(mesh.triangles)*stride,
                    f"Mesh {index} does not have one complete zero-based LOD0 section")
            meshes.append(gorge.geo.Mesh(index,mesh.name,mesh.material_index,mesh.positions.astype("<f4"),
                                          mesh.triangles.astype("<u4"),mesh.index_type))
    require(sum(len(m.triangles) for m in meshes) == TRIANGLES and len(meshes[WALL].triangles) == 153472 and
            meshes[WALL].material_index == 11, "Gorge population changed")
    return meshes


def layout(meshes, limit):
    require(limit in (64,128) and meshes, "Expected nonempty 64- or 128-triangle input")
    sizes = [len(m.triangles) for m in meshes]
    require(min(sizes)>0, "Empty mesh")
    pages = sum((n+PAGE_TRIANGLES-1)//PAGE_TRIANGLES for n in sizes)
    clusters = sum((n+limit-1)//limit for n in sizes)
    triangles = sum(sizes)
    directory = HEADER.size+PAGE.size*pages+44*clusters
    archive = directory+16*triangles
    require(directory <= 64*1024*1024 and archive <= 1024**3, "Out-of-policy archive layout")
    return pages,clusters,triangles,directory,archive


def inspect(data, v1, meshes, source, limit):
    pages,clusters,triangles,directory,archive = layout(meshes,limit)
    require(len(data) == archive, "Incorrect archive length")
    values = HEADER.unpack_from(data)
    require(values[:11] == (b"RVXVGPG2",2,128,65536,limit,pages,clusters,triangles,len(meshes),directory,archive)
            and values[11].hex() == source and values[13] == bytes(8), "Wrong page header, source or reserved bytes")
    view = memoryview(data)
    checksum = hashlib.sha256(view[:88])
    checksum.update(bytes(32))
    checksum.update(view[120:directory])
    require(checksum.digest() == values[12], "Directory digest mismatch")
    table, order = leaves.decode(v1,source,limit,triangles,material_table=[m.material_index for m in meshes])
    require(len(table) == clusters and view[128+80*pages:directory] == memoryview(v1)[64:64+44*clusters],
            "V2 cluster table differs from V1")

    page = cluster = triangle = 0
    wall = []
    histogram = Counter()
    for index, mesh in enumerate(meshes):
        count = len(mesh.triangles)
        require(mesh.index == index and np.array_equal(np.sort(order[triangle:triangle+count]),
                                                       np.arange(count,dtype="<u4")),
                f"Missing or duplicated source triangle in mesh {index}")
        for local in range(0,count,PAGE_TRIANGLES):
            # Predict the next range from the source. Never use untrusted
            # offsets or counts to find another record or allocate a buffer.
            n = min(count-local,PAGE_TRIANGLES)
            length = (n+limit-1)//limit
            offset = directory+16*triangle
            entry = PAGE.unpack_from(data,128+page*80)
            require(entry[:-1] == (index,0,mesh.material_index,cluster,length,len(mesh.positions),
                                   0,count,offset,n*16,n), f"Page {page} descriptor or packing changed")
            payload = view[offset:offset+n*16]
            require(hashlib.sha256(payload).digest() == entry[-1], f"Page {page} digest mismatch")
            records = np.frombuffer(payload,"<u4").reshape(n,4)
            ids = order[triangle:triangle+n]
            require(np.array_equal(records[:,0],ids), f"Page {page} source order differs from V1")
            require(np.array_equal(records[:,1:],mesh.triangles[ids]), f"Page {page} source vertex indices changed")

            leaves_in_page = table[cluster:cluster+length]
            starts = np.arange(0,n,limit,dtype=np.intp)
            require(np.all(leaves_in_page[:,0] == index) and np.all(leaves_in_page[:,1] == 0) and
                    np.all(leaves_in_page[:,2] == mesh.material_index) and
                    np.array_equal(leaves_in_page[:,3],triangle+starts) and
                    np.array_equal(leaves_in_page[:,4],np.minimum(n-starts,limit)),
                    f"Page {page} has split, unordered or foreign clusters")
            points = mesh.positions[records[:,1:].reshape(-1)]
            bounds = leaves_in_page[:,5:].view("<f4")
            require(np.array_equal(np.minimum.reduceat(points,3*starts,axis=0),bounds[:,:3]) and
                    np.array_equal(np.maximum.reduceat(points,3*starts,axis=0),bounds[:,3:]),
                    f"Page {page} bounds differ from exact source geometry")
            histogram[n] += 1
            if index == WALL:
                wall.append(dict(page=page,firstCluster=cluster,clusterCount=length,firstTriangle=triangle,
                                 triangleCount=n,fileOffset=offset,byteCount=n*16,sha256=entry[-1].hex()))
            page += 1
            cluster += length
            triangle += n
    require((page,cluster,triangle) == (pages,clusters,triangles), "Uncovered records")
    return dict(schema="RVX.Gorge.PageAudit.v2",fileSha256=hashlib.sha256(view).hexdigest(),
                meshSha256=source,directorySha256=checksum.hexdigest(),v1Sha256=hashlib.sha256(v1).hexdigest(),
                clusterSize=limit,meshCount=len(meshes),pageCount=pages,clusterCount=clusters,
                triangleCount=triangles,archiveBytes=archive,directoryBytes=directory,payloadBytes=archive-directory,
                pageTriangleHistogram=dict(sorted(histogram.items())),fullPages=histogram[PAGE_TRIANGLES],
                wallPages=[p["page"] for p in wall],wallPageDetails=wall,wallMesh=WALL,
                wallTriangleCount=sum(p["triangleCount"] for p in wall),
                wallPayloadBytes=sum(p["byteCount"] for p in wall),
                wallClusterCount=sum(p["clusterCount"] for p in wall))


def audit(file_path: Path, limit: int, *, companion: Path | None = None) -> dict:
    require(limit in (64,128), "Unsupported cluster size")
    archive = Path(file_path).absolute()
    if companion is None:
        companion = INPUT/f"gorge-{limit}"/"geometry.rvvg"
    require(all(p.resolve(strict=True) == p and p.is_file() for p in (archive,companion)), "Redirected audit input")
    meshes = source_meshes()
    _,clusters,triangles,_,size = layout(meshes,limit)
    require(archive.stat().st_size == size and companion.stat().st_size == 96+44*clusters+4*triangles,
            "Wrong V1 or V2 file length")
    result = inspect(archive.read_bytes(),companion.read_bytes(),meshes,SOURCE,limit)
    require(digest(archive) == result["fileSha256"] and digest(companion) == result["v1Sha256"] and
            digest(gorge.MESH) == SOURCE, "Input changed during page audit")
    result.update(archive=str(archive),companion=str(companion),mesh=str(gorge.MESH),passed=True)
    return result


def main(tag, archive, limit):
    require(HOME.resolve() == HOME and INPUT.resolve() == INPUT and
            all(re.fullmatch(r"[a-z][a-z0-9-]{0,47}",name) for name in (tag,archive)), "Invalid local tag")
    folder = HOME/tag
    folder.mkdir(exist_ok=False)
    result = dict(passed=False)
    try:
        paths = [Path(__file__).resolve(),Path(gorge.__file__),Path(leaves.__file__),Path(gorge.geo.__file__),
                 VG/"stage.py",VG/"cooked.py"]
        pins = {p.relative_to(ROOT).as_posix():digest(p) for p in paths}
        report = audit(INPUT/archive/"geometry.rvpages",limit)
        require(all(digest(ROOT/k) == v for k,v in pins.items()), "Audit tools changed")
        result.update(report,tools=pins)
        print("Verified",result["pageCount"],"pages including",len(result["wallPages"]),"for mesh 211")
    except Exception as error:
        result["error"] = f"{type(error).__name__}: {error}"
        raise
    finally:
        save(folder/"result.json",result)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--archive",required=True)
    parser.add_argument("--limit",type=int,choices=(64,128),required=True)
    main(**vars(parser.parse_args()))
