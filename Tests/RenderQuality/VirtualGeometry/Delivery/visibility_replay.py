"""Replay V2 leaf rejection against the clip matrix and its raster factors.

Check command/index order and the complete archive separately with command_replay.
This comparison cannot establish GPU constant bytes, presentation or pixel coverage.
"""
from hashlib import sha256
import math
from pathlib import Path
import re
import struct

HEADER = struct.Struct("<8s8I2Q32s32s8s")
PAGE = struct.Struct("<8IQ2I32s")
LEAF = struct.Struct("<5I6f")
IDS = ("frameSequence", "requestId", "objectId", "meshAssetId", "materialAssetId",
       "meshContentRevision", "streamGeneration")
COUNTS = ("meshIndex", "materialId", "firstPage", "pageCount", "leafCount", "sourceTriangles",
          "vertexCount", "submittedCommands", "visibleLeaves", "nonEmptyCommands", "visibleTriangles")
DIGESTS = ("modelDigest", "meshDigest", "directoryDigest", "visibilityDigest", "commandDigest", "indexDigest")
MAX_DIRECTORY = 64 << 20
F32_MAX = float.fromhex("0x1.fffffep127")


def require(condition, reason):
    if not condition:
        raise ValueError(reason)


def uint32(x):
    return type(x) is int and 0 <= x < 2**32


def validate(e, bits):
    require(type(e) is dict and set(e) == {*IDS, *COUNTS, *DIGESTS, "visibleLeafWords"},
            "Unexpected evidence fields")
    for name in IDS:
        require(type(e[name]) is int and 0 < e[name] < 2**64, "Invalid identity " + name)
    for name in COUNTS:
        require(uint32(e[name]), "Invalid count " + name)
    for name in DIGESTS:
        require(type(e[name]) is str and re.fullmatch("[0-9a-f]{64}", e[name]) and
                e[name] != "0"*64, "Invalid digest " + name)
    require(e["meshIndex"] != 0xffffffff and e["materialId"] != 0xffffffff, "Invalid mesh/material")
    n, words = e["leafCount"], e["visibleLeafWords"]
    require(0 < n <= MAX_DIRECTORY // LEAF.size and type(words) is list and
            len(words) == (n + 31)//32 and all(map(uint32, words)), "Invalid bitset")
    require(n % 32 == 0 or words[-1] >> (n % 32) == 0, "Nonzero visibility padding")
    return matrix_rows(bits)


def matrix_rows(bits):
    require(type(bits) is list and len(bits) == 16 and all(map(uint32, bits)), "Expected 16 uint32 words")
    matrix = struct.unpack("<16f", struct.pack("<16I", *bits))
    require(all(map(math.isfinite, matrix)), "Non-finite clip matrix")
    return tuple(matrix[i:i+4] for i in range(0, 16, 4))


def read_directory(path):
    """Read only the bounded directory. No page payloads are interpreted here."""
    try:
        path = Path(path).absolute()
        require(path.resolve(strict=True) == path and path.is_file(), "Redirected or missing archive")
        length = path.stat().st_size
        require(HEADER.size <= length <= 1 << 30, "Invalid archive size")
        with path.open("rb") as stream:
            raw = stream.read(HEADER.size)
            require(len(raw) == HEADER.size, "Short header")
            header = HEADER.unpack(raw)
            limit, pages, leaves, faces, meshes, start, total = header[4:11]
            require(header[:4] == (b"RVXVGPG2", 2, 128, 65536) and limit in (64, 128)
                    and not any(header[-1]), "Invalid V2 header")
            require(0 < meshes <= pages <= leaves <= faces <= min(leaves*limit, pages*4096)
                    and start == HEADER.size + pages*PAGE.size + leaves*LEAF.size
                    and start <= MAX_DIRECTORY and length == total == start + faces*16, "Invalid directory sizes")
            raw += stream.read(start - HEADER.size)
            require(len(raw) == start, "Short directory")
        return header, raw
    except (OSError, TypeError, RuntimeError, OverflowError) as exc:
        raise ValueError("Cannot read V2 archive") from exc


def selected_leaves(e, header, raw, failures):
    limit, pages, leaves, faces, meshes = header[4:9]
    if header[11].hex() != e["meshDigest"]:
        failures.append("meshDigest")
    expected = sha256(raw[:88] + bytes(32) + raw[120:]).digest()
    if header[12] != expected or expected.hex() != e["directoryDigest"]:
        failures.append("directoryDigest")

    # Follow the complete directory in archive order. Do not let reported
    # firstPage/count select a convenient subset of a larger source mesh.
    table = HEADER.size + pages * PAGE.size
    cursor = ordinal = remaining = selected_count = 0
    previous = None
    first_page = None
    selected = None
    section = None
    for i in range(pages):
        p = PAGE.unpack_from(raw, HEADER.size + i*PAGE.size)
        mesh, submesh, material, first, groups, vertices, base, size, offset, byte_count, count, _ = p
        require(mesh < meshes and vertices and 0 < size <= faces - base, "Invalid section")
        if previous is None or mesh != previous[0]:
            require(not remaining and mesh == (previous[0]+1 if previous else 0)
                    and submesh == base == 0, "Broken mesh order")
        else:
            require(vertices == previous[5], "Changed vertex count")
            if remaining:
                require((mesh, submesh, material, base, size) == section, "Broken section continuation")
            else:
                require(submesh == previous[1]+1 and base == previous[6]+previous[7], "Broken section order")
        if not remaining:
            remaining = size
            section = mesh, submesh, material, base, size
        require(first == cursor and 0 < groups <= leaves-cursor and
                0 < count <= min(remaining, 4096, faces-ordinal) and byte_count == count*16
                and offset == len(raw) + ordinal*16, "Broken page interval")
        if mesh == e["meshIndex"]:
            if first_page is None:
                first_page = i
                selected = (first, vertices, material, size)
            require(not submesh, "V6 expects a single selected section")
            selected_count += groups
        end = ordinal + count
        for j in range(first, first+groups):
            leaf = LEAF.unpack_from(raw, table + j*LEAF.size)
            require(leaf[:4] == (mesh, submesh, material, ordinal) and 0 < leaf[4] <= min(end-ordinal, limit),
                    "Broken V2 leaf interval")
            require(all(map(math.isfinite, leaf[5:])) and all(leaf[k] <= leaf[k+3] for k in (5, 6, 7)),
                    "Invalid leaf bounds")
            ordinal += leaf[4]
        require(ordinal == end, "Incomplete leaf coverage")
        cursor += groups
        remaining -= count
        previous = p
        if mesh == e["meshIndex"]:
            page_count = i - first_page + 1
    require((cursor, ordinal, remaining, previous[0]+1) == (leaves, faces, 0, meshes),
            "Incomplete V2 directory")
    if selected is None:
        failures.append("meshIndex")
        return ()
    first, vertices, material, size = selected
    for key, actual in (("vertexCount", vertices), ("materialId", material), ("sourceTriangles", size),
                        ("firstPage", first_page), ("pageCount", page_count), ("leafCount", selected_count)):
        if actual != e[key]:
            failures.append(key)
    if selected_count != e["leafCount"]:
        return ()
    return LEAF.iter_unpack(memoryview(raw)[table + first*LEAF.size:table + (first+selected_count)*LEAF.size])


def f32(value):
    return struct.unpack("<f", struct.pack("<f", value))[0] if value <= F32_MAX else math.inf


def factor_bounds(rows, world_bits, view_bits):
    require((world_bits is None) == (view_bits is None), "Both raster factors are required")
    if world_bits is None:
        return tuple(tuple(map(abs, row)) for row in rows), None
    world, view = matrix_rows(world_bits), matrix_rows(view_bits)
    cols = tuple(zip(*world))
    magnitudes = []
    for row, projection in zip(rows, view):
        bound = []
        for actual, column in zip(row, cols):
            products = [a*b for a, b in zip(projection, column)]
            magnitude = math.fsum(map(abs, products))
            require(abs(actual - math.fsum(products)) <= 1.e-6 + 2.0**-20 * magnitude,
                    "Clip matrix does not match the raster factors")
            bound.append(max(abs(actual), f32(magnitude)))
        magnitudes.append(tuple(bound))
    guard = tuple(max(*(abs(v) for v in column), *(row[i] for row in magnitudes))
                  for i, column in enumerate(cols))
    return tuple(magnitudes), guard


def planes(rows, magnitudes):
    x, y, z, w = rows
    mx, my, mz, mw = magnitudes
    yield z, mz
    for axis, magnitude, sign in ((z, mz, -1), (x, mx, 1), (x, mx, -1), (y, my, 1), (y, my, -1)):
        yield (tuple(a + sign*b for a, b in zip(w, axis)),
               tuple(a + b for a, b in zip(mw, magnitude)))


def classify(plane, magnitude, lo, hi, depth):
    # Widen the uploaded floats. Independently project each interval, without
    # dividing by w. Use both original row magnitudes before cancellation.
    low = math.fsum(min(a*b, a*c) for a, b, c in zip(plane, lo, hi))
    high = math.fsum(max(a*b, a*c) for a, b, c in zip(plane, lo, hi))
    scale = math.fsum(a*max(abs(b), abs(c)) for a, b, c in zip(magnitude, lo, hi))
    if max(*magnitude, scale) > F32_MAX:
        return 0, True
    tolerance = 1.0e-5 + 2.0**-18 * scale
    # Record comparisons close enough to change with binary32 row formation,
    # dot-product contraction or summation order. This guard never excuses a
    # visibility mismatch. Side planes only test the high support point.
    guard = 8.0 * 2.0**-23 * (scale + tolerance)
    uncertain = abs(high+tolerance) <= guard or (depth and abs(low-tolerance) <= guard)
    return (-1 if high < -tolerance else 1 if low > tolerance else 0), uncertain


def oracle(clip, guard, leaf):
    lo, hi = leaf[5:8] + (1.0,), leaf[8:11] + (1.0,)
    if guard is not None:
        scale = math.fsum(a * max(abs(b), abs(c)) for a, b, c in zip(guard, lo, hi))
        if not math.isfinite(scale) or scale > f32(1.e36):
            return True, True, False
    depth = [classify(*p, lo, hi, True) for p in clip[:2]]
    uncertain = any(flag for _, flag in depth)
    # A crossing of either z endpoint wins even over side-plane rejection.
    # The same pair applies to conventional and reversed device depth.
    if any(test == 0 for test, _ in depth):
        return True, uncertain, True
    if any(test < 0 for test, _ in depth):
        return False, uncertain, False
    sides = [classify(*p, lo, hi, False) for p in clip[2:]]
    return all(test >= 0 for test, _ in sides), any(flag for _, flag in sides), False


def verify_visibility(evidence: dict, local_to_clip_bits: list[int], pages: Path, *,
                      world_bits=None, view_projection_bits=None) -> dict:
    """Return strict visibility comparisons, with mesh-local zero-based IDs.

    A malformed encoding raises ValueError. Wrong identities, summaries and
    individual leaf decisions remain observable as a failed comparison.
    """
    e = evidence
    rows = validate(e, local_to_clip_bits)
    magnitudes, guard = factor_bounds(rows, world_bits, view_projection_bits)
    clip = tuple(planes(rows, magnitudes))
    words = e["visibleLeafWords"]
    observed = sum(w.bit_count() for w in words)
    failures, missing, extra, uncertain, crossing = [], [], [], [], []
    if observed != e["visibleLeaves"]:
        failures.append("visibleLeaves")
    flags = bytearray(4*e["leafCount"])
    for i in range(e["leafCount"]):
        flags[4*i] = (words[i//32] >> (i % 32)) & 1
    if sha256(flags).hexdigest() != e["visibilityDigest"]:
        failures.append("visibilityDigest")

    header, raw = read_directory(pages)
    expected = tested = triangles = 0
    for i, leaf in enumerate(selected_leaves(e, header, raw, failures)):
        keep, sensitive, boundary = oracle(clip, guard, leaf)
        seen = flags[4*i] != 0
        if keep and not seen:
            missing.append(i)
        if seen and not keep:
            extra.append(i)
        if sensitive:
            uncertain.append(i)
        if boundary:
            crossing.append(i)
        tested += 1
        expected += keep
        triangles += leaf[4] if seen else 0
    if tested and triangles != e["visibleTriangles"]:
        failures.append("visibleTriangles")
    if e["submittedCommands"] != (e["sourceTriangles"] + 255)//256:
        failures.append("submittedCommands")
    if not ((triangles + 255)//256 <= e["nonEmptyCommands"] <= min(triangles, e["submittedCommands"])):
        failures.append("nonEmptyCommands")
    if missing or extra:
        failures.append("visibility")
    return dict(passed=not failures and tested == e["leafCount"], testedLeaves=tested,
                visibleLeaves=observed, expectedVisibleLeaves=expected,
                distinguishesAllVisible=tested > expected, missingLeaves=missing, extraLeaves=extra,
                uncertainLeaves=uncertain, depthBoundaryLeaves=crossing, failures=failures)
