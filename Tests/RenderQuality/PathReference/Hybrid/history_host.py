"""Compose the isolated hybrid replay and optional GI history readback.

RVX_ROOM_AGE_REPORT selects a fresh absolute age.json. The companion age.bin
holds RG16F pairs (committed history alpha, resolve output alpha). Interpretation
of the second component depends on the independently pinned resolve shader.
"""
import argparse
import importlib.util
from pathlib import Path
import sys


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


HERE = Path(__file__).resolve().parent
host = load("hybrid_replay_host", HERE / "host.py")
ROOT, HOME, EXE = host.ROOT, host.HOME, host.EXE
MOTION = host.PROOF.parent.parent / "CameraMotion"

# age_host imports its neighbours by bare name. Isolate those bindings from
# the Hybrid host and from any launcher that imports both for source replay.
previous = sys.path.copy()
saved = {name: sys.modules.get(name) for name in ("build", "host")}
try:
    sys.modules["build"] = host.stage.base  # exposes the same shared build_host
    sys.modules["host"] = load("age_camera_host", MOTION / "host.py")
    age = load("age_capture_host", MOTION / "age_host.py")
finally:
    sys.path[:] = previous
    for key, value in saved.items():
        if value is None:
            sys.modules.pop(key, None)
        else:
            sys.modules[key] = value

SCHEMA = "RVX.Room.HybridAgeHost.v1"
_, HISTORY, TAA, OWNER = age.UNITS
UNITS = (*host.UNITS, HISTORY, TAA)
SOURCES = [*host.SOURCES, Path(__file__).resolve(), MOTION / "host.py",
           MOTION / "age_host.py", MOTION / "AgeCapture.h"]


def transform(path, text):
    if path == ROOT / OWNER[0]:
        # The two observers share a frame owner. StageProof must verify its
        # completed readback first, then the history observer may publish.
        text = age.transform(path, host.transform(path, text))
        anchor = "                    auto path = RoomAge::Capture::OutputPath();"
        text = age.once(text, anchor, anchor + """
                    RoomAge::Check(path.empty() || (retrace.installed && retrace.request == captureRequest.requestId),
                                   "Room age requires the matching StageProof request");""")
        anchor = "                    result.message = exception.what();\n                    return result;\n" \
                 "                }\n            }\n            const auto frameBeginAcquireStart"
        text = age.once(text, anchor, "                    m_sceneRenderer->ReleaseUnsubmittedFrame();\n" + anchor)
        anchor = '                    result.message = "Room retrace needs the completed copy and its exact presented screenshot";'
        return age.once(text, anchor, anchor + "\n                    if (ageCapture) return result;")
    if path == ROOT / HISTORY[0]:
        text = age.transform(path, text)
        # The transient resolve target only needs copy capability for the
        # color capture itself. Non-capture frames keep the original usage.
        return age.once(text, "        desc.usage = desc.usage | RHITextureUsage::ShaderResource | RHITextureUsage::CopySrc;",
                        """        desc.usage = desc.usage | RHITextureUsage::ShaderResource;
        if (RoomAge::active.load())
            desc.usage = desc.usage | RHITextureUsage::CopySrc;""")
    if path == ROOT / TAA[0]:
        text = age.transform(path, text)
        # Persistent history is allocated during warmup, before the screenshot
        # request. Never rely on active alone to decide its creation flags.
        anchor = """    if (m_purpose == TemporalResolvePurpose::DiffuseGI)
        colorDesc.usage = colorDesc.usage | RHITextureUsage::CopySrc;"""
        return age.once(text, anchor, """    if (m_purpose == TemporalResolvePurpose::DiffuseGI)
    {
        size_t agePathLength = 0;
        if (_wgetenv_s(&agePathLength, nullptr, 0, L"RVX_ROOM_AGE_REPORT") != 0)
            return false;
        if (agePathLength > 1)
            colorDesc.usage = colorDesc.usage | RHITextureUsage::CopySrc;
    }""")
    return host.transform(path, text)


def main(tag):
    includes = {rel: [ROOT / directory / "Private"] for rel, directory, *_ in UNITS}
    for unit in (OWNER, HISTORY, TAA):
        includes[unit[0]].append(MOTION)
    host.stage.base.build_host(tag, base=HOME, image_stem=Path(EXE).stem, schema=SCHEMA,
                               unit_suffix="hybrid-age", replacements=UNITS, source_transform=transform,
                               include_dir=host.PROOF, source_files=SOURCES, extra_includes=includes)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    main(**vars(parser.parse_args()))
