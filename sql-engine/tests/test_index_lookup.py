#!/usr/bin/env python3

import os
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

    def _start_server(self, data_dir):
        proc = subprocess.Popen(
            [str(SERVER_BIN), data_dir, "64", "lru"],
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

    def test_delete_then_select_where_id_returns_empty(self):
        self.create_users_table()
        self.insert_user(1, "ana", 30)

        self.sql(f"DELETE FROM {self.table} WHERE id = 1")
        rows = self.sql(f"SELECT * FROM {self.table} WHERE id = 1")

        self.assertEqual(rows, [])


if __name__ == "__main__":
    unittest.main()
