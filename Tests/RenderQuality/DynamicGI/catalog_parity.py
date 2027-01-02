"""Verify that the optional history package leaves every base program executable and binding unchanged."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import struct

from room import ROOT, TREE, check, sha, write


def parts(path, api):
    data = path.read_bytes()
    check(data[:8] == b"RVXSHD2\0" and len(data) >= 200 and struct.unpack_from("<Q", data, 32)[0] == len(data),
          "Shader header mismatch")
    out = []
    for field in (72, 88, 104, 120):
        start, count = struct.unpack_from("<QQ", data, field)
        check(start >= 200 and count <= len(data)-start, "Invalid shader directory")
        out.append(data[start:start+count])
    check(out[2][:4] == (b"DXBC" if api == "DX12" else b"\x03\x02\x23\x07"), "Wrong shader API")
    return out


def compare(api):
    directory = TREE/"Tests/Fixtures/Gfx25CandidateShaders"/api/api
    package = TREE/"RealScene/RoomLayers"/("pack-gi-"+api.lower())
    inventory = json.loads((package/"inventory.json").read_bytes())
    ordinary = package/"Programs"/api
    merged = package/"Shaders"/api
    def names(folder):
        return {p.name for p in folder.glob("*.rvxshader")}
    known = names(directory)
    check(len(known) == 139 and names(ordinary) == known and names(merged) == set(inventory["programs"])
          and len(names(merged) - known) == 5 and inventory["backend"] == api, "Shader set drift")
    results = []
    for name in sorted(known):
        old, new, combined = [root/name for root in (directory, ordinary, merged)]
        a, b = parts(old, api), parts(new, api)
        check(a == b, "Program key, permutation, bytecode or reflection changed: "+name)
        first, current = sha(old), sha(new)
        check(current == sha(combined) == inventory["programs"][name].lower(), "Merged bytes differ: "+name)
        results.append(dict(file=name, previous=first, current=current,
                            code=hashlib.sha256(b[2]).hexdigest(), reflection=hashlib.sha256(b[3]).hexdigest()))
    return dict(base=len(results), extra=5, metadataOnly=sum(r["previous"] != r["current"] for r in results),
                source=directory.relative_to(ROOT).as_posix(), packaged=sha(package/"inventory.json"), programs=results)


def main(tag):
    check(Path.cwd().resolve() == ROOT and re.fullmatch("[a-z][a-z0-9-]{0,39}", tag), "Expected fresh local tag")
    folder = ROOT/"build/DXRecovery"/tag
    folder.mkdir()
    reports = {api:compare(api) for api in ("DX12", "Vulkan")}
    write(folder/"result.json", dict(schema="RVX.G3.BaseCatalog.v1", backends=reports, tool=sha(Path(__file__))))
    print([(name, report["base"], report["metadataOnly"]) for name, report in reports.items()])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    main(**vars(parser.parse_args()))
