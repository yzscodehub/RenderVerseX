"""Private one-program indoor specular control. The camera and cooked materials remain unchanged."""
import argparse
from pathlib import Path
import sys

HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(HERE.parent/"CameraMotion"), str(HERE.parents[1]/"Adaptive")]
import precision_host
from build_adaptive import ROOT, HOME, SAMPLE, RENDER, UNITS, SHARED, build_host, once

SCHEMA = "RVX.Room.LightHost.v1"
SELECTOR = precision_host.POLICY.replace("s_roomWideProjection", "s_roomLocalSpecular").replace(
    "RVX_ROOM_TAA_PRECISION", "RVX_ROOM_SPECULAR").replace("wide", "local").replace("ordinary", "global")


def transform(path, text):
    if path.stem == "DiffuseGIHistory":
        source = precision_host.REPLACEMENT.split("    if (RoomAge::active.load()")[0]
        anchor = precision_host.PRODUCT if precision_host.PRODUCT in text else precision_host.ORIGINAL
        return precision_host.POLICY + once(text, anchor, source)
    if path.stem != "AuthoredLivingRoomSample":
        raise ValueError("Unexpected test translation unit")
    enabled = "const bool indoorSpecular = m_roomGI &&"
    if enabled in text:
        return SELECTOR + once(text, enabled, "const bool indoorSpecular = s_roomLocalSpecular && m_roomGI &&")
    return SELECTOR + once(text, "style.localIrradiance && !m_roomGI &&",
        """((style.localIrradiance && !m_roomGI) ||
        (s_roomLocalSpecular && m_roomGI && (m_roomGISsr || context.options.roomGILayers) &&
         context.options.roomGIView == RenderDiffuseGIDiagnosticView::Beauty)) &&""")


def main(tag):
    units = (UNITS[0], UNITS[-1])
    build_host(tag, base=HOME, image_stem="RoomLight", schema=SCHEMA, unit_suffix="roomlight",
               replacements=units, source_transform=transform, include_dir=HERE,
               source_files=[Path(__file__).resolve(), SHARED/"build.py", Path(precision_host.__file__).resolve(),
                             HERE.parents[1]/"Adaptive/build_adaptive.py"],
               extra_includes={units[0][0]: [ROOT/RENDER/"Private"], units[1][0]: [ROOT/SAMPLE]})


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    main(**vars(parser.parse_args()))
