"""Run prepared custody writes and sealed grant capture without opening a database."""
import argparse
from pathlib import Path
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--compiler", nargs="+", required=True)
parser.add_argument("--ndebug", action="store_true")
parser.add_argument("--mutants", action="store_true")
args = parser.parse_args()

fixture = Path(__file__).with_name("custody_writer_checks.cpp")
grant_fixture = fixture.with_name("grant_capture_checks.cpp")
root = fixture.resolve().parents[2]
name = "PB59CustodyWriter.h"
source = (root / "src/server/database/Database/Implementation" / name).read_text(encoding="utf-8")
flags = ["-std=c++20", "-Wall", "-Wextra", "-Werror", "-pedantic"]
if args.ndebug:
    flags += ["-DNDEBUG", "-O2"]

with tempfile.TemporaryDirectory(prefix="pb59-custody-writer-") as temporary:
    work = Path(temporary)
    header = work / name
    binary = work / "custody-writer.exe"
    command = args.compiler + flags + ["-I", str(work), str(fixture), "-o", str(binary)]
    header.write_text(source, encoding="utf-8")
    subprocess.run(command, check=True, timeout=90)
    subprocess.run([str(binary)], check=True, timeout=30)
    grant_binary = work / "grant-capture.exe"
    grant_command = args.compiler + flags + ["-I", str(work), str(grant_fixture), "-o", str(grant_binary)]
    subprocess.run(grant_command, check=True, timeout=90)
    subprocess.run([str(grant_binary)], check=True, timeout=30)

    if args.mutants:
        variants = [
            (" || !transaction.Commit()", ""),
            ("LockGeneration() != attempt.generation)\n            return unconfirmed;\n        std::array",
             "(void(LockGeneration()), false))\n            return unconfirmed;\n        std::array"),
            ("*active >= MaximumActiveOwners", "*active > MaximumActiveOwners"),
            ("_session.Execute(sql, params) == 1", "_session.Execute(sql, params).has_value()"),
            ("            return _committed;\n", "            return true;\n"),
            ("                _writer._generation = 0;\n", ""),
            ("!= root.ordinal)\n", "== std::nullopt)\n"),
            ("root.generation, root.ordinal, item) != 1)", "root.generation, root.ordinal, item) == 2)"),
            ("a.ordinal = m.ordinal AND a.item_guid = m.item_guid WHERE m.installation_id = ? AND m.realm_id = ? \"\n"
             "        \"AND m.generation = ? AND m.ordinal = ? AND m.item_guid = ? FOR SHARE",
             "a.item_guid = m.item_guid WHERE m.installation_id = ? AND m.realm_id = ? \"\n"
             "        \"AND m.generation = ? AND m.ordinal = ? AND m.item_guid = ? FOR SHARE"),
            ("!writes.items.empty() && writes.Valid()", "writes.Valid()"),
            ("_scope.realm, _scope.installation, _scope.realm) != 0)",
             "_scope.realm, _scope.installation, _scope.realm) == std::nullopt)"),
            ("LIMIT 256 FOR SHARE) AS active_custody", "LIMIT 256) AS active_custody"),
            ("!std::exchange(_fresh, false) || _kind", "!_fresh || _kind"),
            ("_count(other._count), _fresh(std::exchange(other._fresh, false))",
             "_count(other._count), _fresh(other._fresh)"),
            ("_scope == scope &&", "(void(scope), true) &&"),
            ("bound.receiptSerial == evidence.receiptSerial &&", ""),
            ("&& std::ranges::equal(stored.items, current.items)", ""),
            ("std::exchange(reservation._fresh, false) &&", "reservation._fresh &&"),
            ("reservation._scope == _scope &&", ""),
            ("_generation && reservation._attempt.generation == _generation;", "_generation;"),
            (" || reservation._root != evidence.root", ""),
            ("Attempt const attempt = reservation._attempt;\n"
             "        AdmissionReceipt receipt(AdmissionReceipt::Kind::Forward,",
             "Attempt const attempt{_generation, ++_ordinal};\n"
             "        AdmissionReceipt receipt(AdmissionReceipt::Kind::Forward,"),
            ("AdmissionReceipt receipt(AdmissionReceipt::Kind::Forward,",
             "AdmissionReceipt receipt(AdmissionReceipt::Kind::Recovery,"),
        ]
        for before, after in variants:
            if source.count(before) != 1:
                raise RuntimeError(f"Expected one mutation site for {before}")
            header.write_text(source.replace(before, after), encoding="utf-8")
            subprocess.run(command, check=True, timeout=90)
            result = subprocess.run([str(binary)], capture_output=True, text=True, check=False, timeout=30)
            if result.returncode != 1 or not result.stderr.startswith("custody writer line "):
                raise RuntimeError(f"Expected a fixture assertion after changing {before}. Got {result!r}")
        print(f"{len(variants)}/{len(variants)} custody writer variants rejected by runtime assertions")
