"""Link a disposable Release observer against the same inputs as the cooked sample."""
import argparse
import importlib.util
from pathlib import Path
import sys

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
HOME = ROOT / "build/Reference"
LAB = HERE.parent / "GorgeGeometry/RTInventory"
SCHEMA = "RVX.SceneInventory.Host.v1"
IMAGE = "SceneInventory.exe"


def load_inventory():
    # These standalone tools use bare imports (notably "build" and "run").
    # Don't let another qualification suite supply, or inherit, their helpers.
    names = ("run", "budget_stock", "run_gorge", "instrument", "build", "build_gorge",
             "budget_frames", "summarize_showcase_gpu", "profile_gorge", "summarize_render_setup", "velocity_run")
    saved = {k: sys.modules.pop(k) for k in names if k in sys.modules}
    paths = sys.path[:]
    try:
        spec = importlib.util.spec_from_file_location("scene_inventory_gorge", LAB / "inventory.py")
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        deps = {k: Path(sys.modules[k].__file__).resolve() for k in names}
        module.require(module.ROOT == ROOT and all(p.is_relative_to(ROOT) for p in deps.values()) and
                       deps["run"] == ROOT / "Tests/ProbeVisibilityValidation/Northline/run.py" and
                       deps["build"] == ROOT / "Tests/ProbeVisibilityValidation/RoomCamera/build.py",
                       "Wrong observer imports")
        return module, list(deps.values())
    finally:
        sys.path[:] = paths
        for name in names:
            sys.modules.pop(name, None)
        sys.modules.update(saved)


lab, dependencies = load_inventory()
RENDER = ROOT / lab.RENDER
SOURCES = [Path(__file__).resolve(), *dependencies, LAB / "inventory.py", LAB / "Inventory.h",
           HERE / "SceneCounts.inl", lab.TRANSPORT, lab.SHADER,
           ROOT / "Samples/RenderVerseSamples/CookedMain.cpp",
           *[RENDER / path for path in ("Private/RayTracing/RayTracingScene.cpp",
                                       "Private/RayTracing/RayTracingSceneManager.cpp",
                                       "Include/Render/RayTracing/RayTracingScene.h",
                                       "Include/Render/RayTracing/RayTracingSceneManager.h",
                                       "Include/Render/Renderer/RenderScene.h")]]


def transform(path, source):
    overlay = lab.transform(path, source)
    if path != ROOT / lab.COMPOSITION:
        overlay = lab.replace(overlay, "if (frameQualificationAccepted && tracker &&",
                              "if (presentAccepted && frameQualificationAccepted && tracker &&")
    else:
        lab.require(all(source.count(s) == 1 for s in (
            "options.includeTransparent = diffuseGIEnabled;", "giCandidates.push_back(i);",
            "diffuseGIEnabled ? std::span<const uint32>(giCandidates) : candidates,")),
            "GI candidate policy changed")
        transport = "".join(lab.TRANSPORT.read_text(encoding="utf-8-sig").split())
        lab.require(transport.count("if(material.sourceMaterialValid!=1||(material.sourceTextureFlags&~31u)!=0||"
                                    "material.shadingModel==1||material.shadingModel>3)") == 1,
                    "DiffuseGI material policy changed")
    # Extend only the generated copies. Both translation units see the same class.
    header = (LAB / "Inventory.h").read_text(encoding="utf-8-sig")
    header = lab.replace(header, "#pragma once", "")
    anchor = "            for (const auto& skip : plan.skips)"
    header = lab.replace(header, anchor, '#include "SceneCounts.inl"\n' + anchor)
    return lab.replace(overlay, '#include "Inventory.h"', header)


def build(tag):
    lab.limits()
    lab.require(__debug__ and HOME.resolve() == HOME, "Run with assertions and a local build/Reference")
    HOME.mkdir(exist_ok=True)
    lab.build_host(tag, base=HOME, image_stem=Path(IMAGE).stem, schema=SCHEMA,
                   unit_suffix="inventory", replacements=lab.UNITS_RT, source_transform=transform,
                   include_dir=HERE, source_files=SOURCES)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    build(**vars(parser.parse_args()))
