#!/usr/bin/env python3

import os
import random
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

sys.path.insert(0, os.path.join(os.path.dirname(__file__), '..'))

from executor import QueryExecutor
from parser import get_parser
from planner import IndexLookupPlan, QueryPlanner
from storage_server import ServerStorage

HOST = "127.0.0.1"
PORT = 5433

ROOT_DIR = Path(__file__).resolve().parents[2]
SERVER_DIR = ROOT_DIR / "server"
SERVER_BIN = SERVER_DIR / "minidbms-server"


class IndexLookupIntegrationTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        subprocess.run(["make"], cwd=SERVER_DIR, check=True)

    def setUp(self):
        self.data_dir = tempfile.mkdtemp(prefix="minidbms_sql_index_")
        self.proc = self._start_server(self.data_dir)
        self.storage = ServerStorage(host=HOST, port=PORT)
        self.planner = QueryPlanner(schema_provider=self.storage._fetch_schema)
        self.executor = QueryExecutor(self.storage)
        self.parser = get_parser()
        self.table = f"users_{int(time.time() * 1000000)}"
        self.join_table = f"orders_{int(time.time() * 1000000)}"

    def tearDown(self):
        self._stop_server()
        shutil.rmtree(self.data_dir, ignore_errors=True)

    def _start_server(self, data_dir, frames=64, policy="lru"):
        proc = subprocess.Popen(
            [str(SERVER_BIN), data_dir, str(frames), policy],
            cwd=SERVER_DIR,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )

        deadline = time.time() + 10
        while time.time() < deadline:
            try:
                with socket.create_connection((HOST, PORT), timeout=0.2) as sock:
                    sock.sendall(b"PING\n")
                    if sock.recv(64).startswith(b"OK"):
                        return proc
            except OSError:
                pass
            time.sleep(0.1)

        proc.terminate()
        proc.wait(timeout=5)
        raise RuntimeError("server did not start in time")

    def _stop_server(self):
        if getattr(self, "proc", None) is None:
            return
        if self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait(timeout=5)
        self.proc = None

    def _restart_server(self):
        self._stop_server()
        self.proc = self._start_server(self.data_dir)
        self.storage = ServerStorage(host=HOST, port=PORT)
        self.planner = QueryPlanner(schema_provider=self.storage._fetch_schema)
        self.executor = QueryExecutor(self.storage)
        self.parser = get_parser()

    def sql(self, query):
        ast = self.parser.parse(query)
        plan = self.planner.plan(ast)
        return self.executor.execute(plan)

    def plan(self, query):
        ast = self.parser.parse(query)
        return self.planner.plan(ast)

    def create_users_table(self):
        self.sql(
            f"CREATE TABLE {self.table} "
            f"(id INT PRIMARY KEY, name VARCHAR(32), age INT)"
        )

    def create_orders_table(self):
        self.sql(
            f"CREATE TABLE {self.join_table} "
            f"(id INT PRIMARY KEY, user_id INT, total INT)"
        )

    def insert_user(self, user_id, name, age):
        return self.sql(
            f"INSERT INTO {self.table} (id, name, age) "
            f"VALUES ({user_id}, '{name}', {age})"
        )

    def insert_order(self, order_id, user_id, total):
        return self.sql(
            f"INSERT INTO {self.join_table} (id, user_id, total) "
            f"VALUES ({order_id}, {user_id}, {total})"
        )

    def test_select_where_id_returns_row(self):
        self.create_users_table()
        self.insert_user(1, "ana", 30)

        plan = self.plan(f"SELECT * FROM {self.table} WHERE id = 1")
        rows = self.executor.execute(plan)

        self.assertIsInstance(plan, IndexLookupPlan)
        self.assertEqual(rows, [{"id": 1, "name": "ana", "age": 30}])

    def test_select_where_missing_id_returns_empty(self):
        self.create_users_table()
        self.insert_user(1, "ana", 30)

        rows = self.sql(f"SELECT * FROM {self.table} WHERE id = 99")

        self.assertEqual(rows, [])

    def test_select_where_id_uses_index(self):
        self.create_users_table()
        for i in range(1, 1501):
            self.insert_user(i, f"user{i:04d}_abcdefghijklmno", 20 + (i % 10))

        plan = self.plan(f"SELECT * FROM {self.table} WHERE id = 1500")
        self.assertIsInstance(plan, IndexLookupPlan)

        self._restart_server()
        self.storage.reset_metrics()
        row_id = self.storage.index_lookup(self.table, 1500)
        index_metrics = self.storage.get_metrics()

        self._restart_server()
        self.storage.reset_metrics()
        scanned_rows = self.sql(f"SELECT * FROM {self.table}")
        scan_metrics = self.storage.get_metrics()

        self.assertIsNotNone(row_id)
        self.assertEqual(len(scanned_rows), 1500)
        self.assertLess(index_metrics.get("misses", 0), scan_metrics.get("misses", 0))

    def test_duplicate_pk_insert_raises_error(self):
        self.create_users_table()
        self.insert_user(1, "ana", 30)

        with self.assertRaises(RuntimeError):
            self.insert_user(1, "bea", 31)

    def test_select_without_where_uses_full_scan(self):
        self.create_users_table()
        self.insert_user(1, "ana", 30)
        self.insert_user(2, "bea", 31)

        plan = self.plan(f"SELECT * FROM {self.table}")
        rows = self.executor.execute(plan)

        self.assertNotIsInstance(plan, IndexLookupPlan)
        self.assertEqual(len(rows), 2)

    def test_select_where_non_pk_column_falls_back_to_full_scan(self):
        self.create_users_table()
        self.insert_user(1, "ana", 30)
        self.insert_user(2, "bea", 31)

        plan = self.plan(f"SELECT * FROM {self.table} WHERE age = 31")
        rows = self.executor.execute(plan)

        self.assertNotIsInstance(plan, IndexLookupPlan)
        self.assertEqual(rows, [{"id": 2, "name": "bea", "age": 31}])

    def test_select_with_join_falls_back_to_full_scan(self):
        self.create_users_table()
        self.create_orders_table()
        self.insert_user(1, "ana", 30)
        self.insert_order(10, 1, 99)

        plan = self.plan(
            f"SELECT {self.table}.id, {self.join_table}.total "
            f"FROM {self.table} JOIN {self.join_table} "
            f"ON {self.table}.id = {self.join_table}.user_id "
            f"WHERE {self.table}.age = 30"
        )
        rows = self.executor.execute(plan)

        self.assertNotIsInstance(plan, IndexLookupPlan)
        self.assertEqual(rows, [{f"{self.table}.id": 10, f"{self.join_table}.total": 99}])

    def references(self, query):
        self.storage.reset_metrics()
        rows = self.sql(query)
        with self.storage._connect() as sock:
            self.storage._send(sock, "PING")
            metrics = self.storage._read_response(sock)["metrics"]
        return rows, metrics["hits"] + metrics["misses"]

    def test_select_where_id_reads_only_the_path_to_the_row(self):
        self.create_users_table()
        for i in range(1, 1501):
            self.insert_user(i, f"user{i:04d}_abcdefghijklmno", 20)

        rows, by_index = self.references(f"SELECT * FROM {self.table} WHERE id = 1500")
        _, by_scan = self.references(f"SELECT * FROM {self.table} WHERE age = 20")

        height = self.storage.btree_dump(self.table)["height"]
        self.assertEqual(rows[0]["id"], 1500)
        self.assertEqual(by_index, height + 1)  # tree levels + one data page
        self.assertGreater(by_scan, by_index)

    def test_row_moved_by_update_is_still_found(self):
        self.create_users_table()
        for i in range(1, 501):
            self.insert_user(i, "a", 20)

        for name in ("medium_name", "a_much_longer_name_than_before"):
            self.sql(f"UPDATE {self.table} SET name = '{name}' WHERE id = 5")
            rows = self.sql(f"SELECT * FROM {self.table} WHERE id = 5")
            self.assertEqual(rows, [{"id": 5, "name": name, "age": 20}])

    def test_update_of_primary_key_updates_the_index(self):
        self.create_users_table()
        self.insert_user(1, "ana", 30)
        self.sql(f"UPDATE {self.table} SET id = 7 WHERE id = 1")

        self.assertEqual(self.sql(f"SELECT * FROM {self.table} WHERE id = 1"), [])
        self.assertEqual(self.sql(f"SELECT * FROM {self.table} WHERE id = 7"),
                         [{"id": 7, "name": "ana", "age": 30}])
        self.insert_user(1, "new", 31)  # the old key is free again

    def test_update_to_existing_primary_key_is_rejected(self):
        self.create_users_table()
        self.insert_user(1, "ana", 30)
        self.insert_user(2, "bea", 31)

        with self.assertRaises(RuntimeError):
            self.sql(f"UPDATE {self.table} SET id = 2 WHERE id = 1")
        self.assertEqual(self.sql(f"SELECT * FROM {self.table} WHERE id = 1"),
                         [{"id": 1, "name": "ana", "age": 30}])

    def test_id_column_that_is_not_the_primary_key(self):
        self.sql(f"CREATE TABLE {self.table} (id INT, code INT PRIMARY KEY)")
        self.sql(f"INSERT INTO {self.table} VALUES (5, 100)")
        self.sql(f"INSERT INTO {self.table} VALUES (9, 5)")

        self.assertNotIsInstance(
            self.plan(f"SELECT * FROM {self.table} WHERE id = 5"), IndexLookupPlan)
        self.assertEqual(self.sql(f"SELECT * FROM {self.table} WHERE id = 5"),
                         [{"id": 5, "code": 100}])
        self.assertIsInstance(
            self.plan(f"SELECT * FROM {self.table} WHERE code = 5"), IndexLookupPlan)

    def test_get_missing_rows(self):
        self.create_users_table()
        self.insert_user(1, "ana", 30)
        for row_id in (0, -1, 1, 65536 + 999, 99 * 65536):
            self.assertIsNone(self.storage.get_row(self.table, row_id))

    def test_random_operations_match_a_dict(self):
        self._stop_server()
        for frames, policy in ((2, "lru"), (3, "clock"), (4, "nocache"), (64, "lru")):
            with self.subTest(frames=frames, policy=policy):
                self.proc = self._start_server(self.data_dir, frames, policy)
                self.table = f"r_{policy}_{frames}"
                self.create_users_table()
                rng = random.Random(1)
                model = {}
                for step in range(1500):
                    key, name = rng.randrange(400), "x" * rng.randrange(1, 32)
                    op = rng.choice(("insert", "insert", "update", "rekey", "delete"))
                    if op == "insert" and key not in model:
                        self.insert_user(key, name, step)
                        model[key] = (name, step)
                    elif op == "update" and key in model:
                        self.sql(f"UPDATE {self.table} SET name = '{name}' WHERE id = {key}")
                        model[key] = (name, model[key][1])
                    elif op == "rekey" and key in model:
                        new = rng.randrange(400)
                        query = f"UPDATE {self.table} SET id = {new} WHERE id = {key}"
                        if new in model and new != key:
                            with self.assertRaises(RuntimeError):
                                self.sql(query)
                        else:
                            self.sql(query)
                            model[new] = model.pop(key)
                    elif op == "delete" and key in model:
                        self.sql(f"DELETE FROM {self.table} WHERE id = {key}")
                        del model[key]

                scanned = {r["id"]: (r["name"], r["age"])
                           for r in self.sql(f"SELECT * FROM {self.table}")}
                self.assertEqual(scanned, model)
                for key in range(400):
                    rows = self.sql(f"SELECT * FROM {self.table} WHERE id = {key}")
                    found = [(r["name"], r["age"]) for r in rows]
                    self.assertEqual(found, [model[key]] if key in model else [])
                self._stop_server()

    def test_delete_then_select_where_id_returns_empty(self):
        self.create_users_table()
        self.insert_user(1, "ana", 30)

        self.sql(f"DELETE FROM {self.table} WHERE id = 1")
        rows = self.sql(f"SELECT * FROM {self.table} WHERE id = 1")

        self.assertEqual(rows, [])


if __name__ == "__main__":
    unittest.main()
