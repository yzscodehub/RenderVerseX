"""Read or assemble optional render qualification inputs, independently of build and CI."""
from __future__ import annotations

import argparse
import json
from pathlib import Path

INDEX = Path("build/Verification/RenderEvidence.json")
SCHEMA = "RVX.RenderEvidence"


def _object(pairs):
    obj = dict(pairs)
    if len(obj) != len(pairs):
        raise ValueError("Duplicate render evidence JSON key")
    return obj


def _reject_constant(value):
    raise ValueError(f"Non-finite render evidence value: {value}")


def decode(raw: bytes) -> dict:
    return validate(json.loads(raw.decode("utf-8-sig"), object_pairs_hook=_object,
                               parse_constant=_reject_constant))


def validate(index: dict) -> dict:
    if (not isinstance(index, dict) or set(index) != {"schema", "schemaVersion", "verification", "evidence"}
            or index["schema"] != SCHEMA or type(index["schemaVersion"]) is not int or index["schemaVersion"] != 1):
        raise ValueError("Expected RVX.RenderEvidence version 1")
    for section, key in (("verification", "id"), ("evidence", "verificationId")):
        seen = set()
        if not isinstance(index[section], list):
            raise ValueError(f"Expected an array for {section}")
        for item in index[section]:
            label = item.get(key) if isinstance(item, dict) else None
            if not isinstance(label, str) or not label.strip() or label in seen:
                raise ValueError(f"Missing or duplicate {section} identity {label!r}")
            seen.add(label)
    # Consumers verify the specific command, artifact, bytes and outcome they use.
    # A missing historical artifact elsewhere cannot block an independent run.
    return index


def read_index(root: Path) -> tuple[bytes, dict]:
    path = root / INDEX
    if path.resolve(strict=True) != path:
        raise ValueError(f"Redirected render evidence index: {path}")
    raw = path.read_bytes()
    return raw, decode(raw)


def load_index(root: Path) -> dict:
    return read_index(root)[1]


def assemble(inputs: list[Path], output: Path) -> None:
    """Combine independent capture manifests, without executing embedded commands."""
    merged = dict(schema=SCHEMA, schemaVersion=1, verification=[], evidence=[])
    for path in inputs:
        data = decode(path.read_bytes())
        for section in ("verification", "evidence"):
            merged[section].extend(data[section])
    payload = json.dumps(validate(merged), separators=(",", ":"), ensure_ascii=False, allow_nan=False)
    output.parent.mkdir(parents=True, exist_ok=True)
    with output.open("x", encoding="utf-8", newline="\n") as stream:
        stream.write(payload + "\n")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("inputs", nargs="+", type=Path)
    parser.add_argument("--output", type=Path, default=Path(__file__).resolve().parents[1] / INDEX)
    args = parser.parse_args()
    assemble(args.inputs, args.output)
