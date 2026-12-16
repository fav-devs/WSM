#!/usr/bin/env python3
"""Creates a TCC.db with the access table as macOS 14-26 ships it (used by test-grants.sh).
    python3 -I make_tcc_db.py <path> [--future]
--future adds an unknown NOT NULL column without a default, which wsm-grants.sh must refuse."""
import sqlite3
import sys

SCHEMA = """CREATE TABLE access (service TEXT NOT NULL, client TEXT NOT NULL, client_type INTEGER NOT NULL,
 auth_value INTEGER NOT NULL, auth_reason INTEGER NOT NULL, auth_version INTEGER NOT NULL, csreq BLOB,
 policy_id INTEGER, indirect_object_identifier_type INTEGER,
 indirect_object_identifier TEXT NOT NULL DEFAULT 'UNUSED', indirect_object_code_identity BLOB, flags INTEGER,
 last_modified INTEGER NOT NULL DEFAULT (CAST(strftime('%s','now') AS INTEGER)), pid INTEGER, pid_version INTEGER,
 boot_uuid TEXT NOT NULL DEFAULT 'UNUSED', last_reminded INTEGER NOT NULL DEFAULT 0 {extra},
 PRIMARY KEY (service, client, client_type, indirect_object_identifier))"""


def main():
    path = sys.argv[1]
    extra = ", future_required TEXT NOT NULL" if "--future" in sys.argv else ""
    con = sqlite3.connect(path)
    con.execute("PRAGMA journal_mode=WAL")
    con.execute("CREATE TABLE admin (key TEXT PRIMARY KEY NOT NULL, value INTEGER NOT NULL)")
    con.execute("INSERT INTO admin VALUES ('version', 30)")
    con.execute(SCHEMA.format(extra=extra))
    if not extra:
        # An unrelated grant made by the user, which must survive every operation.
        con.execute("INSERT INTO access (service, client, client_type, auth_value, auth_reason, auth_version) "
                    "VALUES ('kTCCServiceScreenCapture', 'com.apple.Terminal', 0, 2, 3, 1)")
    con.commit()
    con.close()


if __name__ == "__main__":
    main()
