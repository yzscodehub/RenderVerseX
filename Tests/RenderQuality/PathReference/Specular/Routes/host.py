"""Capture SSR route inputs and exact uploaded constant bytes at the final screenshot."""
import argparse
import importlib.util
import json
from pathlib import Path
import struct
import sys

import numpy as np

HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location("specular_routes_parent", HERE.parent / "host.py")
parent = importlib.util.module_from_spec(spec)
previous = sys.path.copy()
saved = sys.modules.pop("events", None)
try:
    sys.path.insert(0, str(HERE.parent))
    spec.loader.exec_module(parent)
finally:
    sys.path[:] = previous
    sys.modules.pop("events", None)
    if saved is not None:
        sys.modules["events"] = saved

ROOT, HOME, EXE = parent.ROOT, parent.HOME, parent.EXE
SCHEMA = "RVX.Specular.RoutesHost.v1"
PASS = "SSRRouteReadback"
RENDER, RUNTIME, once = parent.RENDER, parent.RUNTIME, parent.once
SSR = (RENDER+"/Private/PostProcess/SSR.cpp", RENDER, "RVX_RenderPostProcess", "?AddToGraph@SSR@RVX@@")
DEFERRED = (RENDER+"/Private/Features/DeferredRecipeFeatureAdapter.cpp", RENDER, "RVX_RenderComposition",
            "?AddPasses@DeferredLightingFeatureAdapter@RVX@@")
COAT = (RENDER+"/Private/Features/CoatReflections.cpp", RENDER, "RVX_RenderComposition",
        "?Record@CoatReflections@RVX@@")
UNITS = (*parent.UNITS, SSR, DEFERRED, COAT)
SOURCES = list(dict.fromkeys([*parent.SOURCES, Path(__file__).resolve(), HERE / "StageCapture.h",
           ROOT / SSR[0], ROOT / DEFERRED[0], ROOT / COAT[0], ROOT / RENDER / "Include/Render/PostProcess/SSR.h"]))
HEADER = struct.Struct("<3Q")
LAYOUT = [("depth","<f4",(1440,2560)), ("guide","<f2",(1440,2560,4)),
          *((f"hiz{i}","<f4",(1440 >> i,2560 >> i)) for i in range(6)),
          ("raw","<f2",(720,1280,4)), ("confidence","u1",(720,1280)),
          ("route","u1",(1440,2560)), ("constants","u1",(14,1968))]
SIZE = HEADER.size + sum(int(np.prod(shape))*np.dtype(fmt).itemsize for _,fmt,shape in LAYOUT)


def read(folder, frame, *, weights_only=False):
    folder = Path(folder)
    path = folder / "routes.bin"
    layout = LAYOUT[-3:] if weights_only else LAYOUT
    size = HEADER.size + sum(int(np.prod(shape))*np.dtype(fmt).itemsize for _,fmt,shape in layout)
    if path.stat().st_size != size:
        raise ValueError("Wrong route readback size")
    raw = path.read_bytes()
    header = HEADER.unpack_from(raw)
    with (folder / "retrace.bin").open("rb") as other:
        pair = HEADER.unpack(other.read(HEADER.size))
    log = (folder / "host.log").read_text("utf8", errors="replace").splitlines()
    markers = [line for line in log if "RVX_ROUTES " in line]
    doc = json.loads((folder / "sample.json").read_bytes())
    receipt = doc["visualContractReceipt"]
    execution = receipt["renderExecutionReceipt"]
    passes = [p for f in execution["features"] for p in f["graphPassNames"]]
    if not (header == pair and min(header)>0 and header[0] == frame == doc["presentedFrameSequence"] ==
            receipt["captureCarryingFrameSequence"] == execution["frameIdentity"]["frameSequence"] and
            doc["pass"] and receipt["satisfied"] and execution["presented"] and execution["executionSucceeded"] and
            markers == ["RVX_ROUTES "+" ".join(map(str,header))] and
            passes.count(PASS) == passes.count("CoatReadback") == 1 and
            passes.index(PASS) == passes.index("CoatReadback")+1):
        raise ValueError("Unbound SSR stage capture")
    offset, result = HEADER.size, {}
    for key,fmt,shape in layout:
        array = np.frombuffer(raw, fmt, count=int(np.prod(shape)), offset=offset).reshape(shape)
        offset += array.nbytes
        result[key] = array
    if offset != len(raw):
        raise ValueError("Unexpected route payload")
    return result


def ssr(text):
    for desc in ("hiZDesc","rawReflectionDesc","confidenceDesc"):
        block = text.split("RHITextureDesc "+desc+" = RHITextureDesc::Texture2D(")
        if len(block) != 2:
            raise ValueError("Unexpected SSR description: "+desc)
        start = block[1].split(");",1)[0]
        anchor = "RHITextureDesc "+desc+" = RHITextureDesc::Texture2D("+start+");"
        text = once(text, anchor, once(anchor, "RHITextureUsage::ShaderResource);",
                                       "RHITextureUsage::ShaderResource | RHITextureUsage::CopySrc);"))
    anchor = "        SSRGPUConstants constants{};"
    text = once(text, anchor, anchor+"\n        uint32 routeSlot = 0;")
    anchor = "                data.constants = constants;"
    text = once(text, anchor, anchor+"""
                data.routeSlot = stage == SSRStage::HiZBase ? 0u :
                    stage == SSRStage::HiZReduce ? sourceMip + 1u :
                    stage == SSRStage::Trace ? 12u : 13u;""")
    anchor = "                const RGConstantRange constants = context.UploadConstants("
    return '#include "StageCapture.h"\n' + once(text, anchor, """                if (!RouteStudy::RecordUpload(data.sceneColor, data.routeSlot, data.constants))
                {
                    data.executionState->failed = true;
                    context.MarkExecutionFailed("Unmatched SSR stage constants");
                    return;
                }
""" + anchor)


def transform(path, text):
    if "RouteStudy::" in text:
        raise ValueError("Repeated SSR route capture hook")
    if path == ROOT / SSR[0]:
        return ssr(text)
    if path == ROOT / DEFERRED[0]:
        anchor = "    inputs.reflectionGuide = builder.CreateTexture(reflectionGuideDesc);"
        return once(text, anchor, """    auto copiedGuide = reflectionGuideDesc;
    copiedGuide.usage = copiedGuide.usage | RHITextureUsage::CopySrc;
    inputs.reflectionGuide = builder.CreateTexture(copiedGuide);""")
    if path == ROOT / COAT[0]:
        anchor = '            return fail("Coat measurement registration failed");'
        text = once(text, anchor, anchor + """
        if (!RouteStudy::Record(builder,*device,context,ssr,lighting.reflectionGuide))
            return fail("SSR route capture registration failed");""")
        anchor = "        m_filter.Commit(identity);"
        text = once(text, anchor, anchor + """
        if (auto routes = RouteStudy::pending.exchange(nullptr))
            routes->Present(identity);""")
        anchor = "        m_filter.Abandon();"
        text = once(text, anchor, """        if (m_attempted)
            if (auto routes = RouteStudy::pending.exchange(nullptr))
                routes->Cancel();
""" + anchor)
        return '#define RVX_ROUTE_READBACK_OWNER 1\n#include "StageCapture.h"\n' + text
    if path not in {ROOT / u[0] for u in parent.UNITS}:
        raise ValueError("Unexpected route unit")
    return parent.transform(path, text)


def main(tag):
    includes = {unit[0]: [RUNTIME] for unit in (SSR,DEFERRED,COAT)}
    includes[parent.COMPOSITION[0]] = [RUNTIME,parent.parent.PROOF]
    includes[parent.events.RUNNER] = [ROOT / "Samples/Common/Private"]
    includes[parent.events.SAMPLE] = [ROOT / "Samples/RenderVerseSamples"]
    parent.build_host(tag, base=HOME, image_stem=Path(EXE).stem, schema=SCHEMA, unit_suffix="routes",
                      replacements=UNITS, source_transform=transform, include_dir=HERE,
                      source_files=SOURCES, extra_includes={p:[HERE.parent,*paths] for p,paths in includes.items()})


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("tag")
    main(**vars(cli.parse_args()))
