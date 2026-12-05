#!/usr/bin/env python3
"""Compile the exact Core methods with mocked dependencies. No server/DB use."""
import argparse
import os
import pathlib
import subprocess
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[2]
DIR = ROOT / "src/server/game/Entities/Item"
PLAYER = ROOT / "src/server/game/Entities/Player"
DATABASE = ROOT / "src/server/database/Database/Implementation"
FIXTURE = pathlib.Path(__file__).with_name("test_detached_replacement_body.cpp")

def excerpt(text, first, following):
    start = text.index(first)
    return text[start:text.index(following, start)]

def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--cxx", default=os.environ.get("CXX", "g++"))
    parser.add_argument("--sanitize", action="store_true")
    parser.add_argument("--optimized", action="store_true")
    args = parser.parse_args()
    item = (DIR / "Item.cpp").read_text()
    item_header = (DIR / "Item.h").read_text()
    enchant = (DIR / "ItemEnchantmentMgr.cpp").read_text()
    storage = (PLAYER / "PlayerStorage.cpp").read_text()
    script = (ROOT / "src/server/game/Scripting/ScriptDefines/MiscScript.cpp").read_text()
    snippets = {
        "factory.inc": excerpt(item, "namespace\n{\nItemTemplate const* PB59GrantTemplate", "Item* Item::CloneItem"),
        "grant_api.inc": excerpt(item_header, "    class PB59Grant final", "    Item();"),
        "init.inc": excerpt(item, "bool Item::Create(ObjectGuid::LowType", "// Returns true if Item is a bag"),
        "grant_storage.inc": excerpt(
            item, "namespace\n{\nstd::string ItemSaveCharges", "bool Item::AppendItemInstanceSave"
        ),
        "stage_grant.inc": excerpt(
            storage, "bool Player::CapturePB59DetachedGrantSave", "bool Player::AppendPB59InventorySaveBatch"
        ),
        "membership.inc": excerpt(enchant, "bool HasItemEnchantMod", "uint32 GetItemEnchantMod"),
        "checked.inc": excerpt(script, "bool ScriptMgr::OnPB59GrantItemCreate", "bool ScriptMgr::CanApplySoulboundFlag"),
    }
    with tempfile.TemporaryDirectory(prefix="pb59-detached-") as tmp:
        d = pathlib.Path(tmp)
        for name, source in snippets.items():
            (d / name).write_text(source)
        (d / "test.cpp").write_text(FIXTURE.read_text())
        cmd = [args.cxx, "-std=c++20", "-Wall", "-Wextra", "-Werror", "-I", str(DATABASE), "-I", str(PLAYER)]
        if args.optimized:
            cmd += ["-O2"]
        if args.sanitize:
            cmd += ["-fsanitize=address,undefined"]
        binary = d / ("test.exe" if os.name == "nt" else "test")
        subprocess.run(cmd + [str(d / "test.cpp"), "-o", str(binary)], check=True)
        subprocess.run([str(binary)], check=True)

if __name__ == "__main__":
    main()
