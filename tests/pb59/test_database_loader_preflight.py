"""Compile the complete DatabaseLoader translation unit with offline pool and updater doubles."""
import argparse
from pathlib import Path
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--compiler", nargs="+", required=True)
parser.add_argument("--ndebug", action="store_true")
parser.add_argument("--mutants", action="store_true")
parser.add_argument("--boot-mutants", action="store_true")
args = parser.parse_args()

fixtures = Path(__file__).resolve().parent
database = fixtures.parents[1] / "src/server/database/Database"
source = (database / "DatabaseLoader.cpp").read_text(encoding="utf-8")
boot_source = (database / "Implementation/PB59CustodyBoot.h").read_text(encoding="utf-8")
flags = ["-std=c++20", "-Wall", "-Wextra", "-Werror", "-pedantic"]
if args.ndebug:
    flags += ["-DNDEBUG", "-O2"]

with tempfile.TemporaryDirectory(prefix="pb59-loader-") as temporary:
    work = Path(temporary)
    copied_loader = work / "DatabaseLoader.cpp"
    copied_boot = work / "PB59CustodyBoot.h"
    binary = work / "loader-checks.exe"
    test_stubs = '#include "database_loader_fixture_stubs.h"\n'
    headers = {
        "Config.h": test_stubs,
        "DBUpdater.h": test_stubs,
        "DatabaseEnv.h": test_stubs,
        "Define.h": ("#pragma once\n#include <cstdint>\n#define AC_DATABASE_API\n"
                     "using uint8 = std::uint8_t;\nusing uint32 = std::uint32_t;\n"),
        "Duration.h": "#include <chrono>\nusing Seconds = std::chrono::seconds;\n",
        "Log.h": test_stubs + "#define LOG_ERROR(...) FixtureLogError(__VA_ARGS__)\n#define LOG_WARN(...) (void)0\n",
        "errmsg.h": "#define CR_CONNECTION_ERROR 2002\n",
        "mysqld_error.h": "#define ER_BAD_DB_ERROR LoaderFixture::MissingDatabase\n",
    }
    for name, contents in headers.items():
        (work / name).write_text(contents, encoding="utf-8")

    includes = [argument for path in (work, database, database / "Implementation", fixtures)
                for argument in ("-I", str(path))]
    compile_fixture = args.compiler + flags + includes + [
        str(copied_loader), str(fixtures / "database_loader_preflight_checks.cpp"), "-o", str(binary),
    ]
    copied_loader.write_text(source, encoding="utf-8")
    copied_boot.write_text(boot_source, encoding="utf-8")
    for name in ("PB59GatewayStartup.h", "PB59GatewayDatabaseAdmission.h"):
        (work / name).write_bytes((database / "Implementation" / name).read_bytes())
    subprocess.run(compile_fixture, check=True, timeout=90)
    subprocess.run([str(binary)], check=True, timeout=30)

    def run_variants(path, original, variants):
        for before, after in variants:
            if original.count(before) != 1:
                raise RuntimeError(f"Expected one mutation site for {before}")
            path.write_text(original.replace(before, after), encoding="utf-8")
            subprocess.run(compile_fixture, check=True, timeout=90)
            result = subprocess.run([str(binary)], capture_output=True, text=True, check=False, timeout=30)
            if result.returncode != 1 or not result.stderr.startswith("database loader line "):
                raise RuntimeError(f"Expected a fixture assertion after changing {before}. Got {result!r}")
        path.write_text(original, encoding="utf-8")
        print(f"{len(variants)}/{len(variants)} {path.name} variants rejected by runtime assertions")

    if args.mutants:
        run_variants(copied_loader, source, [
            ("&& _autoSetup && !_preUpdateCheck", "&& _autoSetup"),
            ("    if (preUpdateCheck)\n    {",
             "    if (!PopulateDatabases())\n        return false;\n\n    if (preUpdateCheck)\n    {"),
            ('"Database pre-update check failed.");\n            CloseDatabases();',
             '"Database pre-update check failed.");'),
            ("preUpdateCheck.swap(*_preUpdateCheck);", "preUpdateCheck = *_preUpdateCheck;"),
            ("                if (_preUpdateCheck)\n                    pool.Close();\n", ""),
            ("if (preUpdateCheck)\n    {", "if (preUpdateCheck && _updateFlags)\n    {"),
            ("if (checkAdmission && !CheckAdmission())", "if (checkAdmission && false)"),
            ("    return CheckAdmission();\n}", "    return true;\n}"),
        ])
    if args.boot_mutants:
        run_variants(copied_boot, boot_source, [
            ("session.CheckGrantIsolation(scope) != GrantIsolation::Accepted",
             "session.CheckGrantIsolation(scope) == GrantIsolation::Unverified"),
            ("session.ReadInteger(Statement::CountStores, {}) != 1",
             "!session.ReadInteger(Statement::CountStores, {})"),
            ("!session.ReadInteger(Statement::ReadStore, params)",
             "(void(session.ReadInteger(Statement::ReadStore, params)), false)"),
            (" || *unresolved > 1", ""),
            ("!session.FinishReadOnly()", "(void(session.FinishReadOnly()), false)"),
            ("*unresolved ? BootStatus::Unresolved : BootStatus::Ready", "BootStatus::Ready"),
            ('        "OR EXISTS (SELECT 1 FROM pb59_custody_active_item) "\n', ""),
        ])
