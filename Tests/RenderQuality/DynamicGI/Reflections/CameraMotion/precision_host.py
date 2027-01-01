"""Private single-layer camera-motion precision control with the age readback intact."""
import argparse
from pathlib import Path

import age_host
from age_host import HERE, HOME, ROOT, SHARED, UNITS, build_host, once

SCHEMA = "RVX.RoomProjection.Host.v1"
SWITCH = "RVX_ROOM_TAA_PRECISION"
STAMP = r"(?m)^RVX_ROOM_PROJECTION (\{[^\r\n]+\})\r?$"

# Validate even the stationary arm, which never enters the moving-camera branch.
POLICY = r'''#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <limits>
#include <locale>
#include <sstream>

namespace
{
    const bool s_roomWideProjection = []()
    {
        char policy[16]{};
        size_t length = 0;
        if (getenv_s(&length, policy, sizeof(policy), "RVX_ROOM_TAA_PRECISION") != 0 ||
            !length || (std::strcmp(policy, "ordinary") != 0 && std::strcmp(policy, "wide") != 0))
        {
            std::fputs("Expected RVX_ROOM_TAA_PRECISION=ordinary or wide\n", stderr);
            std::exit(2);
        }
        return std::strcmp(policy, "wide") == 0;
    }();
}
'''

ORIGINAL = """    const Mat4 currentToPreviousClip =
        committed.jitteredViewProjection * inverseCurrentJitteredViewProjection;"""
PRODUCT = """    const Mat4 currentToPreviousClip =
        Mat4(glm::dmat4(committed.jitteredViewProjection) * glm::inverse(current));"""

REPLACEMENT = r'''    const Mat4 ordinary =
        committed.jitteredViewProjection * inverseCurrentJitteredViewProjection;
    // Preserve the original invalid-matrix rejection even in the wide arm.
    if (!IsFiniteMatrix(ordinary) || !IsFiniteMatrix(candidate.jitteredViewProjection))
        return {};
    const Mat4 wide = Mat4(glm::dmat4(committed.jitteredViewProjection) *
                          glm::inverse(glm::dmat4(candidate.jitteredViewProjection)));
    const Mat4 currentToPreviousClip = s_roomWideProjection ? wide : ordinary;
    if (RoomAge::active.load() && IsFiniteMatrix(currentToPreviousClip))
    {
        if (!IsFiniteMatrix(wide))
            return {};
        std::ostringstream line;
        line.imbue(std::locale::classic());
        line << std::setprecision(std::numeric_limits<float>::max_digits10)
             << "RVX_ROOM_PROJECTION {\"policy\":\"" << (s_roomWideProjection ? "wide" : "ordinary")
             << "\",\"frame\":" << candidate.identity.previousFrame.frameSequence;
        const auto emitMatrix = [&](const char* name, const Mat4& matrix)
        {
            line << ",\"" << name << "\":[";
            for (int column = 0; column < 4; ++column)
                for (int row = 0; row < 4; ++row)
                    line << (column || row ? "," : "") << matrix[column][row];
            line << ']';
        };
        emitMatrix("previous", committed.jitteredViewProjection);
        emitMatrix("current", candidate.jitteredViewProjection);
        emitMatrix("inverse", inverseCurrentJitteredViewProjection);
        emitMatrix("ordinary", ordinary);
        emitMatrix("wide", wide);
        emitMatrix("used", currentToPreviousClip);
        line << ",\"previousDepthProjection\":[";
        for (int i = 0; i < 4; ++i)
        {
            if (!std::isfinite(committed.depthProjection[i]))
                return {};
            line << (i ? "," : "") << committed.depthProjection[i];
        }
        line << "]}\n";
        if (!line || std::fputs(line.str().c_str(), stdout) < 0 || std::fflush(stdout) != 0)
            return {};
    }'''


def transform(path, text):
    generated = age_host.transform(path, text)
    if path != ROOT/UNITS[1][0]:
        return generated
    return POLICY + once(generated, PRODUCT if PRODUCT in generated else ORIGINAL, REPLACEMENT)


def main(tag):
    build_host(tag, base=HOME, image_stem="RoomProjection", schema=SCHEMA, unit_suffix="projection",
               replacements=UNITS, source_transform=transform, include_dir=HERE,
               source_files=[Path(__file__).resolve(), HERE/"age_host.py", HERE/"AgeCapture.h", HERE/"host.py",
                             SHARED/"build.py", ROOT/"Samples/Common/Private/SampleShowcase.cpp",
                             ROOT/"Samples/Common/Include/Samples/SampleShowcase.h",
                             ROOT/"Source/Runtime/World/Private/ECS/WorldEcsCameraService.cpp",
                             ROOT/"Source/Runtime/Render/Private/Renderer/ViewData.cpp"],
               extra_includes={rel:[ROOT/directory/"Private"] for rel,directory,*_ in UNITS})


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    main(**vars(parser.parse_args()))
