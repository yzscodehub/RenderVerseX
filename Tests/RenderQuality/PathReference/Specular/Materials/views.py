"""Expose the three pre-blend HDR terms in separate diagnostic PSResolve replays."""
import argparse
from pathlib import Path
import shutil
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
import capture
import evidence
from capture import HOME, ROOT, cook, digest, require, verify

VIEWS = {"incoming": ("scene.rgb", "unshapedConfidence"),
         "screen": ("ssr", "confidence"),
         "local": ("materializedLocal", "probeTotal")}


def shader(source, view):
    require(view in VIEWS and "RVX_STUDY_TERM" not in source, "Invalid or repeated term export")
    rgb,weight = VIEWS[view]
    # Keep the normal receiver path, route, bindings, trace and stored exposure.
    # Only change the observed receiver's output after computing its real blend.
    anchor = "        pixel, uv, world, normal, reflectionGuide, screenSpaceRadiance, confidence);"
    tail = "        output.route = RVX_EncodeCoatFallback((1.0 - confidence) * (1.0 - localWeight));"
    require(source.count(anchor)==source.count(tail)==1 and source.index(anchor)<source.index(tail) and
            source.count("#define RVX_HYBRID_COAT_ROUTE 2")==1 and source.count("#define RVX_SSR_GRID_WALK 1")==1,
            "Expected one native grid, paired confidence and residual output")
    source = source.replace(anchor,anchor+"\n    const float unshapedConfidence = confidence;")
    return source.replace(tail,tail+f"\n        // RVX_STUDY_TERM {view}\n        output.sceneColor = float4({rgb}, {weight});")


def main(tag, package, view):
    root = capture.destination(tag)
    pins = {}
    base = evidence.bind(package,pins)
    require(base["schema"] == cook.SCHEMA and base["grid"] and base["recovery"] and
            cook.inventory(HOME/package/"source") == base["sources"] and
            cook.inventory(HOME/package/"Shaders") == base["shaders"], "Not a current paired room package")
    verify(base["pins"])
    root.mkdir()
    report = dict(schema=cook.SCHEMA, passed=False, sourcePackage=package, diagnosticTerm=view)
    try:
        target = {"dx12":"DX12","vulkan":"Vulkan"}[base["backend"]]
        src = root/"source"
        shutil.copytree(HOME/package/"source",src)
        catalog = capture.read(src/"Programs.rvxshadercatalog.json")
        program, = [r for r in catalog["programs"] if r["asset"]==cook.SSR and r["entry"]=="PSResolve" and
                    r["stage"]=="Pixel" and target in r["backends"]]
        spec = root/"coatterm.rvxshadercatalog.json"
        cook.write(spec,{**catalog,"programs":[program]})
        original = cook.hybrid.pilot.compile_one(root,spec,target,"ordinary")
        key = base["resolve"]
        reference = cook.parts(original,target)
        require(original.relative_to(root/"ordinary").as_posix()==key and
                reference == cook.parts(HOME/package/"Shaders"/key,target), "Control does not reproduce the base PS")
        asset = src/cook.SSR
        asset.write_text(shader(asset.read_text(encoding="utf-8-sig"),view),encoding="utf8",newline="\n")
        probe = cook.hybrid.pilot.compile_one(root,spec,target,"observed")
        require(probe.relative_to(root/"observed").as_posix()==key, "Term escape changed PS key")
        cook.hybrid.compatible(reference,cook.parts(probe,target))
        out = root/"Shaders"
        shutil.copytree(HOME/package/"Shaders",out)
        shutil.copyfile(probe,out/key)
        actual = cook.inventory(out)
        require({**base["shaders"],key:digest(probe)}==actual and
                {**base["sources"],cook.SSR:digest(asset)}==cook.inventory(src), "Unrelated term shader change")
        changed = {**base["changed"],key:actual[key]}
        keys = {n:base[n] for n in ("primary","producer","resolve","extra","filter","trace","recovery")}
        cook.check_package(base["stock"],actual,changed,**keys)
        for path in (Path(__file__).resolve(), Path(capture.__file__), Path(evidence.__file__), spec, original, probe, asset):
            pins[path] = digest(path)
        verify(pins)
        verify(base["pins"])
        report.update(**keys, backend=base["backend"], grid=True, stock=base["stock"], changed=changed,
                      shaders=actual, sources=cook.inventory(src),
                      pins={**base["pins"],**{p.relative_to(ROOT).as_posix():h for p,h in pins.items()}},passed=True)
        print(target,view,key,actual[key])
    except Exception as exc:
        report["failure"]=f"{type(exc).__name__}: {exc}"
        raise
    finally:
        capture.write_json(root/"result.json",report)


if __name__=="__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("tag")
    cli.add_argument("--package",required=True)
    cli.add_argument("--view",choices=VIEWS,required=True)
    main(**vars(cli.parse_args()))
