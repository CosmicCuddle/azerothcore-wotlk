#!/usr/bin/env python3
"""Exercise the Core vendor loaders and snapshot with disposable input rows."""

import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile


TEST_DIR = Path(__file__).resolve().parent
SERVER_DIR = TEST_DIR.parents[1] / "src" / "server"


def block(source, signature, indent=""):
    start = source.index("\n" + signature) + 1
    end = source.index("\n" + indent + "}", start) + len(indent) + 2
    return source[start:end]


def fixture_files():
    globals_dir = SERVER_DIR / "game" / "Globals"
    header = (globals_dir / "ObjectMgr.h").read_text(encoding="utf-8")
    source = (globals_dir / "ObjectMgr.cpp").read_text(encoding="utf-8")
    dbc = (SERVER_DIR / "shared" / "DataStores" / "DBCStructure.h").read_text(encoding="utf-8")

    type_blocks = (
        re.search(r"(?m)^#define MAX_ITEM_EXTENDED_COST_REQUIREMENTS .*", dbc)[0],
        block(dbc, "struct ItemExtendedCostEntry\n") + ";",
        *(block(header, signature) + ";" for signature in (
            "enum class OrdinaryVendorLoadState", "struct OrdinaryVendorOffer\n",
            "struct OrdinaryVendorReferenceQuery\n", "struct OrdinaryVendorCatalog\n",
        )),
    )

    def member(name):
        pattern = rf"(?m)^    [^\n]+\b{re.escape(name)}(?:\([^\n]+)?;(?=\s|$)"
        match = re.search(pattern, header)
        if not match:
            raise ValueError(f"Missing ObjectMgr declaration: {name}")
        return match[0]

    declarations = "\n".join(member(name) for name in (
        "LoadReferenceVendor", "LoadVendors", "CopyOrdinaryVendorCatalog", "AddVendorItem",
        "RemoveVendorItem", "IsVendorItemValid",
    ))
    definitions = "\n\n".join(block(source, signature) for signature in (
        "OrdinaryVendorCatalog ObjectMgr::CopyOrdinaryVendorCatalog(", "static void RecordOrdinaryVendorOffer(",
        "int ObjectMgr::LoadReferenceVendor(", "int ObjectMgr::LoadReferenceVendorRows(", "void ObjectMgr::LoadVendors(",
        "void ObjectMgr::AddVendorItem(", "bool ObjectMgr::RemoveVendorItem(", "bool ObjectMgr::IsVendorItemValid(",
    ))
    fixture = f"""{re.search(r'(?m)^typedef .* CacheVendorItemContainer;', header)[0]}

class ObjectMgr
{{
public:
{declarations}
{block(header, '    [[nodiscard]] VendorItemData const* GetNpcVendorItemList(', '    ')}
    ItemTemplate const* GetItemTemplate(uint32 id) const {{ return id ? &_item : nullptr; }}

private:
{member('LoadReferenceVendorRows')}
{member('_cacheVendorItemStore')}
{member('_ordinaryVendorCatalog')}
    ItemTemplate _item;
}};

ObjectMgr* sObjectMgr;

{definitions}
"""
    return {"VendorCatalogTypes.inc": "\n\n".join(type_blocks) + "\n", "VendorCatalogFixture.inc": fixture}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default=os.environ.get("CXX", "c++"))
    args = parser.parse_args()

    with tempfile.TemporaryDirectory(prefix="acore-vendor-catalog-") as directory:
        scratch = Path(directory)
        for name, source in fixture_files().items():
            (scratch / name).write_text(source, encoding="utf-8")
        executable = scratch / ("vendor_catalog.exe" if os.name == "nt" else "vendor_catalog")
        for flags in (("-O0",), ("-O2", "-DNDEBUG")):
            print(f"Compiling Core ordinary vendor capture with {' '.join(flags)}", flush=True)
            subprocess.run(
                [args.cxx, "-std=c++20", "-Wall", "-Wextra", "-Werror", "-pedantic", *flags,
                 "-I", str(scratch), "-I", str(SERVER_DIR / "game" / "Loot"),
                 str(TEST_DIR / "vendor_catalog_copy.cpp"), "-o", str(executable)],
                check=True,
            )
            subprocess.run([str(executable)], check=True)


if __name__ == "__main__":
    main()
