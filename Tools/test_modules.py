"""Tests for modules.py. Each test builds a small source tree."""

import json
import tempfile
import unittest
from pathlib import Path

import modules

RULES = {
    "layers": {"core": [], "contract": ["core"], "engine": ["core", "contract"],
               "developer": ["core", "contract", "engine"], "app": ["core", "contract", "engine", "developer", "app"]},
    "modules": [
        {"id": "Core", "path": "Core", "layer": "core"},
        {"id": "RenderContracts", "path": "RenderContracts", "layer": "contract"},
        {"id": "Engine", "path": "Engine", "layer": "engine"},
        {"id": "Importer", "path": "Importer", "layer": "developer", "prefixes": ["Import"]},
        {"id": "Tests", "path": "Tests", "layer": "app"},
    ],
}


def target(name: str, module: str, links: list[str], interface: list[str]) -> dict:
    return {"name": name, "aliases": [f"RVX::{module}"], "module": module,
            "linkLibraries": links, "interfaceLinkLibraries": interface}


class ModulesTest(unittest.TestCase):
    def setUp(self) -> None:
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.rules = json.loads(json.dumps(RULES))
        self.targets = [target("RVX_Core", "Core", [], []),
                        target("RVX_Engine", "Engine", ["RVX::Core"], ["RVX::Core"])]
        self.write("Core/Include/Core/Types.h", "#pragma once\n")

    def write(self, path: str, text: str) -> None:
        file = self.root / path
        file.parent.mkdir(parents=True, exist_ok=True)
        file.write_text(text, encoding="utf-8")

    def check(self) -> str:
        self.write("rules.json", json.dumps(self.rules))
        self.write("inventory.json", json.dumps({"targets": self.targets}))
        return "\n".join(modules.check(self.root, self.root / "rules.json", self.root / "inventory.json"))

    def test_lower_layers_are_allowed(self) -> None:
        self.write("Engine/Include/Engine/Engine.h", '#pragma once\n#include "Core/Types.h"\n')
        self.write("Tests/main.cpp", '#include "Engine/Engine.h"\n')
        self.assertEqual(self.check(), "")

    def test_an_include_from_a_higher_layer_is_reported_with_its_line(self) -> None:
        self.write("Core/Private/Log.cpp", '#include "Core/Types.h"\n#include "Engine/Engine.h"\n')
        self.assertIn("Core/Private/Log.cpp:2: Core (core) must not use Engine (engine)", self.check())

    def test_an_exception_allows_one_module_only(self) -> None:
        self.write("Core/Private/Log.cpp", '#include "Engine/Engine.h"\n#include "Import/Mesh.h"\n')
        self.rules["modules"][0]["also"] = ["Engine"]
        self.assertEqual(self.check(), "Core/Private/Log.cpp:2: Core (core) must not use Importer (developer)")

    def test_a_private_folder_may_share_its_name_with_a_module(self) -> None:
        self.write("Core/Private/Engine/Detail.h", "")
        self.write("Core/Private/Log.cpp", '#include "Engine/Detail.h"\n')
        self.assertEqual(self.check(), "")

    def test_a_link_to_a_developer_module_is_reported(self) -> None:
        self.targets.append(target("RVX_Importer", "Importer", [], []))
        self.targets[1]["linkLibraries"].append("$<LINK_ONLY:RVX::Importer>")
        self.assertIn("RVX_Engine: Engine (engine) must not link RVX_Importer", self.check())

    def test_a_public_header_needs_a_public_link(self) -> None:
        self.write("Engine/Include/Engine/Engine.h", '#pragma once\n#include "Core/Types.h"\n')
        self.targets[1]["interfaceLinkLibraries"] = ["$<LINK_ONLY:RVX::Core>"]
        self.assertIn("Engine.h:2: Engine must link Core as PUBLIC", self.check())

    def test_a_public_header_needs_pragma_once(self) -> None:
        self.write("Core/Include/Core/Log.h", "struct Log;\n")
        self.assertIn("Core/Include/Core/Log.h: has no #pragma once", self.check())

    def test_render_contracts_hold_values_only(self) -> None:
        self.write("RenderContracts/Include/RenderContracts/Frame.h",
                   "#pragma once\nstruct Frame\n{\n    int count = 0;\n    const Mesh* mesh = nullptr;\n"
                   "    std::function<void()> done;\n    void Add(const Mesh* value);\n};\n")
        found = self.check()
        self.assertIn("Frame.h:5", found)
        self.assertIn("Frame.h:6", found)
        self.assertEqual(found.count("\n"), 1)

    def test_an_unknown_module_name_stops_the_check(self) -> None:
        self.rules["modules"][0]["also"] = ["Nothing"]
        with self.assertRaises(SystemExit):
            self.check()


if __name__ == "__main__":
    unittest.main()
