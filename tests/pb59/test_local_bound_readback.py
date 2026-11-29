#!/usr/bin/env python3
"""Frozen standalone PB59 local-bound regression; no actual DB/client connection.

Uses the real readback headers, C API doubles, and extracted row types/UTF-8
helper/limits in a temporary directory. The native comparator, receipt gate,
PlayerStorage holder and complete server headers are deliberately not built.
"""
import argparse
import hashlib
from pathlib import Path
import shutil
import subprocess
import tempfile

HEADERS = {
    "PB59BoundSnapshotReadback.h": "dbcdfbf28e6c0ef42a2d0d915d817dd372f5dd0f",
    "PB59BufferedReadbackFetch.h": "24a83dfc458a00825e3f1d06bde44236085f90c2",
    "PB59CapturedMetadata.h": "03a2b895053d01352a625a18a7ec355c6d3d23a7",
    "PB59CompleteReadbackResult.h": "46771c44668acfa89bdb9469aaca029052d7f47d",
    "PB59DecodeCompleteReadback.h": "b8bca2d9ac9638b1fd6c862b9f497b6e833ada43",
    "PB59ExecuteDecodedReadback.h": "e1d042868d0e4691ea7865a3429c6baf6ee3b281",
    "PB59ExecuteMetadataQueries.h": "22bd8eca5889cb8e5327ba34c0ed51fa042a65c8",
    "PB59ExecuteReadbackQueries.h": "74d33127a203483a05274f5f0e1733210d9d529a",
    "PB59LocalBoundReadback.h": "d1280d6aac16806f4cc84ed6de9fc728f51c4407",
    "PB59LocalDecodedReadback.h": "76d1a04b0ca8c72de1f968401c67b49b3ba0a416",
    "PB59LocalMetadataCheckedReadback.h": "fb69c75b486a1cd9ad3c93e5a2e6deee2c060983",
    "PB59MetadataQueryPlan.h": "cf948ebc0bf9b87be4fd8a9137839d71cff1c07b",
    "PB59ReadbackConnectionSetup.h": "f8e2de2d7be67734f67c7f715ebc0e5883f87b35",
    "PB59ReadbackMetadata.h": "6b755330f69cf7c67e7ac3b88f78d5ceaf6255ba",
    "PB59ReadbackQueryPlan.h": "6444462afee1d8d1f23f8795d2b5938852d17868",
    "PB59ReadbackRowDecoder.h": "a969e836d255088f03d173ca171d9d823c8f2bce",
    "PB59ReadbackSchemaContract.h": "b24224d7a8dadce28e5c83f88f7c429ad7af7d13",
    "PB59ReadbackSessionIdentity.h": "df87e64b93b637f7939f81ca23977d7a8ab86d47",
    "PB59ReadbackTransactionControl.h": "df8eb5a1a1871b0108ff360b14f8cef164e3f5f1",
    "PB59ReadbackWireValues.h": "16174e73641804cd26e42312b2fa4c7ec3931c2f",
    "PB59SnapshotReadback.h": "a58267054f79eeab09ec9295ca5a5b98ae301cd6",
}
TESTS = {
    "same_session_readback_checks.cpp": "7cf953741b0f3c252e27749d277b2bf00704c233",
    "local_bound_readback_checks.cpp": "59281dbe45a1c98436caaec30d4d70c245313845",
}


def copy_exact(source, target, expected):
    data = source.read_bytes()
    digest = hashlib.sha1(f"blob {len(data)}\0".encode() + data).hexdigest()
    if digest != expected:
        raise ValueError(f"Frozen source changed: {source.name}")
    target.write_bytes(data)


def extract(source):
    comparison = (source / "PB59InventoryReadbackComparison.h").read_text(encoding="utf-8")
    start = comparison.index("struct InventoryReadbackLink")
    end = comparison.index("};\n\n", comparison.index("struct InventoryReadbackRows", start)) + 4
    rows = comparison[start:end]
    start = comparison.index("inline bool Utf8(")
    end = comparison.index("\n}\n\n", start) + 4
    utf8 = comparison[start:end]
    for fragment, expected in (
        (rows, "0a91cec3f8b6a43c3ec343f11aaef95c9bfc722420e19582e56844b1c1015bf9"),
        (utf8, "c581a23515625082e514673d3b13c0e0caa1e1b6a0592df891b1a868dd8f60d0"),
    ):
        if hashlib.sha256(fragment.encode()).hexdigest() != expected:
            raise ValueError("Frozen decoder declaration or UTF-8 helper changed")
    evidence = (source / "PB59RecoveryEvidence.h").read_text(encoding="utf-8")
    limits = [line for line in evidence.splitlines() if line.startswith((
        "constexpr std::size_t MaximumOriginals", "constexpr std::size_t MaximumTextBytes"))]
    if limits != ["constexpr std::size_t MaximumOriginals = 19;",
                  "constexpr std::size_t MaximumTextBytes = 512;"]:
        raise ValueError("Frozen recovery limits changed")
    return ("#pragma once\n#include <cstdint>\n#include <optional>\n#include <string>\n#include <vector>\n"
            "namespace PB59::Recovery\n{\n"
            "using uint32=std::uint32_t; using uint8=std::uint8_t; using int32=std::int32_t; "
            "using int16=std::int16_t; using uint16=std::uint16_t;\n"
            + "\n".join(limits) + "\n" + rows + "namespace InventoryComparisonDetail\n{\n" + utf8 + "}\n}\n")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=Path(__file__).resolve().parents[2])
    parser.add_argument("--compiler", default="g++")
    parser.add_argument("--mode", choices=("debug", "optimized", "sanitize"), default="debug")
    parser.add_argument("--include-dir", type=Path, default=Path("/usr/include/mysql"))
    args = parser.parse_args()
    source = args.root / "src/server/game/Entities/Player"
    tests = args.root / "tests/pb59"
    if not shutil.which(args.compiler) or not (args.include_dir / "mysql.h").is_file():
        raise SystemExit("C++ compiler and MySQL/MariaDB development headers required")
    flags = {"debug": ["-O0"], "optimized": ["-O2"],
             "sanitize": ["-O1", "-g", "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-D_GLIBCXX_ASSERTIONS"]}[args.mode]
    with tempfile.TemporaryDirectory(prefix="pb59-local-bound-") as temporary:
        tmp = Path(temporary)
        for name, digest in HEADERS.items():
            copy_exact(source / name, tmp / name, digest)
        for name, digest in TESTS.items():
            copy_exact(tests / name, tmp / name, digest)
        (tmp / "PB59InventoryReadbackComparison.h").write_text(extract(source), encoding="utf-8")
        subprocess.run([args.compiler, "-std=c++20", "-Wall", "-Wextra", "-Werror",
                        "-I" + str(args.include_dir.resolve()), *flags,
                        "local_bound_readback_checks.cpp", "-o", "checks"], cwd=tmp, check=True)
        subprocess.run([str(tmp / "checks")], cwd=tmp, check=True)


if __name__ == "__main__":
    main()
