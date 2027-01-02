"""Independent audit of the narrow RVXCook heightfield fixture layout only."""
from collections import Counter
from pathlib import Path
import re

import numpy as np


def require(condition, message):
    if not condition:
        raise ValueError(message)


def line(stream):
    data = stream.readline(4096)
    require(data.endswith(b"\n"), "Missing or oversized metadata line")
    return data[:-1].decode("ascii")


def fields(stream, end, prefix=""):
    result = {}
    while (text := line(stream)) != end:
        key, sep, value = text.partition("=")
        require(sep and key.startswith(prefix), "Unexpected metadata")
        key = key[len(prefix):]
        require(key not in result, "Duplicate metadata")
        result[key] = value
    return result


def arrays(path: Path, cells, tiles):
    """Yield validated local triangles and positions without a whole-scene copy."""
    count = cells*cells*6
    vertices = (cells+1)**2
    with path.open("rb") as stream:
        require(line(stream) == "RVX_MESH_PREBAKE_V1", "Unexpected mesh version")
        header = fields(stream, "RVX_MESH_0_BEGIN")
        require(int(header["meshCount"]) == tiles and header["writtenLODCount"] == "1", "Unexpected mesh count or LOD")
        for index in range(tiles):
            mark = f"RVX_MESH_{index}"
            if index:
                require(line(stream) == mark+"_BEGIN", "Missing mesh")
            meta = fields(stream, mark+"_INDEX_DATA_BEGIN", f"mesh.{index}.")
            expected = dict(primitive="Triangles", indexType="UInt32", vertexCount=vertices,
                            indexCount=count, indexDataSize=count*4, attributeCount=3, subMeshCount=1,
                            writtenLODCount=1)
            expected.update({"subMesh.0.indexOffset": 0, "subMesh.0.baseVertex": 0,
                             "subMesh.0.indexCount": count, "subMesh.0.materialId": 0})
            require(all(meta.get(k) == str(v) for k, v in expected.items()), "Unexpected primitive or material range")
            triangles = np.frombuffer(stream.read(count*4), dtype="<u4")
            require(triangles.size == count and triangles.max() < vertices, "Invalid cooked indices")
            require(line(stream) == "" and line(stream) == mark+"_INDEX_DATA_END", "Truncated indices")
            for slot, (name, components) in enumerate((("normal", 3), ("position", 3), ("uv", 2))):
                key = f"attribute.{slot}."
                size = vertices*components*4
                tag = f"{mark}_ATTRIBUTE_{slot}_DATA"
                require(meta[key+"name"] == name and int(meta[key+"byteSize"]) == size and
                        meta[key+"type"] == "Float" and int(meta[key+"components"]) == components and
                        line(stream) == tag+"_BEGIN name="+name, "Unexpected attribute")
                data = np.frombuffer(stream.read(size), dtype="<f4")
                require(data.nbytes == size and np.isfinite(data).all() and line(stream) == "" and
                        line(stream) == tag+"_END", "Invalid attribute bytes")
                if name == "position":
                    positions = data.reshape(-1, 3)
            require(line(stream) == mark+"_END", "Truncated mesh")
            yield triangles.reshape(-1, 3), positions
        require(line(stream) == "RVX_MESH_PREBAKE_END" and not stream.read(1), "Unexpected mesh trailer")


def audit(model, mesh, summary):
    refs = [int(i) for i in re.findall(r"^node\.\d+\.meshIndex\.\d+=(\d+)$",
                                      model.read_text(encoding="ascii"), re.MULTILINE)]
    expected = Counter({i: summary["copies"] for i in range(summary["tiles"])})
    require(Counter(refs) == expected, "Cooked mesh sharing changed")
    counts = [len(indices) for indices, _ in arrays(mesh, summary["cells"], summary["tiles"])]
    unique, expanded = sum(counts), sum(counts[i] for i in refs)
    require((unique, expanded) == (summary["uniqueTriangles"], summary["expandedTriangles"]),
            "Cooked triangle count mismatch")
    return dict(uniqueTriangles=unique, expandedTriangles=expanded, meshBytes=mesh.stat().st_size,
                modelBytes=model.stat().st_size, instances=len(refs))
