#!/usr/bin/env python3
"""Integrated Core139/144 real-gate/local-snapshot composition, simulated C API only.

The full retained gate, value comparator, receipt store and writer fence are
compiled. Core database statement declarations are extracted, not a full
native server build. No actual database connection or server process.
"""
import argparse
import hashlib
from pathlib import Path
import subprocess
import tempfile

PINS = {
    "src/server/game/Entities/Player/PB59ExpectedInventoryWrites.h": "19a1b7f1706b2ad6bf9ca7ae589d8dfde05c0b22",
    "src/server/game/Entities/Player/PB59InventoryReadbackComparison.h": "490bd42f5cf19949a2d3638c53b34971d16c520b",
    "src/server/game/Entities/Player/PB59InventoryReadbackRequest.h": "3ba01c048b0c62a4ac0d5745480ccdda69b01acf",
    "src/server/game/Entities/Player/PB59RetainedInventoryReadback.h": "d5879372ff5cba39d1b22c71ebbc86a6162c4232",
    "src/server/game/Entities/Player/PB59RecoveryEvidence.h": "b39850dcbe564ffe2d6ab7347d38a52ae623817d",
    "src/server/game/Entities/Player/PB59InventoryBatchPlan.h": "ff48af6849f6f7109655a0645ca5d80e7f82c98f",
    "src/server/game/Entities/Player/PB59InventorySlotFacts.h": "7844fbed52c0c25999eaa0d1cba6b888f18b522e",
    "src/server/game/Entities/Player/PB59CharacterSaveEvidence.h": "752bde5dcee5ae0ae36d258cd6080cde1042f4ef",
    "src/server/game/Entities/Player/PB59InventoryWriteFence.h": "417d0c814012f337eb1b8d23ac71df2ea2209af1",
    "src/server/game/Entities/Player/PB59BoundSnapshotReadback.h": "dbcdfbf28e6c0ef42a2d0d915d817dd372f5dd0f",
    "src/server/game/Entities/Player/PB59SnapshotReadback.h": "a58267054f79eeab09ec9295ca5a5b98ae301cd6",
    "src/server/game/Entities/Player/PB59ExecuteDecodedReadback.h": "e1d042868d0e4691ea7865a3429c6baf6ee3b281",
    "src/server/game/Entities/Player/PB59ExecuteReadbackQueries.h": "74d33127a203483a05274f5f0e1733210d9d529a",
    "src/server/game/Entities/Player/PB59BufferedReadbackFetch.h": "24a83dfc458a00825e3f1d06bde44236085f90c2",
    "src/server/game/Entities/Player/PB59CompleteReadbackResult.h": "46771c44668acfa89bdb9469aaca029052d7f47d",
    "src/server/game/Entities/Player/PB59ReadbackQueryPlan.h": "6444462afee1d8d1f23f8795d2b5938852d17868",
    "src/server/game/Entities/Player/PB59ReadbackRowDecoder.h": "a969e836d255088f03d173ca171d9d823c8f2bce",
    "src/server/game/Entities/Player/PB59ReadbackWireValues.h": "16174e73641804cd26e42312b2fa4c7ec3931c2f",
    "src/server/game/Entities/Player/PB59DecodeCompleteReadback.h": "b8bca2d9ac9638b1fd6c862b9f497b6e833ada43",
    "src/server/game/Entities/Player/PB59CapturedMetadata.h": "03a2b895053d01352a625a18a7ec355c6d3d23a7",
    "src/server/game/Entities/Player/PB59ExecuteMetadataQueries.h": "22bd8eca5889cb8e5327ba34c0ed51fa042a65c8",
    "src/server/game/Entities/Player/PB59LocalBoundReadback.h": "d1280d6aac16806f4cc84ed6de9fc728f51c4407",
    "src/server/game/Entities/Player/PB59LocalDecodedReadback.h": "76d1a04b0ca8c72de1f968401c67b49b3ba0a416",
    "src/server/game/Entities/Player/PB59LocalMetadataCheckedReadback.h": "fb69c75b486a1cd9ad3c93e5a2e6deee2c060983",
    "src/server/game/Entities/Player/PB59MetadataQueryPlan.h": "cf948ebc0bf9b87be4fd8a9137839d71cff1c07b",
    "src/server/game/Entities/Player/PB59ReadbackConnectionSetup.h": "f8e2de2d7be67734f67c7f715ebc0e5883f87b35",
    "src/server/game/Entities/Player/PB59ReadbackMetadata.h": "6b755330f69cf7c67e7ac3b88f78d5ceaf6255ba",
    "src/server/game/Entities/Player/PB59ReadbackSchemaContract.h": "b24224d7a8dadce28e5c83f88f7c429ad7af7d13",
    "src/server/game/Entities/Player/PB59ReadbackSessionIdentity.h": "df87e64b93b637f7939f81ca23977d7a8ab86d47",
    "src/server/game/Entities/Player/PB59ReadbackTransactionControl.h": "df8eb5a1a1871b0108ff360b14f8cef164e3f5f1",
    "src/server/database/Database/DatabaseTransactionResult.h": "1f3ce4d16fefba7a514914af71a8539381303c5a",
    "src/server/database/Database/Implementation/CharacterDatabase.h": "5ef661c159e893d53de5587936a0a413d351ea99",
    "src/server/database/Database/PreparedStatement.h": "5a1e72973fc41e9fea113a6f3027c78a1342087f",
    "tests/pb59/same_session_readback_checks.cpp": "7cf953741b0f3c252e27749d277b2bf00704c233",
    "tests/pb59/real_local_gate_snapshot_checks.cpp": "d028ab6389a4d266476c89651d78107bca4dd54f"
}


def checked_bytes(root, path):
    data = (root / path).read_bytes()
    actual = hashlib.sha1(f"blob {len(data)}\0".encode() + data).hexdigest()
    if actual != PINS[path]:
        raise ValueError(f"Frozen source differs: {path}")
    return data


def section(text, start, finish):
    a = text.index(start)
    b = text.index(finish, a + len(start))
    return text[a:b + len(finish)]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=Path(__file__).resolve().parents[2])
    parser.add_argument("--compiler", default="g++")
    parser.add_argument("--mode", choices=("debug", "optimized", "sanitize"), default="debug")
    parser.add_argument("--client-include", type=Path, default=Path("/usr/include/mysql"))
    parser.add_argument("--verify-only", action="store_true", help="Verify exact input blobs without compiling")
    args = parser.parse_args()
    inputs = {path: checked_bytes(args.root, path) for path in PINS}
    if args.verify_only:
        print(f"{len(inputs)} frozen input blobs verified; no compilation")
        return
    if not (args.client_include / "mysql.h").is_file():
        raise SystemExit("MySQL/MariaDB development headers required")
    flags = {"debug": ["-O0"], "optimized": ["-O2", "-DNDEBUG"],
             "sanitize": ["-O1", "-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                          "-fno-omit-frame-pointer", "-D_GLIBCXX_ASSERTIONS"]}[args.mode]
    with tempfile.TemporaryDirectory(prefix="pb59-real-local-gate-") as directory:
        work = Path(directory)
        aliases = "\n".join(f"using {sign}{width} = std::{sign}{width}_t;"
                            for sign in ("int", "uint") for width in (8, 16, 32, 64))
        preamble = "#pragma once\n#include <cstdint>\n#include <cstddef>\n" + aliases + "\n"
        for path, data in inputs.items():
            name = Path(path).name
            if name == "CharacterDatabase.h":
                decl = section(data.decode("utf-8"), "enum CharacterDatabaseStatements", "\n};")
                (work / name).write_text(preamble + decl + "\n", encoding="utf-8")
            elif name == "PreparedStatement.h":
                decl = section(data.decode("utf-8"), "struct PreparedStatementData", "\n};")
                (work / name).write_text(preamble + "#include <string>\n#include <variant>\n#include <vector>\n"
                                         + decl + "\n", encoding="utf-8")
            else:
                (work / name).write_bytes(data)
        subprocess.run([args.compiler, "-std=c++20", "-Wall", "-Wextra", "-Werror", "-pedantic",
                        "-I" + str(args.client_include.resolve()), *flags,
                        "real_local_gate_snapshot_checks.cpp", "-o", "checks"], cwd=work,
                       check=True, timeout=120)
        subprocess.run([str(work / "checks")], cwd=work, check=True, timeout=30)


if __name__ == "__main__":
    main()
