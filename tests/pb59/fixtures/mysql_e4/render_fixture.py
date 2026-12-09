"""Render the PB59 E4 SQL fixture for a fresh disposable MySQL instance."""

from pathlib import Path


HERE = Path(__file__).resolve().parent
OPERATIONS = (
    ("e4_record_marker", 1, "pb59_e4_marker_definer", "pb59_e4_marker_worker"),
    ("e4_clear_restart", 2, "pb59_e4_clear_definer", "pb59_e4_clear_worker"),
)


def render():
    schema = (HERE / "schema.sql.in").read_text(encoding="utf-8")
    template = (HERE / "operation.sql.in").read_text(encoding="utf-8")
    statements = [schema]
    for operation, purpose, definer, worker in OPERATIONS:
        statements.append(template.replace("@OPERATION@", operation).replace("@PURPOSE@", str(purpose))
                          .replace("@DEFINER@", definer).replace("@WORKER@", worker))
    return "\n".join(statements)


if __name__ == "__main__":
    print(render(), end="")
