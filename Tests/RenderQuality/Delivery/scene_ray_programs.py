"""Verify the production SceneGI ray arithmetic change on the two complete cooked archives."""
import argparse
from collections import Counter
import json
from pathlib import Path

import matrix
from matrix import checked_bytes, expect, parse, require
import probe_shader_pair as fixture
import scene_transport as scene
import screen_programs as shaders


LIBRARIES = {shaders.HARDWARE, shaders.SCREEN, shaders.GATHER, shaders.SURFACE, shaders.RADIANCE, shaders.ADAPTIVE}
RESOLVE = shaders.COMPUTE[1]


def scene_inventory(root, pins, platform):
    programs = shaders.adaptive_inventory(root, pins, platform)
    # For a permitted code change runtimeIdentity itself need not match. Verify
    # the complete loader request and ABI independently on both sides.
    for name, item in programs.items():
        ray = item["asset"] in LIBRARIES
        if ray or item["asset"] == RESOLVE:
            require(item["entry"] in (shaders.ENTRIES if ray else {"CSMain"}), "Unexpected SceneGI entry")
            expect(item, target="lib_6_3" if ray else "cs_6_0", export=item["entry"], defines=[])
            shaders.check_adaptive_loader(name, checked_bytes(root / name, pins[name]), platform, item)
    return programs


def check(old, new, *, resolve_changed=True):
    require(old.keys() == new.keys() and len(old) == 170, "Different runtime loader inventory")
    require(Counter(p["asset"] for p in old.values())[RESOLVE] == 1, "Missing probe gather program")
    changed = {}
    for path, a in old.items():
        b = new[path]
        expect(b, **{key: a[key] for key in ("asset", "entry", "target", "export", "defines",
                                             "keySha256", "permutationSha256", "reflectionSha256")})
        if a["asset"] in LIBRARIES or (resolve_changed and a["asset"] == RESOLVE):
            require(a["codeSha256"] != b["codeSha256"], "Missing ordered arithmetic in "+path)
            changed[path] = dict(asset=a["asset"], entry=a["entry"], before=a["codeSha256"], after=b["codeSha256"])
        else:
            expect(b, runtimeIdentity=a["runtimeIdentity"], codeSha256=a["codeSha256"])
    for library in LIBRARIES:
        rows = [v for v in changed.values() if v["asset"] == library]
        require(len(rows) == 4 and {r["entry"] for r in rows} == shaders.ENTRIES and
                all(len({r[k] for r in rows}) == 1 for k in ("before", "after")), "Inconsistent exports in "+library)
    return dict(programs=len(old), unchanged=len(old)-len(changed), changed=changed)


def identical(old, new):
    require(old.keys() == new.keys() and len(old) == 170, "Different runtime loader inventory")
    for key, program in old.items():
        expect(new[key], **{field: program[field] for field in
               ("asset", "entry", "target", "export", "defines", *shaders.FIELDS, "runtimeIdentity")})
    return dict(programs=len(old), unchanged=len(old), changed={})


def collect(before, after, result, spirv_reference=None, visibility_only=False):
    require(not visibility_only or spirv_reference, "A visibility change requires separate compiler targets")
    ledger = parse(checked_bytes(scene.ROOT/"feature_list.json"))
    archives = [fixture.load(prefix, ledger) for prefix in (before, after)]
    exe = scene.EXE.relative_to(scene.BUILD).as_posix()
    lhs, rhs = (pins for _, pins in archives)
    require(lhs.keys() == rhs.keys() and len(lhs) == 353, "Expected the complete 5.6b input set")
    assets = [k for k in lhs if k.startswith("Samples/") and k != exe]
    require(len(assets) == 2*len(matrix.PACKAGES) and all(lhs[k] == rhs[k] for k in assets),
            "Changed catalog or sample manifest")
    result.update(assets={k: lhs[k] for k in assets}, hosts=[lhs[exe], rhs[exe]])
    for platform in ("DX12", "Vulkan"):
        reference = archives[0]
        if spirv_reference and platform == "Vulkan":
            reference = fixture.load(spirv_reference, ledger)
            require(reference[1].keys() == rhs.keys() and all(reference[1][k] == rhs[k] for k in assets),
                    "Different SPIR-V control assets")
        old, new = (scene_inventory(root, pins, platform) for root, pins in (reference, archives[1]))
        if visibility_only and platform == "Vulkan":
            result["platforms"][platform] = check(old, new, resolve_changed=False)
        else:
            result["platforms"][platform] = (identical if spirv_reference else check)(old, new)
    result["passed"] = True


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--before", required=True)
    parser.add_argument("--after", required=True)
    parser.add_argument("--spirv-reference", help="Check exact DXIL against --before and exact SPIR-V against this archive")
    parser.add_argument("--visibility-only", action="store_true",
                        help="Require only the six SceneGI ray libraries to change against the SPIR-V reference")
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    result = dict(schema="RVX.SceneRayPrograms.v1", before=args.before, after=args.after,
                  platforms={}, passed=False, errors=[])
    with args.output.open("x", encoding="utf8") as out:
        try:
            if args.spirv_reference:
                result["spirvReference"] = args.spirv_reference
            if args.visibility_only:
                result["visibilityOnly"] = True
            collect(args.before, args.after, result, args.spirv_reference, args.visibility_only)
        except (ValueError, KeyError, TypeError, IndexError, OSError) as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
        json.dump(result, out, indent=2)
        out.write("\n")
    if not result["passed"]:
        print(result["errors"])
        raise SystemExit(1)
    for api, data in result["platforms"].items():
        print(api, data["programs"], data["unchanged"], len(data["changed"]))


if __name__ == "__main__":
    main()
