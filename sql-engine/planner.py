# Query Planner Layer
# Converts AST into logical query plan

from ast_nodes import (SelectQuery, Condition, LogicalCondition, NotCondition,
                       CountQuery, SumQuery, AvgQuery, MinQuery, MaxQuery,
                       CreateTableQuery, InsertQuery, DeleteQuery, UpdateQuery)

class SelectPlan:
    """Logical plan node for SELECT queries."""
    
    def __init__(self, columns, table, where, order_by=None, limit=None, distinct=False, group_by=None, having=None, join_table=None, join_condition=None):
        self.columns = columns
        self.table = table
        self.where = where
        self.order_by = order_by
        self.limit = limit
        self.distinct = distinct
        self.group_by = group_by
        self.having = having
        self.join_table = join_table
        self.join_condition = join_condition


class IndexLookupPlan:
    """Logical plan node for PK equality lookup via storage index."""

    def __init__(self, table: str, pk_column: str, pk_value: int):
        self.table = table
        self.pk_column = pk_column
        self.pk_value = pk_value


class CountPlan:
    """Logical plan node for COUNT(*) queries."""
    
    def __init__(self, table, where, group_by=None):
        self.table = table
        self.where = where
        self.group_by = group_by


class SumPlan:
    """Logical plan node for SUM(column) queries."""
    
    def __init__(self, column, table, where, group_by=None):
        self.column = column
        self.table = table
        self.where = where
        self.group_by = group_by


class AvgPlan:
    """Logical plan node for AVG(column) queries."""
    
    def __init__(self, column, table, where, group_by=None):
        self.column = column
        self.table = table
        self.where = where
        self.group_by = group_by


class MinPlan:
    """Logical plan node for MIN(column) queries."""
    
    def __init__(self, column, table, where, group_by=None):
        self.column = column
        self.table = table
        self.where = where
        self.group_by = group_by


class MaxPlan:
    """Logical plan node for MAX(column) queries."""
    
    def __init__(self, column, table, where, group_by=None):
        self.column = column
        self.table = table
        self.where = where
        self.group_by = group_by


class QueryPlanner:
    """Converts AST nodes into query plans."""

    def __init__(self, schema_provider=None):
        self.schema_provider = schema_provider
    
    def plan(self, ast):
        """
        Convert an AST node into a query plan.
        
        Args:
            ast: AST node (SelectQuery, etc.)
            
        Returns:
            Query plan object (SelectPlan, etc.)
        """
        if isinstance(ast, SelectQuery):
            return self._plan_select(ast)
        elif isinstance(ast, CountQuery):
            return self._plan_count(ast)
        elif isinstance(ast, SumQuery):
            return self._plan_sum(ast)
        elif isinstance(ast, AvgQuery):
            return self._plan_avg(ast)
        elif isinstance(ast, MinQuery):
            return self._plan_min(ast)
        elif isinstance(ast, MaxQuery):
            return self._plan_max(ast)
        elif isinstance(ast, CreateTableQuery):
            return self._plan_create(ast)
        elif isinstance(ast, InsertQuery):
            return self._plan_insert(ast)
        elif isinstance(ast, DeleteQuery):
            return self._plan_delete(ast)
        elif isinstance(ast, UpdateQuery):
            return self._plan_update(ast)
        else:
            raise ValueError(f"Unsupported AST node: {type(ast).__name__}")
    
    def _plan_select(self, select_node: SelectQuery):
        """
        Convert a SelectQuery AST into a SelectPlan.
        
        Args:
            select_node: SelectQuery AST node
            
        Returns:
            SelectPlan object
        """
        # Extract aggregate column info if present
        sum_column = None
        avg_column = None
        min_column = None
        max_column = None
        
        columns = select_node.columns
        group_by = getattr(select_node, 'group_by', None)

        # Detect standalone aggregate without GROUP BY — redirect to dedicated plan
        if isinstance(columns, list) and len(columns) == 1 and isinstance(columns[0], dict):
            col = columns[0]
            if col.get('type') == 'aggregate' and not group_by:
                func = col.get('func')
                col_name = col.get('column')
                where = select_node.where
                table = select_node.table
                if func == 'count':
                    return self._plan_count(
                        type('CountQuery', (), {'table': table, 'where': where, 'group_by': None})()
                    )
                elif func == 'sum':
                    return self._plan_sum(
                        type('SumQuery', (), {'column': col_name, 'table': table, 'where': where, 'group_by': None})()
                    )
                elif func == 'avg':
                    return self._plan_avg(
                        type('AvgQuery', (), {'column': col_name, 'table': table, 'where': where, 'group_by': None})()
                    )
                elif func == 'min':
                    return self._plan_min(
                        type('MinQuery', (), {'column': col_name, 'table': table, 'where': where, 'group_by': None})()
                    )
                elif func == 'max':
                    return self._plan_max(
                        type('MaxQuery', (), {'column': col_name, 'table': table, 'where': where, 'group_by': None})()
                    )

        if isinstance(columns, list):
            for col in columns:
                if isinstance(col, dict):
                    if col.get('type') == 'aggregate':
                        func = col.get('func')
                        col_name = col.get('column')
                        if func == 'sum':
                            sum_column = col_name
                        elif func == 'avg':
                            avg_column = col_name
                        elif func == 'min':
                            min_column = col_name
                        elif func == 'max':
                            max_column = col_name
        
        fallback_plan = SelectPlan(
            columns=select_node.columns,
            table=select_node.table,
            where=select_node.where,
            order_by=select_node.order_by,
            limit=select_node.limit,
            distinct=getattr(select_node, 'distinct', False),
            group_by=group_by,
            having=getattr(select_node, 'having', None),
            join_table=getattr(select_node, 'join_table', None),
            join_condition=getattr(select_node, 'join_condition', None)
        )
        # Store aggregate column info on the plan
        fallback_plan.sum_column = sum_column
        fallback_plan.avg_column = avg_column
        fallback_plan.min_column = min_column
        fallback_plan.max_column = max_column

        index_plan = self._maybe_plan_index_lookup(select_node, fallback_plan)
        if index_plan is not None:
            return index_plan

        return fallback_plan

    def _maybe_plan_index_lookup(self, select_node: SelectQuery, fallback_plan: SelectPlan):
        where = select_node.where
        if where is None or not isinstance(where, Condition):
            return None
        if where.operator != '=' or not isinstance(where.value, int):
            return None
        if getattr(select_node, 'join_table', None):
            return None
        if getattr(select_node, 'group_by', None):
            return None
        if getattr(select_node, 'having', None):
            return None
        if getattr(select_node, 'order_by', None):
            return None
        if getattr(select_node, 'distinct', False):
            return None

        pk_column = self._get_pk_column(select_node.table)
        if pk_column is None or where.column != pk_column:
            return None

        plan = IndexLookupPlan(
            table=select_node.table,
            pk_column=pk_column,
            pk_value=where.value,
        )
        plan.columns = select_node.columns
        plan.where = select_node.where
        plan.limit = select_node.limit
        plan.distinct = getattr(select_node, 'distinct', False)
        plan.order_by = getattr(select_node, 'order_by', None)
        plan.group_by = getattr(select_node, 'group_by', None)
        plan.having = getattr(select_node, 'having', None)
        plan.join_table = getattr(select_node, 'join_table', None)
        plan.join_condition = getattr(select_node, 'join_condition', None)
        plan.fallback_plan = fallback_plan
        return plan

    def _get_pk_column(self, table_name):
        """Name of the primary key column, or None if unknown (use a full scan)."""
        if self.schema_provider is None:
            return None
        try:
            schema = self.schema_provider(table_name)
        except Exception:
            return None
        for column in schema or []:
            if column.get("pk"):
                return column.get("name")
        return None

    def _plan_count(self, count_node: CountQuery):
        """
        Convert a CountQuery AST into a CountPlan.
        
        Args:
            count_node: CountQuery AST node
            
        Returns:
            CountPlan object
        """
        return CountPlan(
            table=count_node.table,
            where=count_node.where,
            group_by=getattr(count_node, 'group_by', None)
        )
    
    def _plan_sum(self, sum_node: SumQuery):
        """
        Convert a SumQuery AST into a SumPlan.
        
        Args:
            sum_node: SumQuery AST node
            
        Returns:
            SumPlan object
        """
        return SumPlan(
            column=sum_node.column,
            table=sum_node.table,
            where=sum_node.where,
            group_by=getattr(sum_node, 'group_by', None)
        )
    
    def _plan_avg(self, avg_node: AvgQuery):
        """
        Convert an AvgQuery AST into an AvgPlan.
        
        Args:
            avg_node: AvgQuery AST node
            
        Returns:
            AvgPlan object
        """
        return AvgPlan(
            column=avg_node.column,
            table=avg_node.table,
            where=avg_node.where,
            group_by=getattr(avg_node, 'group_by', None)
        )
    
    def _plan_min(self, min_node: MinQuery):
        """
        Convert a MinQuery AST into a MinPlan.
        
        Args:
            min_node: MinQuery AST node
            
        Returns:
            MinPlan object
        """
        return MinPlan(
            column=min_node.column,
            table=min_node.table,
            where=min_node.where,
            group_by=getattr(min_node, 'group_by', None)
        )
    
    def _plan_max(self, max_node: MaxQuery):
        """
        Convert a MaxQuery AST into a MaxPlan.
        
        Args:
            max_node: MaxQuery AST node
            
        Returns:
            MaxPlan object
        """
        return MaxPlan(
            column=max_node.column,
            table=max_node.table,
            where=max_node.where,
            group_by=getattr(max_node, 'group_by', None)
        )
    
    def _plan_create(self, ast):
        return CreateTablePlan(ast.table_name, ast.columns)

    def _plan_insert(self, ast):
        return InsertPlan(ast.table_name, ast.columns, ast.values)

    def _plan_delete(self, ast):
        return DeletePlan(ast.table_name, ast.where)

    def _plan_update(self, ast):
        return UpdatePlan(ast.table_name, ast.assignments, ast.where)
    
class CreateTablePlan:
    """Plan for CREATE TABLE."""
    def __init__(self, table_name, columns):
        self.table_name = table_name
        self.columns    = columns  # list of ColumnDef


class InsertPlan:
    """Plan for INSERT INTO."""
    def __init__(self, table_name, columns, values):
        self.table_name = table_name
        self.columns    = columns
        self.values     = values


class DeletePlan:
    """Plan for DELETE FROM."""
    def __init__(self, table_name, where=None):
        self.table_name = table_name
        self.where      = where


class UpdatePlan:
    """Plan for UPDATE SET."""
    def __init__(self, table_name, assignments, where=None):
        self.table_name  = table_name
        self.assignments = assignments
        self.where       = where
