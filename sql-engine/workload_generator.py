import random


class WorkloadGenerator:
    @staticmethod
    def sequential_inserts(table: str, columns: list[str], start: int, count: int) -> list[str]:
        """
        Generate count INSERT statements with id = start to start+count-1.
        For non-id INT columns use id % 100.
        For VARCHAR columns use "row_<id>".
        Returns list of SQL strings.
        """
        statements = []
        normalized = [WorkloadGenerator._parse_column_spec(column) for column in columns]

        for row_id in range(start, start + count):
            values = [
                WorkloadGenerator._value_for_column(column_name, column_type, row_id)
                for column_name, column_type in normalized
            ]
            statements.append(
                f"INSERT INTO {table} ({', '.join(name for name, _ in normalized)}) "
                f"VALUES ({', '.join(values)})"
            )

        return statements

    @staticmethod
    def uniform_inserts(
        table: str,
        columns: list[str],
        n_rows: int,
        id_range: tuple[int, int],
        seed: int = 42,
    ) -> list[str]:
        """
        Generate n_rows INSERT statements with unique ids sampled
        uniformly at random from [id_range[0], id_range[1]].
        If n_rows > range size raise ValueError.
        Returns list of SQL strings.
        """
        start_id, end_id = id_range
        if end_id < start_id:
            raise ValueError("id_range must be ascending")

        population = list(range(start_id, end_id + 1))
        if n_rows > len(population):
            raise ValueError("n_rows exceeds available unique ids in id_range")

        rng = random.Random(seed)
        ids = rng.sample(population, n_rows)
        normalized = [WorkloadGenerator._parse_column_spec(column) for column in columns]

        statements = []
        for row_id in ids:
            values = [
                WorkloadGenerator._value_for_column(column_name, column_type, row_id)
                for column_name, column_type in normalized
            ]
            statements.append(
                f"INSERT INTO {table} ({', '.join(name for name, _ in normalized)}) "
                f"VALUES ({', '.join(values)})"
            )

        return statements

    @staticmethod
    def manual_inserts(sql_text: str) -> list[str]:
        """
        Split multi-line SQL text into individual INSERT statements.
        Strip whitespace, ignore empty lines.
        Returns list of SQL strings.
        """
        return [line.strip() for line in sql_text.splitlines() if line.strip()]

    @staticmethod
    def _parse_column_spec(column: str) -> tuple[str, str]:
        tokens = column.strip().split()
        if not tokens:
            raise ValueError("column spec cannot be empty")

        name = tokens[0]
        if len(tokens) > 1:
            col_type = tokens[1].upper()
        elif name.lower() == "id":
            col_type = "INT"
        else:
            col_type = "VARCHAR"

        if col_type.startswith("VARCHAR"):
            col_type = "VARCHAR"
        return name, col_type

    @staticmethod
    def _value_for_column(column_name: str, column_type: str, row_id: int) -> str:
        if column_name.lower() == "id":
            return str(row_id)
        if column_type == "INT":
            return str(row_id % 100)
        return f"'row_{row_id}'"
