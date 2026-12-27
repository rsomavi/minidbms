import re
import sys
import threading
import time
import tkinter as tk
from tkinter import messagebox, ttk

from matplotlib.backends.backend_tkagg import FigureCanvasTkAgg
from matplotlib.figure import Figure
from matplotlib.patches import FancyBboxPatch

from app.config.constants import REPO_ROOT
from app.config.theme import COLORS

SQL_ENGINE_DIR = REPO_ROOT / "sql-engine"
if str(SQL_ENGINE_DIR) not in sys.path:
    sys.path.insert(0, str(SQL_ENGINE_DIR))

from workload_generator import WorkloadGenerator  # type: ignore  # noqa: E402


class BTreeVisualizerFrame(tk.Frame):
    BTREE_TABLE = "btree_demo"
    INTERNAL_FILL = "#1e3a5f"
    LEAF_FILL = "#0d4a52"
    NODE_BORDER = "#304461"
    NODE_BORDER_ACTIVE = "#55d3ff"
    NODE_BORDER_SPLIT = "#ffb54a"
    EDGE_COLOR = "#304461"
    LEAF_ARROW = "#35d08a"
    TEXT_COLOR = "#e7eefc"
    BG_COLOR = "#111d34"

    def __init__(self, master, get_query_service, get_storage, is_server_available):
        super().__init__(
            master,
            bg=COLORS["panel"],
            highlightthickness=1,
            highlightbackground=COLORS["border"],
            highlightcolor=COLORS["border"],
            bd=0,
        )
        self.get_query_service = get_query_service
        self.get_storage = get_storage
        self.is_server_available = is_server_available

        self.mode_var = tk.StringVar(value="manual")
        self.count_var = tk.StringVar(value="200")
        self.distribution_var = tk.StringVar(value="Sequential")
        self.start_id_var = tk.StringVar(value="1")
        self.id_range_var = tk.StringVar(value="1 - 10000")
        self.seed_var = tk.StringVar(value="42")
        self.speed_var = tk.DoubleVar(value=10.0)
        self.speed_label_var = tk.StringVar(value="10 inserts/s")
        self.info_var = tk.StringVar(value="Table: -  |  Height: 0  |  Entries: 0  |  Nodes: 0")
        self._detail_page_id_var = tk.StringVar(value="-")
        self._detail_type_var = tk.StringVar(value="-")
        self._detail_level_var = tk.StringVar(value="-")
        self._detail_n_keys_var = tk.StringVar(value="-")
        self._detail_keys_var = tk.StringVar(value="-")
        self._detail_row_ids_var = tk.StringVar(value="-")
        self._detail_next_leaf_var = tk.StringVar(value="-")
        self._speed_value = 10

        self._pending_inserts: list[str] = []
        self._stop_event = threading.Event()
        self._worker: threading.Thread | None = None
        self._tree_data: dict | None = None
        self._prev_nodes: list[dict] = []
        self._current_table = ""
        self._highlight_pages = set()
        self._split_pages = set()
        self._clear_job = None
        self._node_rects: dict[int, tuple[float, float, float, float]] = {}

        self.columnconfigure(0, weight=0, minsize=320)
        self.columnconfigure(1, weight=1)
        self.rowconfigure(0, weight=1)

        self._build_left_panel()
        self._build_right_panel()
        self._toggle_mode()
        self._toggle_distribution_fields()
        self.refresh_tables()
        self._redraw()

    def refresh_tables(self):
        if self.is_server_available():
            self._ensure_table()

    def clear_visualization(self):
        self._tree_data = None
        self._prev_nodes = []
        self._current_table = ""
        self._highlight_pages.clear()
        self._split_pages.clear()
        self.info_var.set("Table: -  |  Height: 0  |  Entries: 0  |  Nodes: 0")
        self._reset_node_detail()
        self._redraw()

    def _build_left_panel(self):
        left = tk.Frame(self, bg=COLORS["panel"], padx=12, pady=12)
        left.grid(row=0, column=0, sticky="ns")
        left.grid_propagate(False)
        left.configure(width=320)
        left.columnconfigure(0, weight=1)
        left.rowconfigure(6, weight=1)

        ttk.Label(left, text="Insert Runner", style="Heading.TLabel").grid(row=0, column=0, sticky="w")

        mode_row = tk.Frame(left, bg=COLORS["panel"])
        mode_row.grid(row=1, column=0, sticky="ew", pady=(12, 10))
        ttk.Radiobutton(mode_row, text="Manual", value="manual", variable=self.mode_var, command=self._toggle_mode).pack(
            side="left"
        )
        ttk.Radiobutton(
            mode_row, text="Generator", value="generator", variable=self.mode_var, command=self._toggle_mode
        ).pack(side="left", padx=(14, 0))

        self.manual_panel = tk.Frame(left, bg=COLORS["panel"])
        self.manual_panel.grid(row=2, column=0, sticky="nsew")
        self.manual_panel.columnconfigure(0, weight=1)
        self.manual_panel.rowconfigure(1, weight=1)

        tk.Label(
            self.manual_panel,
            text="SQL (one INSERT per line)",
            bg=COLORS["panel"],
            fg=COLORS["text"],
            anchor="w",
            font=("TkDefaultFont", 10, "bold"),
        ).grid(row=0, column=0, sticky="w", pady=(0, 6))

        manual_wrap = tk.Frame(
            self.manual_panel,
            bg=COLORS["panel_alt"],
            highlightthickness=1,
            highlightbackground=COLORS["border"],
            highlightcolor=COLORS["border"],
            bd=0,
        )
        manual_wrap.grid(row=1, column=0, sticky="nsew")
        manual_wrap.columnconfigure(0, weight=1)
        manual_wrap.rowconfigure(0, weight=1)

        self.manual_text = tk.Text(
            manual_wrap,
            height=10,
            wrap="none",
            font=("TkFixedFont", 10),
            bg=COLORS["panel_alt"],
            fg=COLORS["text"],
            insertbackground=COLORS["accent"],
            highlightthickness=0,
            relief="flat",
            padx=10,
            pady=10,
        )
        self.manual_text.grid(row=0, column=0, sticky="nsew")

        self.generator_panel = tk.Frame(left, bg=COLORS["panel"])
        self.generator_panel.grid(row=2, column=0, sticky="ew")
        self.generator_panel.columnconfigure(1, weight=1)

        self._build_generator_controls()

        speed_row = tk.Frame(left, bg=COLORS["panel"])
        speed_row.grid(row=3, column=0, sticky="ew", pady=(12, 10))
        speed_row.columnconfigure(0, weight=1)

        ttk.Scale(speed_row, from_=1, to=500, variable=self.speed_var, orient="horizontal", command=self._on_speed_changed).grid(
            row=0, column=0, sticky="ew"
        )
        tk.Label(speed_row, textvariable=self.speed_label_var, bg=COLORS["panel"], fg=COLORS["text"]).grid(
            row=1, column=0, sticky="e", pady=(4, 0)
        )

        button_row = tk.Frame(left, bg=COLORS["panel"])
        button_row.grid(row=4, column=0, sticky="ew")
        button_row.columnconfigure(0, weight=1)
        button_row.columnconfigure(1, weight=1)

        self.run_button = ttk.Button(button_row, text="Run \u25b6", style="Primary.TButton", command=self._start_run)
        self.run_button.grid(row=0, column=0, sticky="ew", padx=(0, 6))

        self.stop_button = ttk.Button(button_row, text="Stop \u25a0", style="Danger.TButton", command=self._stop_run)
        self.stop_button.grid(row=0, column=1, sticky="ew")
        self.stop_button.configure(state="disabled")

        ttk.Separator(left, orient="horizontal").grid(row=5, column=0, sticky="ew", pady=12)

        log_panel = tk.Frame(left, bg=COLORS["panel"])
        log_panel.grid(row=6, column=0, sticky="nsew")
        log_panel.columnconfigure(0, weight=1)
        log_panel.rowconfigure(1, weight=1)

        tk.Label(
            log_panel,
            text="Query Log",
            bg=COLORS["panel"],
            fg=COLORS["text"],
            anchor="w",
            font=("TkDefaultFont", 10, "bold"),
        ).grid(row=0, column=0, sticky="w", pady=(0, 6))

        log_wrap = tk.Frame(
            log_panel,
            bg=COLORS["panel_alt"],
            highlightthickness=1,
            highlightbackground=COLORS["border"],
            highlightcolor=COLORS["border"],
            bd=0,
        )
        log_wrap.grid(row=1, column=0, sticky="nsew")
        log_wrap.columnconfigure(0, weight=1)
        log_wrap.rowconfigure(0, weight=1)

        self.log_text = tk.Text(
            log_wrap,
            wrap="none",
            state="disabled",
            font=("TkFixedFont", 9),
            bg=COLORS["panel_alt"],
            fg=COLORS["text"],
            insertbackground=COLORS["accent"],
            highlightthickness=0,
            relief="flat",
            padx=10,
            pady=10,
        )
        self.log_text.grid(row=0, column=0, sticky="nsew")
        self.log_text.tag_configure("success", foreground=COLORS["text"])
        self.log_text.tag_configure("error", foreground=COLORS["danger"])

    def _build_generator_controls(self):
        self._add_generator_row(0, "Count:")
        ttk.Entry(self.generator_panel, textvariable=self.count_var, style="Dashboard.TEntry").grid(
            row=0, column=1, sticky="ew", pady=(0, 6)
        )

        self._add_generator_row(1, "Distribution:")
        distribution = ttk.Combobox(
            self.generator_panel,
            textvariable=self.distribution_var,
            values=["Sequential", "Uniform Random"],
            state="readonly",
            style="Dashboard.TCombobox",
        )
        distribution.grid(row=1, column=1, sticky="ew", pady=(0, 6))
        distribution.bind("<<ComboboxSelected>>", lambda _event: self._toggle_distribution_fields())

        self.start_label = tk.Label(self.generator_panel, text="Start ID:", bg=COLORS["panel"], fg=COLORS["text"])
        self.start_label.grid(row=2, column=0, sticky="w", pady=(0, 6))
        self.start_entry = ttk.Entry(self.generator_panel, textvariable=self.start_id_var, style="Dashboard.TEntry")
        self.start_entry.grid(row=2, column=1, sticky="ew", pady=(0, 6))

        self.range_label = tk.Label(self.generator_panel, text="ID Range:", bg=COLORS["panel"], fg=COLORS["text"])
        self.range_label.grid(row=3, column=0, sticky="w", pady=(0, 6))
        self.range_entry = ttk.Entry(self.generator_panel, textvariable=self.id_range_var, style="Dashboard.TEntry")
        self.range_entry.grid(row=3, column=1, sticky="ew", pady=(0, 6))

        self.seed_label = tk.Label(self.generator_panel, text="Seed:", bg=COLORS["panel"], fg=COLORS["text"])
        self.seed_label.grid(row=4, column=0, sticky="w", pady=(0, 6))
        self.seed_entry = ttk.Entry(self.generator_panel, textvariable=self.seed_var, style="Dashboard.TEntry")
        self.seed_entry.grid(row=4, column=1, sticky="ew", pady=(0, 6))

    def _add_generator_row(self, row: int, label: str):
        tk.Label(self.generator_panel, text=label, bg=COLORS["panel"], fg=COLORS["text"]).grid(
            row=row, column=0, sticky="w", pady=(0, 6), padx=(0, 8)
        )

    def _build_right_panel(self):
        right = tk.Frame(self, bg=COLORS["panel"], padx=12, pady=12)
        right.grid(row=0, column=1, sticky="nsew")
        right.columnconfigure(0, weight=1)
        right.rowconfigure(1, weight=1)
        right.rowconfigure(2, weight=0)

        header = tk.Frame(right, bg=COLORS["panel"])
        header.grid(row=0, column=0, sticky="ew", pady=(0, 10))
        header.columnconfigure(1, weight=1)

        ttk.Label(header, text="B+ Tree", style="Heading.TLabel").grid(row=0, column=0, sticky="w")
        tk.Label(
            header,
            textvariable=self.info_var,
            bg=COLORS["panel"],
            fg=COLORS["text"],
            anchor="w",
            font=("TkDefaultFont", 10, "bold"),
        ).grid(row=0, column=1, sticky="w", padx=(12, 12))
        ttk.Button(header, text="Reset", style="Danger.TButton", command=self._reset_table).grid(
            row=0, column=2, sticky="e"
        )

        canvas_card = tk.Frame(
            right,
            bg=self.BG_COLOR,
            highlightthickness=1,
            highlightbackground=COLORS["border"],
            highlightcolor=COLORS["border"],
            bd=0,
        )
        canvas_card.grid(row=1, column=0, sticky="nsew")
        canvas_card.columnconfigure(0, weight=1)
        canvas_card.rowconfigure(0, weight=1)

        self.figure = Figure(figsize=(8.2, 5.8), dpi=100)
        self.figure.patch.set_facecolor(self.BG_COLOR)
        self.axes = self.figure.add_subplot(111)
        self.canvas = FigureCanvasTkAgg(self.figure, master=canvas_card)
        self.canvas.get_tk_widget().grid(row=0, column=0, sticky="nsew")
        self.canvas.mpl_connect("button_press_event", self._on_canvas_click)

        detail_panel = tk.Frame(right, bg=COLORS["panel_soft"], padx=12, pady=10, height=160)
        detail_panel.grid(row=2, column=0, sticky="ew", pady=(10, 0))
        detail_panel.grid_propagate(False)
        detail_panel.columnconfigure(0, weight=1)
        detail_panel.columnconfigure(1, weight=1)

        self.detail_placeholder = tk.Label(
            detail_panel,
            text="Click a node to inspect",
            bg=COLORS["panel_soft"],
            fg=COLORS["text_muted"],
            anchor="center",
            font=("TkDefaultFont", 10, "bold"),
        )
        self.detail_placeholder.place(relx=0.5, rely=0.5, anchor="center")

        self.detail_content = tk.Frame(detail_panel, bg=COLORS["panel_soft"])
        self.detail_content.grid(row=0, column=0, columnspan=2, sticky="nsew")
        self.detail_content.columnconfigure(1, weight=1)
        self.detail_content.columnconfigure(3, weight=1)

        self._add_detail_field(self.detail_content, 0, 0, "Page ID:", self._detail_page_id_var)
        self._add_detail_field(self.detail_content, 0, 2, "Type:", self._detail_type_var)
        self._add_detail_field(self.detail_content, 1, 0, "Level:", self._detail_level_var)
        self._add_detail_field(self.detail_content, 1, 2, "N Keys:", self._detail_n_keys_var)
        self._add_detail_field(self.detail_content, 2, 0, "Keys:", self._detail_keys_var, wraplength=320)
        self._add_detail_field(self.detail_content, 3, 0, "Row IDs:", self._detail_row_ids_var, wraplength=320)
        self._add_detail_field(self.detail_content, 3, 2, "Next Leaf:", self._detail_next_leaf_var)
        self.detail_content.grid_remove()

    def _add_detail_field(self, parent, row, column, label, variable, wraplength=180):
        tk.Label(
            parent,
            text=label,
            bg=COLORS["panel_soft"],
            fg=COLORS["text_muted"],
            anchor="nw",
            font=("TkDefaultFont", 10, "bold"),
        ).grid(row=row, column=column, sticky="nw", padx=(0, 8), pady=(0, 6))
        tk.Label(
            parent,
            textvariable=variable,
            bg=COLORS["panel_soft"],
            fg=COLORS["text"],
            anchor="nw",
            justify="left",
            wraplength=wraplength,
        ).grid(row=row, column=column + 1, sticky="new", pady=(0, 6))

    def _toggle_mode(self):
        if self.mode_var.get() == "manual":
            self.manual_panel.grid()
            self.generator_panel.grid_remove()
        else:
            self.generator_panel.grid()
            self.manual_panel.grid_remove()

    def _toggle_distribution_fields(self):
        sequential = self.distribution_var.get() == "Sequential"

        if sequential:
            self.start_label.grid()
            self.start_entry.grid()
            self.range_label.grid_remove()
            self.range_entry.grid_remove()
            self.seed_label.grid_remove()
            self.seed_entry.grid_remove()
        else:
            self.start_label.grid_remove()
            self.start_entry.grid_remove()
            self.range_label.grid()
            self.range_entry.grid()
            self.seed_label.grid()
            self.seed_entry.grid()

    def _on_speed_changed(self, _value=None):
        self._speed_value = max(1, int(round(self.speed_var.get())))
        self.speed_label_var.set(f"{self._speed_value} inserts/s")

    def _start_run(self):
        if not self.is_server_available():
            messagebox.showwarning("Server not running", "Start the server first.")
            return

        try:
            self._ensure_table()
            self._pending_inserts = self._collect_inserts()
        except Exception as exc:
            messagebox.showerror("Invalid workload", str(exc))
            return

        if not self._pending_inserts:
            messagebox.showwarning("No inserts", "Provide at least one INSERT statement.")
            return

        self._stop_event.clear()
        self.run_button.configure(state="disabled")
        self.stop_button.configure(state="normal")
        self._worker = threading.Thread(target=self._run_loop, daemon=True)
        self._worker.start()

    def _stop_run(self):
        self._stop_event.set()
        self.run_button.configure(state="normal")
        self.stop_button.configure(state="disabled")

    def _ensure_table(self):
        try:
            query_service = self.get_query_service()
            result = query_service.execute(
                f"CREATE TABLE {self.BTREE_TABLE} (id INT PRIMARY KEY, name VARCHAR(32))"
            )
            if result.error and "already exists" not in result.error.lower():
                raise RuntimeError(result.error)
        except Exception:
            return
        self._current_table = self.BTREE_TABLE

    def _collect_inserts(self) -> list[str]:
        if self.mode_var.get() == "manual":
            return [
                self._normalize_insert_table(sql)
                for sql in WorkloadGenerator.manual_inserts(self.manual_text.get("1.0", "end"))
            ]

        count = int(self.count_var.get().strip())
        schema = self.get_storage()._fetch_schema(self.BTREE_TABLE)
        columns = [f"{column['name']} {column['type']}" for column in schema]

        if self.distribution_var.get() == "Sequential":
            start = int(self.start_id_var.get().strip())
            return WorkloadGenerator.sequential_inserts(self.BTREE_TABLE, columns, start, count)

        range_text = self.id_range_var.get().strip()
        match = re.match(r"^\s*(-?\d+)\s*-\s*(-?\d+)\s*$", range_text)
        if not match:
            raise ValueError("ID Range must look like: 1 - 10000")

        seed = int(self.seed_var.get().strip())
        return WorkloadGenerator.uniform_inserts(
            self.BTREE_TABLE,
            columns,
            count,
            (int(match.group(1)), int(match.group(2))),
            seed=seed,
        )

    def _normalize_insert_table(self, sql: str) -> str:
        return re.sub(
            r"(INSERT\s+INTO\s+)([A-Za-z_][A-Za-z0-9_]*)",
            rf"\1{self.BTREE_TABLE}",
            sql,
            count=1,
            flags=re.IGNORECASE,
        )

    def _run_loop(self):
        while not self._stop_event.is_set() and self._pending_inserts:
            sql = self._pending_inserts.pop(0)
            inserted_row_id = None

            try:
                inserted_row_id = self._execute_insert(sql)
                self.after(0, lambda query=sql: self._log_query(query, success=True))
            except RuntimeError as exc:
                self.after(0, lambda query=sql, error=str(exc): self._log_query(query, success=False, error=error))

            prev_nodes = self._tree_data.get("n_nodes", 0) if self._tree_data else 0
            if inserted_row_id is not None and self._current_table:
                try:
                    tree_data = self.get_storage().btree_dump(self._current_table)
                    self._update_highlights(tree_data, prev_nodes, inserted_row_id)
                    self._tree_data = tree_data
                    self._prev_nodes = tree_data["nodes"][:]
                except RuntimeError:
                    pass

            self.after(0, self._redraw)
            self.after(0, self._schedule_clear_highlights)
            time.sleep(1.0 / self._speed_value)

        self.after(0, self._finish_run)

    def _finish_run(self):
        self.run_button.configure(state="normal")
        self.stop_button.configure(state="disabled")

    def _execute_insert(self, sql: str) -> int | None:
        match = re.search(r"INSERT\s+INTO\s+([A-Za-z_][A-Za-z0-9_]*)", sql, re.IGNORECASE)
        if match:
            self._current_table = match.group(1)

        result = self.get_query_service().execute(sql)
        if result.error:
            raise RuntimeError(result.error)

        if result.rows and "row_id" in result.rows[0]:
            return int(result.rows[0]["row_id"])
        return None

    def _update_highlights(self, tree_data: dict, prev_nodes: int, inserted_row_id: int):
        self._highlight_pages = set()
        self._split_pages = set()

        if tree_data.get("n_nodes", 0) > prev_nodes:
            old_ids = {node["page_id"] for node in self._prev_nodes}
            new_ids = {node["page_id"] for node in tree_data["nodes"]}
            self._split_pages = new_ids - old_ids

        for node in tree_data["nodes"]:
            if node["type"] == "LEAF" and inserted_row_id in node.get("row_ids", []):
                self._highlight_pages.add(node["page_id"])
                break

    def _schedule_clear_highlights(self):
        if self._clear_job is not None:
            self.after_cancel(self._clear_job)
        self._clear_job = self.after(600, self._clear_highlights)

    def _clear_highlights(self):
        self._highlight_pages.clear()
        self._split_pages.clear()
        self._clear_job = None
        self._redraw()

    def _log_query(self, sql: str, success: bool, error: str = ""):
        prefix = "\u2713" if success else "\u2717"
        message = f"{prefix} {sql}"
        if not success and error:
            message += f" \u2014 {error}"

        self.log_text.configure(state="normal")
        self.log_text.insert("end", message + "\n", "success" if success else "error")

        while int(self.log_text.index("end-1c").split(".")[0]) > 500:
            self.log_text.delete("1.0", "2.0")

        self.log_text.see("end")
        self.log_text.configure(state="disabled")

    def _reset_table(self):
        if not messagebox.askyesno("Drop table", "Drop table and start over?"):
            return

        try:
            dropped = self.get_storage().drop_table(self.BTREE_TABLE)
        except Exception as exc:
            messagebox.showerror("Drop table failed", str(exc))
            return

        if not dropped:
            self._ensure_table()
        else:
            self._ensure_table()

        self.clear_visualization()
        self._current_table = self.BTREE_TABLE
        self.log_text.configure(state="normal")
        self.log_text.delete("1.0", "end")
        self.log_text.configure(state="disabled")

    def _reset_node_detail(self):
        self._detail_page_id_var.set("-")
        self._detail_type_var.set("-")
        self._detail_level_var.set("-")
        self._detail_n_keys_var.set("-")
        self._detail_keys_var.set("-")
        self._detail_row_ids_var.set("-")
        self._detail_next_leaf_var.set("-")
        if hasattr(self, "detail_content"):
            self.detail_content.grid_remove()
        if hasattr(self, "detail_placeholder"):
            self.detail_placeholder.place(relx=0.5, rely=0.5, anchor="center")

    def _show_node_detail(self, node: dict):
        self._detail_page_id_var.set(str(node["page_id"]))
        self._detail_type_var.set(node["type"])
        self._detail_level_var.set(str(node["level"]))
        self._detail_n_keys_var.set(str(node["n_keys"]))
        keys_str = ", ".join(str(k) for k in node["keys"])
        self._detail_keys_var.set(keys_str if keys_str else "-")
        if node["type"] == "LEAF":
            row_ids_str = ", ".join(str(r) for r in node["row_ids"][:10])
            if len(node["row_ids"]) > 10:
                row_ids_str += f" ... (+{len(node['row_ids']) - 10} more)"
            self._detail_row_ids_var.set(row_ids_str if row_ids_str else "-")
            self._detail_next_leaf_var.set(str(node["next_leaf"]))
        else:
            self._detail_row_ids_var.set("-")
            self._detail_next_leaf_var.set("-")

        self.detail_placeholder.place_forget()
        self.detail_content.grid()

    def _on_canvas_click(self, event):
        if event.inaxes is None or self._tree_data is None:
            return
        cx, cy = event.xdata, event.ydata
        for page_id, (nx, ny, nw, nh) in self._node_rects.items():
            if abs(cx - nx) <= nw / 2 and abs(cy - ny) <= nh / 2:
                node = next(
                    (n for n in self._tree_data["nodes"] if n["page_id"] == page_id),
                    None,
                )
                if node:
                    self.after(0, lambda n=node: self._show_node_detail(n))
                return

    def _redraw(self):
        self.axes.clear()
        self.axes.set_facecolor(self.BG_COLOR)
        self.axes.axis("off")
        self._node_rects = {}

        tree_data = self._tree_data or {}
        nodes = tree_data.get("nodes", [])
        if not nodes:
            self.info_var.set("Table: -  |  Height: 0  |  Entries: 0  |  Nodes: 0")
            self.axes.text(
                0.5,
                0.5,
                "Run inserts to visualize the B+ tree",
                color=self.TEXT_COLOR,
                ha="center",
                va="center",
                fontsize=14,
                transform=self.axes.transAxes,
            )
            self.canvas.draw_idle()
            return

        self.info_var.set(
            f"Table: {tree_data.get('table', '-')}  |  Height: {tree_data.get('height', 0)}  |  "
            f"Entries: {tree_data.get('n_entries', 0)}  |  Nodes: {tree_data.get('n_nodes', len(nodes))}"
        )

        positions, vertical_gap = self._layout_nodes(nodes)
        node_specs = {node["page_id"]: self._node_spec(node) for node in nodes}
        max_node_width = max(spec["width"] for spec in node_specs.values())
        fontsize = max(6, min(10, 10 - len(nodes) // 20))

        for node in nodes:
            if node["type"] != "INTERNAL":
                continue
            parent_x, parent_y = positions[node["page_id"]]
            for child_page in node.get("children", []):
                if child_page not in positions:
                    continue
                child_x, child_y = positions[child_page]
                self.axes.annotate(
                    "",
                    xy=(child_x, child_y + 0.32),
                    xytext=(parent_x, parent_y - 0.32),
                    arrowprops=dict(arrowstyle="->", color=self.EDGE_COLOR, lw=1.2),
                )

        leaf_level = max(node["level"] for node in nodes)
        for node in nodes:
            if node["type"] != "LEAF" or node.get("next_leaf", -1) == -1:
                continue
            if node["next_leaf"] not in positions:
                continue
            x1, y1 = positions[node["page_id"]]
            x2, _ = positions[node["next_leaf"]]
            self.axes.annotate(
                "",
                xy=(x2 - node_specs[node["next_leaf"]]["width"] / 2 + 0.1, -leaf_level * vertical_gap - 0.5),
                xytext=(x1 + 0.9, y1 - 0.5),
                arrowprops=dict(arrowstyle="->", color=self.LEAF_ARROW, lw=1.2, linestyle="--"),
            )

        for node in nodes:
            x, y = positions[node["page_id"]]
            spec = node_specs[node["page_id"]]
            width = spec["width"]
            height = 0.6 if node["type"] == "INTERNAL" else 0.7
            fill = self.INTERNAL_FILL if node["type"] == "INTERNAL" else self.LEAF_FILL
            border = self.NODE_BORDER
            if node["page_id"] in self._split_pages:
                border = self.NODE_BORDER_SPLIT
            elif node["page_id"] in self._highlight_pages:
                border = self.NODE_BORDER_ACTIVE

            patch = FancyBboxPatch(
                (x - width / 2, y - height / 2),
                width,
                height,
                boxstyle="round,pad=0.1",
                facecolor=fill,
                edgecolor=border,
                linewidth=2.0,
            )
            self.axes.add_patch(patch)
            self._node_rects[node["page_id"]] = (x, y, width, height)

            self.axes.text(x, y, spec["label"], ha="center", va="center", color=self.TEXT_COLOR, fontsize=fontsize)

        all_x = [position[0] for position in positions.values()]
        all_y = [position[1] for position in positions.values()]
        x_pad = max_node_width
        y_pad = 1.2
        self.axes.set_xlim(min(all_x) - x_pad, max(all_x) + x_pad)
        self.axes.set_ylim(min(all_y) - y_pad, max(all_y) + y_pad)
        self.axes.set_aspect("auto")

        self.canvas.draw_idle()

    def _node_spec(self, node: dict) -> dict[str, str | float]:
        keys = node.get("keys", [])
        n_keys = node.get("n_keys", len(keys))

        if not keys:
            label = "empty"
        elif node["type"] == "INTERNAL":
            if n_keys <= 3:
                label = " | ".join(str(key) for key in keys)
            else:
                label = f"{keys[0]} | ... | {keys[-1]}"
        else:
            if n_keys <= 3:
                label = ", ".join(str(key) for key in keys)
            else:
                label = f"{keys[0]} ... {keys[-1]}"

        width = min(6.0, max(2.0, len(label) * 0.13 + 0.6))

        return {"label": label, "width": width}

    def _layout_nodes(self, nodes: list[dict]) -> tuple[dict[int, tuple[float, float]], float]:
        node_spacing = 2.4
        node_by_page = {node["page_id"]: node for node in nodes}
        max_level = max(node["level"] for node in nodes)
        vertical_gap = max(2.0, 1.4 + max_level * 0.3)
        leaf_nodes = [node for node in nodes if node["level"] == max_level]
        leaf_nodes.sort(key=lambda node: (node["page_id"], node["keys"]))

        x_positions = {}
        for index, node in enumerate(leaf_nodes):
            x_positions[node["page_id"]] = float(index * node_spacing)

        for level in range(max_level - 1, -1, -1):
            level_nodes = [node for node in nodes if node["level"] == level]
            for node in level_nodes:
                child_x = [x_positions[child] for child in node.get("children", []) if child in x_positions]
                x_positions[node["page_id"]] = sum(child_x) / len(child_x) if child_x else 0.0

        if x_positions:
            center = (min(x_positions.values()) + max(x_positions.values())) / 2.0
        else:
            center = 0.0

        return {
            page_id: (x - center, -node_by_page[page_id]["level"] * vertical_gap)
            for page_id, x in x_positions.items()
        }, vertical_gap
