"""Copy a converted ORCA Bistro model for the bistro scene and repair its materials.

    python Tools/prepare_bistro.py <bistro-exterior.glb>

The conversion uses the specular texture as ambient occlusion, but its red channel
is empty, which means "fully occluded". Without this step all shadows are black.
"""

from __future__ import annotations

import json
import shutil
import struct
import sys
from pathlib import Path

TARGET = Path(__file__).resolve().parents[1] / "assets/models/bistro/bistro-exterior.glb"


def main(source: Path) -> None:
    with source.open("rb") as stream:
        magic, version, _ = struct.unpack("<4sII", stream.read(12))
        if magic != b"glTF" or version != 2:
            sys.exit(f"{source} is not a glTF 2 binary file")
        length, kind = struct.unpack("<I4s", stream.read(8))
        if kind != b"JSON":
            sys.exit(f"{source} does not start with a JSON chunk")
        document = json.loads(stream.read(length))
        repaired = sum(material.pop("occlusionTexture", None) is not None for material in document["materials"])
        text = json.dumps(document, separators=(",", ":")).encode()
        text += b" " * (-len(text) % 4)
        rest = source.stat().st_size - stream.tell()

        TARGET.parent.mkdir(parents=True, exist_ok=True)
        partial = TARGET.with_suffix(".partial")
        with partial.open("wb") as output:
            output.write(struct.pack("<4sII", magic, version, 20 + len(text) + rest))
            output.write(struct.pack("<I4s", len(text), kind) + text)
            shutil.copyfileobj(stream, output, 1 << 20)
        partial.replace(TARGET)
    print(f"{TARGET}: removed the occlusion texture of {repaired} materials")


if __name__ == "__main__":
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    main(Path(sys.argv[1]))
