"""Use a mismatched plan or transform and require validated original geometry in the full scene."""
import argparse
import re
import struct

import capture
from capture import HOME, digest, read, require, verify_pins, write


def check_control(folder, manifest, executable, shader_root, plan):
    require(manifest["passed"] and manifest["view"] == "forest" and manifest["selectedFrames"] == 3 and
            manifest["hostSha256"] == digest(executable) and manifest["planSha256"] == plan["planSha256"],
            "A matching positive optical control must run first")
    files = manifest["arms"]["source"]["files"]
    verify_pins({folder/"source"/name:value for name, value in files.items()})
    diagnostic = {}
    capture.audit_arm(folder/"source", "forest", "source", shader_root, plan, diagnostic)
    return diagnostic


def main(tag, host, control):
    require(HOME.resolve() == HOME and all(re.fullmatch(capture.gorge.NAME_PATTERN, t)
                                          for t in (tag, host, control)), "Expected local tags")
    folder = HOME/tag
    baseline = HOME/control
    master = read(baseline/"result.json")
    exe, plan_file, original, shaders, pins, commit = capture.preflight("forest", host, "cluster-plan-forest")
    source = check_control(baseline, master, exe, shaders, original)
    folder.mkdir()
    rows = {}
    for case in ("transform", "projection"):
        if case == "transform":
            # Change only the declared world translation in the plan. The
            # verification data, original scene and selected IB stay intact.
            payload = bytearray(plan_file.read_bytes())
            require(struct.unpack_from("<I", payload, 76)[0] == 66, "Unexpected first target")
            offset = 76+8+12
            value, = struct.unpack_from("<f", payload, offset)
            struct.pack_into("<f", payload, offset, value+1.)
            path = folder/"other-transform.bin"
            path.write_bytes(payload)
            plan = dict(original, planSha256=digest(path))
            bound = {**pins, path:digest(path)}
            required_node = 66
        else:
            other, path, plan, root, bound, rev = capture.preflight("hero", host, "cluster-plan-hero")
            require(other == exe and root == shaders and rev == commit, "Control host or assets drifted")
            required_node = 76
        run = folder/case
        capture.run_arm(run, "forest", "replay", exe, path, plan, shaders, bound, commit)
        verify_pins(bound)
        actual = {}
        capture.audit_arm(run, "forest", "replay", shaders, plan, actual)
        comparisons, findings = capture.compare(baseline/"source", run, source, actual)
        require(len(comparisons) == 3 and len(findings) == 3 and
                all(f.endswith("did not exercise all planned, visible shortened ranges") for f in findings),
                f"Unexpected optical failure: {findings}")
        for row in comparisons:
            require(row["fallback"].get(required_node) == case+"-fallback" and
                    set(row["fallback"].values()) == {case+"-fallback"} and
                    not set(row["selectedNodes"]).intersection(row["fallback"]),
                    f"Stale visibility proof accepted for {case}")
        rows[case] = dict(comparisons=comparisons, files=actual["files"], plan=plan["planSha256"])
    verify_pins(pins)
    write(folder/"result.json", dict(schema="RVX.Gorge.Guard.v1", cases=rows, original=digest(baseline/"result.json"),
                                    executable=digest(exe), passed=True))
    print("Transform and camera mismatch restored the full index range with exact attachments.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--host", required=True)
    parser.add_argument("--control", required=True)
    main(**vars(parser.parse_args()))
