"""Exercise the follow-up CTest include used for discovered GoogleTest cases."""
import argparse
import json
from pathlib import Path
import subprocess
import tempfile


PROJECT = r'''
cmake_minimum_required(VERSION 3.25)
project(MetadataProbe LANGUAGES NONE)
include("${RVX_MODULE}")
enable_testing()
foreach(fixture Alpha Beta)
    add_test(NAME setup_${fixture} COMMAND "${CMAKE_COMMAND}" -E true)
    set_tests_properties(setup_${fixture} PROPERTIES FIXTURES_SETUP "${fixture}")
endforeach()
# Reproduce PRE_TEST discovery's include order without a compiler or GTest binary.
file(WRITE "${CMAKE_BINARY_DIR}/discovery.cmake"
    "add_test(consumer \"${CMAKE_COMMAND}\" -E true)\n"
    "set(probe_TESTS consumer)\n")
set_property(DIRECTORY APPEND PROPERTY TEST_INCLUDE_FILES "${CMAKE_BINARY_DIR}/discovery.cmake")
_rvx_validation_attach_gtest_metadata(probe
    FIXTURES_REQUIRED Alpha Beta
    ENVIRONMENT "RVX_ONE=path with spaces" "RVX_TWO=contains]==]and ends]==="
    RESOURCE_LOCK rvx_gpu)
'''


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--cmake", default="cmake")
    parser.add_argument("--ctest", default="ctest")
    parser.add_argument("--generator")
    args = parser.parse_args()
    module = Path(__file__).resolve().parents[1] / "cmake/RVXValidation.cmake"
    with tempfile.TemporaryDirectory(prefix="rvx metadata ") as temp:
        root = Path(temp)
        build = root / "out"
        (root / "CMakeLists.txt").write_text(PROJECT, encoding="utf-8")
        configure = [args.cmake, "-S", str(root), "-B", str(build), "-DRVX_MODULE=" + module.as_posix()]
        if args.generator:
            configure.extend(["-G", args.generator])
        subprocess.run(configure, check=True)
        result = subprocess.run(
            [args.ctest, "--test-dir", str(build), "-C", "Debug",
             "--show-only=json-v1", "-R", "^consumer$"],
            stdout=subprocess.PIPE, check=True,
        )
        tests = {test["name"]: test for test in json.loads(result.stdout)["tests"]}
        expected = {"setup_Alpha", "setup_Beta", "consumer"}
        if set(tests) != expected:
            raise AssertionError(f"Expected both setup tests. CTest selected {list(tests)}")
        props = {item["name"]: item["value"] for item in tests["consumer"]["properties"]}
        for name, values in {
            "FIXTURES_REQUIRED": ["Alpha", "Beta"],
            "DEPENDS": ["setup_Alpha", "setup_Beta"],
            "ENVIRONMENT": ["RVX_ONE=path with spaces", "RVX_TWO=contains]==]and ends]==="],
            "RESOURCE_LOCK": ["rvx_gpu"],
        }.items():
            if sorted(props.get(name, [])) != sorted(values):
                raise AssertionError(f"Incorrect {name} property {props.get(name)!r}")
    print("GoogleTest metadata preserves separate CTest fixtures and literal values.")


if __name__ == "__main__":
    main()
