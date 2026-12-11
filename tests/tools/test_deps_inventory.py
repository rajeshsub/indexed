"""Tests for tools/deps_inventory.py (run by ctest as deps_inventory)."""

import json
import pathlib
import sys
import unittest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[2] / "tools"))

import deps_inventory  # noqa: E402

SHA_A = "f8d7d77c06936315286eb55f8de22cd23c188571"
SHA_B = "192ef10025eb2c4cdd392bc502f0c852196baa48"

CMAKE = f"""
FetchContent_Declare(
    googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG        {SHA_A} # v1.14.0
)
if(BUILD_BENCHMARKS)
    FetchContent_Declare(
        benchmark
        GIT_REPOSITORY https://github.com/google/benchmark.git
        GIT_TAG        {SHA_B} # v1.9.5
    )
endif()
"""


class ParsePins(unittest.TestCase):
    def test_reads_every_declared_dependency(self):
        pins = deps_inventory.parse_pins(CMAKE)
        self.assertEqual(
            pins,
            [
                deps_inventory.Pin("googletest", "https://github.com/google/googletest", SHA_A),
                deps_inventory.Pin("benchmark", "https://github.com/google/benchmark", SHA_B),
            ],
        )


class UnreadableDeclarations(unittest.TestCase):
    def test_a_declaration_without_a_git_tag_is_an_error(self):
        text = CMAKE + "FetchContent_Declare(\n    zlib\n    URL https://example.com/z.tgz\n)\n"
        errors = deps_inventory.pin_errors(deps_inventory.parse_pins(text))
        self.assertEqual(len(errors), 1)
        self.assertIn("zlib", errors[0])


class CheckPins(unittest.TestCase):
    def test_accepts_full_commits(self):
        self.assertEqual(deps_inventory.pin_errors(deps_inventory.parse_pins(CMAKE)), [])

    def test_rejects_a_tag(self):
        pins = deps_inventory.parse_pins(CMAKE.replace(SHA_A, "v1.14.0"))
        errors = deps_inventory.pin_errors(pins)
        self.assertEqual(len(errors), 1)
        self.assertIn("googletest", errors[0])

    def test_rejects_a_short_commit(self):
        pins = deps_inventory.parse_pins(CMAKE.replace(SHA_B, SHA_B[:12]))
        errors = deps_inventory.pin_errors(pins)
        self.assertEqual(len(errors), 1)
        self.assertIn("benchmark", errors[0])

    def test_rejects_a_file_with_no_dependencies(self):
        self.assertNotEqual(deps_inventory.pin_errors([]), [])


class Render(unittest.TestCase):
    def test_lists_each_commit_in_osv_scanner_format(self):
        data = json.loads(deps_inventory.render(deps_inventory.parse_pins(CMAKE)))
        packages = [p["package"] for p in data["results"][0]["packages"]]
        self.assertEqual(
            packages,
            [
                {"name": "https://github.com/google/googletest", "commit": SHA_A},
                {"name": "https://github.com/google/benchmark", "commit": SHA_B},
            ],
        )

    def test_output_ends_with_a_newline(self):
        self.assertTrue(deps_inventory.render(deps_inventory.parse_pins(CMAKE)).endswith("\n"))


if __name__ == "__main__":
    unittest.main()
