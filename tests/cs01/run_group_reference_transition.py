#!/usr/bin/env python3
"""Run the controlled #265 publication-gap characterization.

A successful run reproduces the current gap; it is not evidence of a fix.
Only scratch files are written. No worldserver, databases or CI are used.
"""
import argparse
import hashlib
from pathlib import Path
import subprocess
import tempfile

from test_group_reference_lifecycle import PIN, STUBS, verify

FIXTURES = {
    "test_group_reference_transition.cpp": "84afe167c7a67e13f31758998302e58638253778",
    "group_transition_stubs/Group.h": "22bdcc2296f9ea592e48039befcdaca734230222",
}

def checked_bytes(path, expected):
    data = path.read_bytes()
    actual = hashlib.sha1(f"blob {len(data)}\0".encode() + data).hexdigest()
    if actual != expected:
        raise SystemExit(f"Fixture pin mismatch: {path.name}: {actual} != {expected}")
    return data

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=Path(__file__).resolve().parents[2])
    parser.add_argument("--cxx", default="g++")
    parser.add_argument("--std", choices=("c++17", "c++20"), default="c++17")
    args = parser.parse_args()
    root = args.root.resolve()
    verify(root)
    fixtures = root / "tests/cs01"
    inputs = {name: checked_bytes(fixtures / name, sha)
              for name, sha in FIXTURES.items()}
    groups = root / "src/server/game/Groups"
    common = root / "src/common"
    with tempfile.TemporaryDirectory(prefix="cs01-transition-") as directory:
        work = Path(directory)
        for name, content in STUBS.items():
            (work / name).write_text(content, encoding="utf-8")
        (work / "Group.h").write_bytes(inputs["group_transition_stubs/Group.h"])
        (work / "test.cpp").write_bytes(inputs["test_group_reference_transition.cpp"])
        native = work / "GroupReference.cpp"
        native.write_bytes((groups / "GroupReference.cpp").read_bytes())
        exe = work / "transition"
        command = [
            args.cxx, "-std=" + args.std, "-O1", "-Wall", "-Wextra", "-Werror",
            "-pedantic", "-pthread", "-fsanitize=undefined", "-fno-sanitize-recover=all",
            "-I", str(work), "-I", str(groups), "-I", str(common),
            "-I", str(common / "Dynamic"), "-I", str(common / "Dynamic/LinkedReference"),
            str(native), str(work / "test.cpp"), "-o", str(exe),
        ]
        print(f"Core pin: {PIN}; both fixture blobs verified", flush=True)
        subprocess.run([args.cxx, "--version"], check=True, timeout=10)
        print("Command:", repr(command), flush=True)
        subprocess.run(command, cwd=work, check=True, timeout=120)
        result = subprocess.run([str(exe)], cwd=work, capture_output=True, text=True, timeout=60)
        print(result.stdout, end="")
        if result.stderr:
            print(result.stderr, end="")
        if result.returncode != 0 or result.stdout.strip() != (
            "1280 transition observations; 128 controlled publication gaps reproduced"
        ):
            raise SystemExit(f"Unexpected fixture result (exit={result.returncode})")
        print("CHARACTERIZED: existing publication gap; no native gameplay claim.")

if __name__ == "__main__":
    main()
