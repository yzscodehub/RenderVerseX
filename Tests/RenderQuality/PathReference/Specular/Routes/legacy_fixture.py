"""Reconstruct the archived Vulkan route control from the checked-in SSR branches."""
from hashlib import sha256
import json
import re


# Measured on the spec-adapt-cook-vk source snapshot. Shader bytes use UTF-8
# without BOM, LF line endings. Catalog bytes include schema, version and the
# four Vulkan pixel entries in their original order, with canonical JSON keys.
SHADER_SHA256 = "8bcd7c4b74b0ee37575d0ad161f8aa720755e00906ce40d7297f882c438c5a7c"
CATALOG_SHA256 = "b2c795bc905c96376f14b3550cd85e8a0dba17b0b4c9f4275e8fbb0e7e571d27"

GRID_GUARD = """#if RVX_SSR_GRID_WALK != 0 && RVX_SSR_GRID_WALK != 1
#error Unknown SSR traversal mode
#endif
"""


def select(text):
    """Select the pre-grid traversal with the original coat confidence policy."""
    text = text.removeprefix("\ufeff").replace("\r\n","\n")
    # Only the archived control used the confidence include as policy 1.
    # Preserve the other conditionals (including backend register spaces).
    text = text.replace("#define RVX_HYBRID_COAT_ROUTE 0\n", "#define RVX_HYBRID_COAT_ROUTE 1\n", 1)
    text = text.replace("#if RVX_HYBRID_COAT_ROUTE == 2\n", "#if RVX_HYBRID_COAT_ROUTE\n", 1)
    start = text.index("#elif RVX_HYBRID_COAT_ROUTE == 1\n")
    end = text.index("#endif\n", start)
    text = text[:start] + text[end:]
    grid = "#ifndef RVX_SSR_GRID_WALK\n#define RVX_SSR_GRID_WALK 0\n#endif\n"
    for suffix in (GRID_GUARD, "\n"+GRID_GUARD, ""):
        if grid+suffix in text:
            text = text.replace(grid+suffix+"\n", "", 1)
            break
    text = text.replace('#if RVX_SSR_GRID_WALK\n#include "SSRGridWalk.hlsli"\n#endif\n\n', '', 1)
    text, branches = re.subn(r"(?m)^#if RVX_SSR_GRID_WALK\n(?:[^#\n]*\n)+#else\n((?:[^#\n]*\n)+)#endif\n",
                             r"\1", text)
    text, confidence = re.subn(r"(?m)^#if RVX_HYBRID_COAT_ROUTE == 2\n(    confidence = RVX_CoatScreenConfidence\(\n"
                               r"(?:[^#\n]*\n)+)#endif\n", r"\1", text)
    if (branches, confidence) != (3, 1) or sha256(text.encode()).hexdigest() != SHADER_SHA256:
        raise ValueError("SSR legacy selection differs from the archived control")
    return text


def shader(routes):
    return select((routes.cook.SOURCE/routes.SSR).read_text(encoding="utf-8-sig"))


def catalog(routes):
    path = routes.cook.SOURCE/"Programs.rvxshadercatalog.json"
    selected = routes.selection(json.loads(path.read_text(encoding="utf-8-sig")), routes.ENTRIES)
    canonical = json.dumps(selected, sort_keys=True, separators=(",",":")).encode()
    if sha256(canonical).hexdigest() != CATALOG_SHA256:
        raise ValueError("Vulkan SSR catalog entries differ from the archived control")
    return selected
