"""Identify Northline's RT materials from pinned cooked data and captured metadata."""

from collections import Counter, defaultdict
from dataclasses import dataclass
from hashlib import sha256
from pathlib import Path
import struct

import numpy as np

from run import PACKAGE


FRAMES = 120
INSTANCES = 160
WORDS = 72
_FRAME = np.dtype([("sequence", "<u8"), ("records", "<u4", (INSTANCES, WORDS))])
_MATERIAL_MAGIC = b"RVX_MATERIAL_ARTIFACT_V2"
_MODEL_MAGIC = b"RVX_MODEL_ARTIFACT_V3\n"
_ABI = "RVX_MATERIAL_ARTIFACT_WRITER_ABI_V2"
# SHA256 over (UTF-8 relative POSIX path, NUL, binary SHA256 of file) in sorted path order.
_MATERIAL_DIGEST = "373bebabbedaaf8206cd6104f30571196252ab854fc6b4ae0e9d6ab295c16cf1"
_MODEL_DIGEST = "ff5d6133352be538d5058eba9333cd9213d3b73c8845947b0554a87be111732b"
_KIND_NAMES = {1: "ordinary_opaque", 2: "opaque_clearcoat_1c0c",
               3: "alpha_blend", 4: "thin_transmission", 5: "other_unsupported"}
_CORE = 0x1f
_CORE_RT_SLOTS = (0, 2, 1, 4)  # BaseColor, MetallicRoughness, Normal, Emissive.
_INVALID_DESCRIPTOR = 0xffffffff

# Word offsets in RayTracingInstanceMaterialMetadata. Descriptor indices, packed
# RenderResourceHandles, shadow-caster state and the resident normal texture
# format are process-local and are excluded from the cooked fingerprint.
_ALPHA_TEST = 1
_TRANSPARENT = 2
_DOUBLE_SIDED = 4
_UNLIT = 1 << 7
_NON_SHADOW_FLAGS = 0xff
_FINGERPRINT_WORDS = [*range(16), *range(20, 71)]


@dataclass(frozen=True)
class _Material:
    record: np.ndarray
    digest: bytes


def _capture(directory: Path) -> tuple[bytes, np.ndarray]:
    raw = (directory / "layers.bin").read_bytes()
    expected_bytes = FRAMES * _FRAME.itemsize
    if len(raw) != expected_bytes:
        raise ValueError(f"layers.bin length {len(raw)} != {expected_bytes}")
    return raw, np.frombuffer(raw, dtype=_FRAME)


def read_table(directory: Path) -> np.ndarray:
    """View all raw little-endian uint32 records after validating the capture size."""
    return _capture(directory)[1]["records"]


def _manifest_digest(files: dict[str, bytes]) -> str:
    digest = sha256()
    for name, content_digest in sorted(files.items()):
        digest.update(name.encode("utf-8") + b"\0" + content_digest)
    return digest.hexdigest()


def _parse_material(raw: bytes, name: str) -> _Material:
    header = struct.Struct("<IQ32s")
    offset = len(_MATERIAL_MAGIC) + header.size
    if not raw.startswith(_MATERIAL_MAGIC) or len(raw) < offset:
        raise ValueError(f"Invalid cooked material envelope for {name}")
    schema, length, digest = header.unpack_from(raw, len(_MATERIAL_MAGIC))
    payload = raw[offset:]
    if schema != 2 or length != len(payload) or sha256(payload).digest() != digest:
        raise ValueError(f"Invalid cooked material payload for {name}")
    offset = 0

    def take(fmt):
        nonlocal offset
        fields = struct.unpack_from("<" + fmt, payload, offset)
        offset += struct.calcsize("<" + fmt)
        return fields

    def string():
        nonlocal offset
        length, = take("I")
        value = payload[offset:offset + length]
        offset += length
        return value.decode("utf-8")

    if string() != _ABI or not string():
        raise ValueError(f"Invalid cooked material ABI or identity for {name}")
    _, shading, blend, _, _, _, _, _ = take("6BIQ")
    string()  # Program family.
    take("QQ")  # Layout and permutation.
    factors = take("19f")
    authored_flags, alpha, cutoff, workflow, double_sided = take("IBfBB")
    take("7f")  # Toon constants.
    transmission, ior, thickness, red, green, blue, distance = take("7f")

    # Resource upload derives the effective flags from prepared texture slots.
    # Rebuild that representation before projecting it to the RT metadata.
    sampling = {}
    count, = take("I")
    for _ in range(count):
        slot, = take("B")
        path = string()
        _, _, _, _, uv, u, v, sx, sy, rotation, wrap_s, wrap_t, _, mag = take("32s4B5f4B")
        if slot in sampling or not path:
            raise ValueError(f"Invalid cooked texture slot for {name}")
        sampler = int(wrap_s >= 2) | (int(wrap_t >= 2) << 1) | (int(mag == 0) << 2)
        sampler |= (int(wrap_s == 1) << 3) | (int(wrap_t == 1) << 4)
        sampling[slot] = (u, v, sx, sy, rotation, uv, sampler)
    flags = sum(1 << slot for slot in sampling)
    if offset + 32 != len(payload) or flags != authored_flags:
        raise ValueError(f"Cooked material slots or payload size disagree for {name}")
    if alpha not in (0, 1, 2) or (alpha == 0) != (blend == 0) or (alpha == 1) != (blend == 1):
        raise ValueError(f"Cooked material blend and alpha policies disagree for {name}")

    row = np.zeros(WORDS, dtype="<u4")
    float_row = row.view("<f4")
    float_row[:4] = factors[:4]
    float_row[4:8] = factors[8:12]
    float_row[8:12] = factors[4], factors[5], cutoff, factors[6]
    row[12] = ((_ALPHA_TEST if alpha == 1 else 0) | (_TRANSPARENT if alpha == 2 else 0)
               | (_DOUBLE_SIDED if double_sided else 0) | (_UNLIT if workflow == 2 else 0))
    row[15:20] = workflow, *([_INVALID_DESCRIPTOR] * 4)
    for i, slot in enumerate(_CORE_RT_SLOTS):
        start = 20 + i * 8
        uv_info = sampling.get(slot, (0., 0., 1., 1., 0., 0, 0))
        float_row[start:start + 5] = uv_info[:5]
        row[start + 5:start + 7] = uv_info[5:]
        if slot in sampling:
            row[12] |= 1 << (3 + i)
    float_row[52:56] = *factors[13:16], factors[12]
    float_row[56:60] = *factors[16:19], transmission
    float_row[60:64] = ior, thickness, distance, 0.
    float_row[64:68] = red, green, blue, 0.
    row[68:71] = flags, 1, shading
    return _Material(row, sha256(raw).digest())


def _cooked_materials(root: Path) -> tuple[dict[str, _Material], Counter]:
    files = {file.relative_to(root).as_posix(): file.read_bytes()
             for file in root.rglob("*.rvmat")}
    digests = {name: sha256(raw).digest() for name, raw in files.items()}
    if len(files) != 58 or _manifest_digest(digests) != _MATERIAL_DIGEST:
        raise ValueError("Pinned Northline cooked material inventory changed")
    materials = {name: _parse_material(raw, name) for name, raw in files.items()}

    models = {}
    for path in root.glob("*/*.rva"):
        with path.open("rb") as file:
            if file.read(len(_MODEL_MAGIC)) != _MODEL_MAGIC:
                continue
            models[path.relative_to(root).as_posix()] = _MODEL_MAGIC + file.read()
    if (len(models) != 9 or
            _manifest_digest({name: sha256(raw).digest() for name, raw in models.items()}) != _MODEL_DIGEST):
        raise ValueError("Pinned Northline model inventory changed")

    # The model's node material indices give the expected multiset of references.
    # This deliberately avoids hard-coding an instance ordering from another run.
    references = Counter()
    for name, raw in models.items():
        fields = dict(line.split("=", 1) for line in raw.decode("utf-8").splitlines() if "=" in line)
        remap = []
        for idx in range(int(fields["materialArtifactCount"])):
            relative = bytes.fromhex(fields[f"materialArtifact.{idx}.path"]).decode("utf-8")
            key = f"{Path(name).parent.as_posix()}/{relative}"
            if key not in materials or materials[key].digest.hex() != fields[f"materialArtifact.{idx}.contentHash"]:
                raise ValueError(f"Cooked model material binding changed for {name}")
            remap.append(key)
        for node in range(int(fields["nodeCount"])):
            for local in range(int(fields[f"node.{node}.materialCount"])):
                references[remap[int(fields[f"node.{node}.material.{local}"])]] += 1
    if sum(references.values()) != INSTANCES or set(references) != set(materials):
        raise ValueError("Cooked model material references disagree with the Northline instance inventory")
    return materials, references


def _kind(row: np.ndarray) -> int:
    flags, workflow, source_flags, valid, shading = map(int, row[[12, 15, 68, 69, 70]])
    values = row.view("<f4")
    transmission, thickness = float(values[59]), float(values[61])
    supported_shading = (shading in (0, 2, 3) and (shading == 2 or workflow == 0))
    if valid != 1 or not supported_shading or flags & _ALPHA_TEST:
        return 5
    if flags & _TRANSPARENT:
        if transmission == 0. and not (source_flags & ~_CORE):
            return 3
        if transmission == 1. and thickness == 0. and shading == 3 and not (source_flags & ~_CORE):
            return 4
        return 5
    if transmission == 0. and source_flags == 0x1c0c:
        return 2
    if transmission == 0. and not (source_flags & ~_CORE):
        return 1
    return 5


def _fingerprint(row: np.ndarray) -> bytes:
    words = row[_FINGERPRINT_WORDS]
    words[12] &= _NON_SHADOW_FLAGS
    # IDs are checked as lifetime identities in each capture independently.
    words[13:15] = 0
    return words.tobytes()


def _counts(kinds) -> dict[str, int]:
    counts = Counter(kinds)
    return {name: counts[kind] for kind, name in _KIND_NAMES.items()}


def check_materials(directory: Path, sequences: np.ndarray) -> tuple[np.ndarray, dict]:
    """Validate one capture and classify its run-local TLAS instance indices."""
    raw, frames = _capture(directory)
    if (sequences.shape != (FRAMES,) or sequences.dtype != np.dtype("<u8") or sequences[0] == 0
            or (sequences[1:] <= sequences[:-1]).any()
            or not np.array_equal(frames["sequence"], sequences)):
        raise ValueError("layers.bin physical frame identity mismatch")
    table = frames["records"]
    if not (table == table[0]).all():
        raise ValueError("RT material table changed during the static capture")

    materials, references = _cooked_materials(PACKAGE / "cooked")
    paths_by_fingerprint = defaultdict(list)
    for path, material in materials.items():
        paths_by_fingerprint[_fingerprint(material.record)].append(path)
    expected = Counter()
    for fingerprint, paths in paths_by_fingerprint.items():
        expected[fingerprint] = sum(references[path] for path in paths)

    observed = Counter()
    kinds = np.empty(INSTANCES, dtype=np.uint32)
    special = defaultdict(list)
    by_handle = {}
    for index, row in enumerate(table[0]):
        fingerprint = _fingerprint(row)
        paths = paths_by_fingerprint.get(fingerprint)
        if not paths:
            raise ValueError(f"RT material {index} does not match a pinned cooked material")
        handle = tuple(map(int, row[13:15]))
        handle_record = row.copy()
        handle_record[12] &= _NON_SHADOW_FLAGS
        handle_signature = handle_record.tobytes()
        if not all(handle) or by_handle.setdefault(handle, handle_signature) != handle_signature:
            raise ValueError(f"Invalid or inconsistent RT material handle at instance {index}")
        if int(row[12]) & ~0x1ff or row[71] > 2:
            raise ValueError(f"Invalid RT flags or normal encoding at instance {index}")
        for i, binding in enumerate(row[16:20]):
            present = bool(row[12] & (1 << (3 + i)))
            if (present and binding >= 64) or (not present and binding != _INVALID_DESCRIPTOR):
                raise ValueError(f"Invalid RT texture binding at instance {index}, slot {i}")
        if not (row[12] & (1 << 5)) and row[71] != 0:
            raise ValueError(f"Unexpected RT normal encoding at instance {index}")

        observed[fingerprint] += 1
        kind = _kind(row)
        kinds[index] = kind
        if kind != 1:
            if len(paths) != 1:
                raise ValueError(f"Ambiguous special material identity at instance {index}")
            special[paths[0]].append(index)
    if observed != expected:
        raise ValueError("RT material instance counts disagree with the pinned model references")

    summary = {
        "layers_sha256": sha256(raw).hexdigest(),
        "cooked_materials_sha256": _MATERIAL_DIGEST,
        "cooked_models_sha256": _MODEL_DIGEST,
        "cooked_counts": _counts(_kind(material.record) for material in materials.values()),
        "instance_counts": _counts(map(int, kinds)),
        "special_indices": dict(sorted(special.items())),
        "basis": "Exact effective RT material fields and cooked model multiplicities. "
                 "Special indices and render handles are local to this capture.",
    }
    return kinds, summary
