#!/usr/bin/env python3
"""
UPDATE that relocates a row to another page, with fewer frames than pages.

The handler keeps the original page pinned while the heap scans the table for
free space. If the pin is not honoured, the redirect is written into a frame
that already holds a different page and rows get corrupted.
"""

import shutil
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "sql-engine"))
from storage_server import ServerStorage  # noqa: E402

SERVER_DIR = Path(__file__).resolve().parents[1]
SERVER_BIN = SERVER_DIR / "minidbms-server"
N_ROWS = 400
NAME_LEN = 60
TARGET = 300  # lives in a middle page: the scan visits other pages before it


def serialize_row(key, name):
    data = name.encode()
    return b"\x00" + struct.pack("<i", key) + struct.pack("<H", len(data)) + data


def request(storage, header, payload=b""):
    sock = storage._connect()
    try:
        sock.sendall(header.encode() + b"\n" + payload)
        return storage._read_response(sock)
    finally:
        sock.close()


def row_id_of(resp):
    return int([l for l in resp["lines"] if l.startswith("ROW_ID")][0].split()[1])


def run_case(policy, frames):
    data_dir = tempfile.mkdtemp(prefix="minidbms_update_")
    proc = subprocess.Popen([str(SERVER_BIN), data_dir, str(frames), policy],
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    storage = ServerStorage()
    try:
        for _ in range(100):
            try:
                request(storage, "PING")
                break
            except OSError:
                time.sleep(0.05)

        request(storage, "CREATE t id:INT:4:0:1 name:VARCHAR:200:1:0")
        expected = {}
        row_ids = {}
        for key in range(1, N_ROWS + 1):
            name = f"{key:04d}".ljust(NAME_LEN, "x")
            row = serialize_row(key, name)
            row_ids[key] = row_id_of(request(storage, f"INSERT t {len(row)}", row))
            expected[key] = name

        # Longer row: does not fit in its (full) page, so it must move.
        expected[TARGET] = "moved".ljust(180, "y")
        row = serialize_row(TARGET, expected[TARGET])
        resp = request(storage, f"UPDATE t {row_ids[TARGET]} {len(row)}", row)
        if resp["status"] != "OK":
            return False, resp["err_line"]

        rows = storage.load_table("t").rows
        got = {}
        for r in rows:
            got.setdefault(r["id"], []).append(r["name"])
        wrong = [k for k in expected if got.get(k) != [expected[k]]]
        return not wrong and len(rows) == N_ROWS, f"{len(rows)} rows, wrong keys: {wrong[:5]}"
    finally:
        proc.terminate()
        proc.wait(timeout=5)
        shutil.rmtree(data_dir, ignore_errors=True)


def main():
    subprocess.run(["make"], cwd=SERVER_DIR, check=True, stdout=subprocess.DEVNULL)
    failed = 0
    for policy in ("lru", "clock", "nocache"):
        for frames in (2, 4, 64):
            ok, detail = run_case(policy, frames)
            print(f"  {'PASS' if ok else 'FAIL'}: {policy}, {frames} frames ({detail})")
            failed += not ok
    print(f"\n=== RESULT: {9 - failed} passed, {failed} failed ===")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
