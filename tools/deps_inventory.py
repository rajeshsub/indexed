#!/usr/bin/env python3
"""Keeps osv-scanner-custom.json in step with the FetchContent pins in CMakeLists.txt.

OSV-Scanner can't read CMake, but it does read osv-scanner-custom.json, which
lists each dependency by repository and commit. CI's dependency scan finds that
file on its own.

  deps_inventory.py --check   fail if a dependency isn't pinned to a full commit
                              or the JSON file is out of date
  deps_inventory.py --write   regenerate the JSON file
"""

import argparse
import json
import pathlib
import re
import sys
from typing import NamedTuple

ROOT = pathlib.Path(__file__).resolve().parents[1]
CMAKE_FILE = ROOT / "CMakeLists.txt"
INVENTORY_FILE = ROOT / "osv-scanner-custom.json"

_DECLARE = re.compile(r"FetchContent_Declare\(\s*(\w+)(.*?)\)", re.DOTALL)
_REPOSITORY = re.compile(r"GIT_REPOSITORY\s+(\S+)")
_TAG = re.compile(r"GIT_TAG\s+(\S+)")
_FULL_COMMIT = re.compile(r"[0-9a-f]{40}")


class Pin(NamedTuple):
    name: str
    repository: str
    commit: str


def parse_pins(text):
    pins = []
    for match in _DECLARE.finditer(text):
        body = match.group(2)
        repository = _REPOSITORY.search(body)
        tag = _TAG.search(body)
        # A declaration without both is kept with empty fields, so pin_errors
        # reports it instead of it going unscanned.
        url = repository.group(1).removesuffix(".git") if repository else ""
        pins.append(Pin(match.group(1), url, tag.group(1) if tag else ""))
    return pins


def pin_errors(pins):
    if not pins:
        return ["no FetchContent_Declare with GIT_REPOSITORY and GIT_TAG found"]
    errors = []
    for pin in pins:
        if not pin.repository:
            errors.append(f"{pin.name}: no GIT_REPOSITORY")
        elif not _FULL_COMMIT.fullmatch(pin.commit):
            errors.append(f"{pin.name}: GIT_TAG '{pin.commit}' is not a full 40-character commit")
    return errors


def render(pins):
    packages = [{"package": {"name": pin.repository, "commit": pin.commit}} for pin in pins]
    return json.dumps({"results": [{"packages": packages}]}, indent=2) + "\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--check", action="store_true")
    mode.add_argument("--write", action="store_true")
    args = parser.parse_args()

    pins = parse_pins(CMAKE_FILE.read_text())
    errors = pin_errors(pins)
    if errors:
        for error in errors:
            print(f"CMakeLists.txt: {error}", file=sys.stderr)
        return 1

    expected = render(pins)
    if args.write:
        INVENTORY_FILE.write_text(expected)
        return 0
    current = INVENTORY_FILE.read_text() if INVENTORY_FILE.exists() else ""
    if current != expected:
        print(
            f"{INVENTORY_FILE.name} is out of date; run tools/deps_inventory.py --write",
            file=sys.stderr,
        )
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
