#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <unistd.h>

#include "handlers.h"
#include "../storage-engine/page.h"
#include "../storage-engine/disk.h"
#include "../storage-engine/schema.h"
#include "../storage-engine/trace.h"

static int extract_int_column_from_row(const Schema *schema, const char *row_data,
                                       int row_size, int column_index, int *value_out) {
    int null_bitmap_size;
    int offset;

    if (!schema || !row_data || row_size < 0 || !value_out ||
        column_index < 0 || column_index >= schema->num_columns) {
        return -1;
    }

    null_bitmap_size = (schema->num_columns + 7) / 8;
    if (row_size < null_bitmap_size) {
        return -1;
    }

    offset = null_bitmap_size;

    for (int i = 0; i < schema->num_columns; i++) {
        const ColumnDef *col = &schema->columns[i];

        if (((unsigned char)row_data[i / 8] & (1u << (i % 8))) != 0) {
            if (i == column_index) {
                return -1;
            }
            continue;
        }

        switch (col->type) {
            case TYPE_INT: {
                int value;

                if (offset + 4 > row_size) {
                    return -1;
                }

                memcpy(&value, row_data + offset, sizeof(int));
                if (i == column_index) {
                    *value_out = value;
                    return 0;
                }

                offset += 4;
                break;
            }
            case TYPE_FLOAT:
                if (offset + 4 > row_size) {
                    return -1;
                }
                offset += 4;
                break;
            case TYPE_BOOLEAN:
                if (offset + 1 > row_size) {
                    return -1;
                }
                offset += 1;
                break;
            case TYPE_VARCHAR: {
                unsigned short len;

                if (offset + 2 > row_size) {
                    return -1;
                }

                memcpy(&len, row_data + offset, 2);
                offset += 2;
                if (offset + (int)len > row_size) {
                    return -1;
                }
                offset += (int)len;
                break;
            }
            default:
                return -1;
        }
    }

    return -1;
}

static int build_table_path(char *path, size_t path_size,
                            const char *data_dir, const char *table_name,
                            const char *ext) {
    int written;

    if (path == NULL || data_dir == NULL || table_name == NULL || ext == NULL) {
        return -1;
    }

    written = snprintf(path, path_size, "%s/%s%s", data_dir, table_name, ext);
    if (written < 0 || (size_t)written >= path_size) {
        return -1;
    }

    return 0;
}

static void close_index_handle(IndexManager *im, const char *table_name) {
    if (im == NULL || table_name == NULL) {
        return;
    }

    for (int i = 0; i < im->n_handles; i++) {
        if (strcmp(im->handles[i].table_name, table_name) != 0) {
            continue;
        }

        if (im->handles[i].fd >= 0) {
            btree_detach(im->handles[i].fd);
            close(im->handles[i].fd);
        }

        for (int j = i; j < im->n_handles - 1; j++) {
            im->handles[j] = im->handles[j + 1];
        }

        memset(&im->handles[im->n_handles - 1], 0, sizeof(im->handles[0]));
        im->handles[im->n_handles - 1].fd = -1;
        im->n_handles--;
        return;
    }
}

static void discard_buffered_table_pages(BufferManager *bm, const char *table_name) {
    if (bm == NULL || table_name == NULL) {
        return;
    }

    for (int i = 0; i < bm->pool.num_frames; i++) {
        BufferFrame *frame = &bm->pool.frames[i];

        if (frame->state == FRAME_FREE || strcmp(frame->table_name, table_name) != 0) {
            continue;
        }

        pt_remove(&bm->pt, frame->table_name, frame->page_id);
        memset(frame, 0, sizeof(*frame));
        frame->page_id = FRAME_INVALID_PAGE;
        frame->state = FRAME_FREE;
    }
}

static IndexHandle *get_or_open_index(Server *srv, const char *table_name, Schema *schema_out) {
    IndexHandle *handle;

    if (srv == NULL || table_name == NULL) {
        return NULL;
    }

    handle = index_manager_get(&srv->im, table_name);
    if (handle != NULL) {
        return handle;
    }

    if (schema_out == NULL) {
        return NULL;
    }

    if (schema_load(schema_out, table_name, srv->data_dir) != 0) {
        return NULL;
    }

    if (!schema_has_index(schema_out)) {
        return NULL;
    }

    if (index_manager_open(&srv->im, table_name) != 0) {
        return NULL;
    }

    return index_manager_get(&srv->im, table_name);
}

static void append_int_list(char *dest, size_t dest_size, const int *values, int count) {
    size_t len;

    if (dest == NULL || dest_size == 0) {
        return;
    }

    dest[0] = '\0';
    strncat(dest, "[", dest_size - 1);

    len = strlen(dest);
    for (int i = 0; i < count && len + 2 < dest_size; i++) {
        char number[32];
        int written = snprintf(number, sizeof(number), "%s%d", (i == 0) ? "" : ",", values[i]);

        if (written < 0 || len + (size_t)written + 1 >= dest_size) {
            break;
        }

        strncat(dest, number, dest_size - strlen(dest) - 1);
        len = strlen(dest);
    }

    if (strlen(dest) + 1 < dest_size) {
        strncat(dest, "]", dest_size - strlen(dest) - 1);
    }
}

// Pins the page that holds the current version of a row, following the
// SLOT_REDIRECT chain left by updates that moved it. On success returns the
// page and stores the final location; the caller must unpin it.
// Returns NULL if the row does not exist (nothing stays pinned).
static char *fetch_live_row(Server *srv, const char *table_name, int row_id,
                            int *page_id_out, int *slot_id_out) {
    for (int depth = 0; depth <= 64; depth++) {
        int page_id = decode_rowid_page(row_id);
        int slot_id = decode_rowid_slot(row_id);
        if (page_id <= 0) return NULL;   // page 0 holds the schema

        // Checked here because load_page reports out-of-bounds pages as errors
        if (page_id >= get_num_pages(srv->data_dir, table_name)) return NULL;

        char *page = bm_fetch_page(&srv->bm, table_name, page_id);
        if (!page) return NULL;

        PageHeader *header = (PageHeader *)page;
        SlotEntry  *slot   = (SlotEntry *)(page + sizeof(PageHeader)) + slot_id;

        if (slot_id < header->num_slots && slot->state == SLOT_NORMAL) {
            *page_id_out = page_id;
            *slot_id_out = slot_id;
            return page;
        }

        int moved = slot_id < header->num_slots && slot->state == SLOT_REDIRECT;
        if (moved) row_id = slot->offset;   // encoded as a RowID
        bm_unpin_page(&srv->bm, table_name, page_id, 0);
        if (!moved) return NULL;            // deleted or out of range
    }
    return NULL;  // chain too long
}

// ============================================================================
// Internal helper: append metrics footer to response
// ============================================================================

static void append_metrics(ResponseBuf *rb, Server *srv) {
    char metrics[256];
    snprintf(metrics, sizeof(metrics),
             "METRICS hits=%lld misses=%lld evictions=%lld hit_rate=%.3f "
             "index_hits=%lld index_misses=%lld index_direct_reads=%lld\n",
             bm_get_hits(&srv->bm),
             bm_get_misses(&srv->bm),
             bm_get_evictions(&srv->bm),
             bm_get_hit_rate(&srv->bm),
             srv->bm.index_hits,
             srv->bm.index_misses,
             srv->bm.index_direct_reads);
    protocol_response_append(rb, metrics);
}

// ============================================================================
// handler_dispatch
// ============================================================================

void handler_dispatch(Server *srv, int client_fd, Request *req) {
    switch (req->op) {
        case OP_PING:
            handler_ping(srv, client_fd);
            break;
        case OP_SCAN:
            handler_scan(srv, client_fd, req);
            break;
        case OP_SCHEMA:
            handler_schema(srv, client_fd, req);
            break;
        case OP_CREATE:
            handler_create(srv, client_fd, req);
            break;
        case OP_INSERT:
            handler_insert(srv, client_fd, req);
            break;
        case OP_DELETE:
            handler_delete(srv, client_fd, req);
            break;
        case OP_RESET_METRICS:
            handler_reset_metrics(srv, client_fd);
            break;
        case OP_UPDATE:
            handler_update(srv, client_fd, req);
            break;
        case OP_TRACE_START:
            handler_trace_start(srv, client_fd);
            break;
        case OP_TRACE_STOP:
            handler_trace_stop(srv, client_fd);
            break;
        case OP_TRACE_CLEAR:
            handler_trace_clear(srv, client_fd);
            break;
        case OP_INDEX_LOOKUP:
            handler_index_lookup(srv, client_fd, req);
            break;
        case OP_GET:
            handler_get(srv, client_fd, req);
            break;
        case OP_DROP_TABLE:
            handler_drop_table(srv, client_fd, req);
            break;
        case OP_BTREE_DUMP:
            handler_btree_dump(srv, client_fd, req);
            break;
        case OP_UNKNOWN:
        default: {
            ResponseBuf rb;
            protocol_response_init(&rb);
            protocol_response_append(&rb, "ERR INVALID_OP unknown operation\n");
            append_metrics(&rb, srv);
            protocol_response_append(&rb, "END\n");
            protocol_response_send(&rb, client_fd);
            protocol_response_free(&rb);
            break;
        }
    }
}

// ============================================================================
// handler_ping
// ============================================================================

void handler_ping(Server *srv, int client_fd) {
    ResponseBuf rb;
    protocol_response_init(&rb);

    protocol_response_append(&rb, "OK\n");
    protocol_response_append(&rb, "PONG\n");
    append_metrics(&rb, srv);
    protocol_response_append(&rb, "END\n");

    protocol_response_send(&rb, client_fd);
    protocol_response_free(&rb);
}

void handler_scan(Server *srv, int client_fd, Request *req) {
    ResponseBuf rb;
    protocol_response_init(&rb);

    if (req->table_name[0] == '\0') {
        protocol_response_append(&rb, "ERR INVALID_ARGS missing table name\n");
        append_metrics(&rb, srv);
        protocol_response_append(&rb, "END\n");
        protocol_response_send(&rb, client_fd);
        protocol_response_free(&rb);
        return;
    }

    int num_pages = get_num_pages(srv->data_dir, req->table_name);
    if (num_pages <= 1) {
        protocol_response_append(&rb, "OK\n");
        append_metrics(&rb, srv);
        protocol_response_append(&rb, "END\n");
        protocol_response_send(&rb, client_fd);
        protocol_response_free(&rb);
        return;
    }

    // Single pass: copy every row to heap and unpin each page before sending,
    // so the second traversal (sending) does not register artificial cache hits.
    int    cap       = 256;
    int    n_rows    = 0;
    char **row_data  = malloc(cap * sizeof(char *));
    int   *row_sizes = malloc(cap * sizeof(int));
    int   *row_ids   = malloc(cap * sizeof(int));

    if (!row_data || !row_sizes || !row_ids) {
        free(row_data);
        free(row_sizes);
        free(row_ids);
        protocol_response_append(&rb, "ERR INTERNAL out of memory\n");
        append_metrics(&rb, srv);
        protocol_response_append(&rb, "END\n");
        protocol_response_send(&rb, client_fd);
        protocol_response_free(&rb);
        return;
    }

    for (int page_id = 1; page_id < num_pages; page_id++) {
        char *page = bm_fetch_page(&srv->bm, req->table_name, page_id);
        if (!page) continue;

        PageHeader *header   = (PageHeader *)page;
        SlotEntry  *slot_dir = (SlotEntry *)(page + sizeof(PageHeader));

        for (int slot_id = 0; slot_id < header->num_slots; slot_id++) {
            if (slot_dir[slot_id].state == SLOT_DELETED)  continue;
            if (slot_dir[slot_id].state == SLOT_REDIRECT) continue;

            int   sz  = get_row_size(page, slot_id);
            char *row = read_row(page, slot_id);
            if (!row || sz <= 0) continue;

            if (n_rows == cap) {
                int    new_cap = cap * 2;
                char **d  = realloc(row_data,  new_cap * sizeof(char *));
                int   *s  = realloc(row_sizes, new_cap * sizeof(int));
                int   *ri = realloc(row_ids,   new_cap * sizeof(int));
                if (!d || !s || !ri) {
                    char **cd  = d  ? d  : row_data;
                    int   *cs  = s  ? s  : row_sizes;
                    int   *cri = ri ? ri : row_ids;
                    for (int i = 0; i < n_rows; i++) free(cd[i]);
                    free(cd);
                    free(cs);
                    free(cri);
                    bm_unpin_page(&srv->bm, req->table_name, page_id, 0);
                    protocol_response_append(&rb, "ERR INTERNAL out of memory\n");
                    append_metrics(&rb, srv);
                    protocol_response_append(&rb, "END\n");
                    protocol_response_send(&rb, client_fd);
                    protocol_response_free(&rb);
                    return;
                }
                row_data  = d;
                row_sizes = s;
                row_ids   = ri;
                cap       = new_cap;
            }

            char *copy = malloc(sz);
            if (!copy) continue;
            memcpy(copy, row, sz);
            row_data[n_rows]  = copy;
            row_sizes[n_rows] = sz;
            row_ids[n_rows]   = encode_rowid(page_id, slot_id);
            n_rows++;
        }

        bm_unpin_page(&srv->bm, req->table_name, page_id, 0);
    }

    // All pages unpinned. Build and send response from heap copies.
    protocol_response_append(&rb, "OK\n");
    protocol_response_send(&rb, client_fd);
    protocol_response_free(&rb);

    for (int i = 0; i < n_rows; i++) {
        ResponseBuf row_rb;
        protocol_response_init(&row_rb);
        char size_line[48];
        snprintf(size_line, sizeof(size_line), "%d %d\n", row_ids[i], row_sizes[i]);
        protocol_response_append(&row_rb, size_line);
        protocol_response_append_binary(&row_rb, row_data[i], row_sizes[i]);
        protocol_response_send(&row_rb, client_fd);
        protocol_response_free(&row_rb);
        free(row_data[i]);
    }
    free(row_data);
    free(row_sizes);
    free(row_ids);

    ResponseBuf end_rb;
    protocol_response_init(&end_rb);
    append_metrics(&end_rb, srv);
    protocol_response_append(&end_rb, "END\n");
    protocol_response_send(&end_rb, client_fd);
    protocol_response_free(&end_rb);
}

void handler_schema(Server *srv, int client_fd, Request *req) {
    ResponseBuf rb;
    protocol_response_init(&rb);

    if (req->table_name[0] == '\0') {
        protocol_response_append(&rb, "ERR INVALID_ARGS missing table name\n");
        append_metrics(&rb, srv);
        protocol_response_append(&rb, "END\n");
        protocol_response_send(&rb, client_fd);
        protocol_response_free(&rb);
        return;
    }

    // Load schema from page 0
    Schema schema;
    if (schema_load(&schema, req->table_name, srv->data_dir) != 0) {
        protocol_response_append(&rb, "ERR TABLE_NOT_FOUND table does not exist\n");
        append_metrics(&rb, srv);
        protocol_response_append(&rb, "END\n");
        protocol_response_send(&rb, client_fd);
        protocol_response_free(&rb);
        return;
    }

    // Send header
    protocol_response_append(&rb, "OK\n");

    char col_count[32];
    snprintf(col_count, sizeof(col_count), "COLUMNS %d\n", schema.num_columns);
    protocol_response_append(&rb, col_count);

    // Send one line per column: name:type:max_size:nullable:pk
    for (int i = 0; i < schema.num_columns; i++) {
        ColumnDef *col = &schema.columns[i];

        const char *type_str;
        switch (col->type) {
            case TYPE_INT:     type_str = "INT";     break;
            case TYPE_FLOAT:   type_str = "FLOAT";   break;
            case TYPE_BOOLEAN: type_str = "BOOL";    break;
            case TYPE_VARCHAR: type_str = "VARCHAR"; break;
            default:           type_str = "UNKNOWN"; break;
        }

        char col_line[256];
        snprintf(col_line, sizeof(col_line), "%s:%s:%d:%d:%d\n",
                 col->name,
                 type_str,
                 col->max_size,
                 col->nullable,
                 col->is_primary_key);
        protocol_response_append(&rb, col_line);
    }

    append_metrics(&rb, srv);
    protocol_response_append(&rb, "END\n");
    protocol_response_send(&rb, client_fd);
    protocol_response_free(&rb);
}

void handler_create(Server *srv, int client_fd, Request *req) {
    ResponseBuf rb;
    protocol_response_init(&rb);

    // No table name
    if (req->table_name[0] == '\0') {
        protocol_response_append(&rb, "ERR INVALID_ARGS missing table name\n");
        append_metrics(&rb, srv);
        protocol_response_append(&rb, "END\n");
        protocol_response_send(&rb, client_fd);
        protocol_response_free(&rb);
        return;
    }

    // Check table does not already exist
    if (get_num_pages(srv->data_dir, req->table_name) > 0) {
        protocol_response_append(&rb, "ERR TABLE_EXISTS table already exists\n");
        append_metrics(&rb, srv);
        protocol_response_append(&rb, "END\n");
        protocol_response_send(&rb, client_fd);
        protocol_response_free(&rb);
        return;
    }

    // Parse columns from args
    // args = "ciudades id:INT:4:0:1 nombre:VARCHAR:100:0:0 poblacion:INT:4:1:0"
    Schema schema;
    memset(&schema, 0, sizeof(Schema));
    strncpy(schema.table_name, req->table_name, MAX_TABLE_NAME - 1);
    schema.num_columns = 0;

    // Skip the table name token and parse column definitions
    char args_copy[1024];
    strncpy(args_copy, req->args, sizeof(args_copy) - 1);
    args_copy[sizeof(args_copy) - 1] = '\0';

    char *token = strtok(args_copy, " ");  // first column directly

    while (token != NULL && schema.num_columns < MAX_COLUMNS) {
        // token = "id:INT:4:0:1"
        char col_name[MAX_COL_NAME];
        char type_str[16];
        int  max_size  = 0;
        int  nullable  = 1;
        int  pk        = 0;

        if (sscanf(token, "%63[^:]:%15[^:]:%d:%d:%d",
                   col_name, type_str, &max_size, &nullable, &pk) != 5) {
            protocol_response_append(&rb, "ERR INVALID_ARGS malformed column\n");
            append_metrics(&rb, srv);
            protocol_response_append(&rb, "END\n");
            protocol_response_send(&rb, client_fd);
            protocol_response_free(&rb);
            return;
        }

        ColumnDef *col = &schema.columns[schema.num_columns];
        strncpy(col->name, col_name, MAX_COL_NAME - 1);
        col->name[MAX_COL_NAME - 1] = '\0';
        col->max_size      = max_size;
        col->nullable      = nullable;
        col->is_primary_key = pk;

        if      (strcmp(type_str, "INT")     == 0) col->type = TYPE_INT;
        else if (strcmp(type_str, "FLOAT")   == 0) col->type = TYPE_FLOAT;
        else if (strcmp(type_str, "BOOL")    == 0) col->type = TYPE_BOOLEAN;
        else if (strcmp(type_str, "VARCHAR") == 0) col->type = TYPE_VARCHAR;
        else {
            protocol_response_append(&rb, "ERR INVALID_ARGS unknown type\n");
            append_metrics(&rb, srv);
            protocol_response_append(&rb, "END\n");
            protocol_response_send(&rb, client_fd);
            protocol_response_free(&rb);
            return;
        }

        schema.num_columns++;
        token = strtok(NULL, " ");
    }

    if (schema.num_columns == 0) {
        protocol_response_append(&rb, "ERR INVALID_ARGS no columns defined\n");
        append_metrics(&rb, srv);
        protocol_response_append(&rb, "END\n");
        protocol_response_send(&rb, client_fd);
        protocol_response_free(&rb);
        return;
    }

    // Save schema to disk (page 0)
    if (schema_save(&schema, srv->data_dir) != 0) {
        protocol_response_append(&rb, "ERR IO_ERROR failed to save schema\n");
        append_metrics(&rb, srv);
        protocol_response_append(&rb, "END\n");
        protocol_response_send(&rb, client_fd);
        protocol_response_free(&rb);
        return;
    }

    if (schema_has_index(&schema) && index_manager_open(&srv->im, req->table_name) != 0) {
        protocol_response_append(&rb, "ERR IO_ERROR failed to create index\n");
        append_metrics(&rb, srv);
        protocol_response_append(&rb, "END\n");
        protocol_response_send(&rb, client_fd);
        protocol_response_free(&rb);
        return;
    }

    // Success
    char created_line[128];
    snprintf(created_line, sizeof(created_line),
             "OK\nCREATED %s\n", req->table_name);
    protocol_response_append(&rb, created_line);
    append_metrics(&rb, srv);
    protocol_response_append(&rb, "END\n");
    protocol_response_send(&rb, client_fd);
    protocol_response_free(&rb);
}

void handler_insert(Server *srv, int client_fd, Request *req) {
    ResponseBuf rb;
    Schema schema;
    IndexHandle *handle;
    protocol_response_init(&rb);

    if (req->table_name[0] == '\0') {
        protocol_response_append(&rb, "ERR INVALID_ARGS missing table name\n");
        append_metrics(&rb, srv);
        protocol_response_append(&rb, "END\n");
        protocol_response_send(&rb, client_fd);
        protocol_response_free(&rb);
        return;
    }

    if (req->payload_size <= 0) {
        protocol_response_append(&rb, "ERR INVALID_ARGS missing payload\n");
        append_metrics(&rb, srv);
        protocol_response_append(&rb, "END\n");
        protocol_response_send(&rb, client_fd);
        protocol_response_free(&rb);
        return;
    }

    if (get_num_pages(srv->data_dir, req->table_name) == 0) {
        protocol_response_append(&rb, "ERR TABLE_NOT_FOUND table does not exist\n");
        append_metrics(&rb, srv);
        protocol_response_append(&rb, "END\n");
        protocol_response_send(&rb, client_fd);
        protocol_response_free(&rb);
        return;
    }

    if (schema_load(&schema, req->table_name, srv->data_dir) != 0) {
        protocol_response_append(&rb, "ERR IO_ERROR failed to load schema\n");
        append_metrics(&rb, srv);
        protocol_response_append(&rb, "END\n");
        protocol_response_send(&rb, client_fd);
        protocol_response_free(&rb);
        return;
    }

    if (schema_has_index(&schema)) {
        int pk_column = schema_get_pk_column(&schema);
        int pk_value;

        if (index_manager_get(&srv->im, req->table_name) == NULL &&
            index_manager_open(&srv->im, req->table_name) != 0) {
            protocol_response_append(&rb, "ERR IO_ERROR failed to open index\n");
            append_metrics(&rb, srv);
            protocol_response_append(&rb, "END\n");
            protocol_response_send(&rb, client_fd);
            protocol_response_free(&rb);
            return;
        }

        handle = index_manager_get(&srv->im, req->table_name);
        if (pk_column >= 0 && handle && schema.columns[pk_column].type == TYPE_INT &&
            extract_int_column_from_row(&schema, req->payload, req->payload_size,
                                        pk_column, &pk_value) == 0 &&
            btree_search(handle->fd, &handle->meta, pk_value) >= 0) {
            protocol_response_append(&rb, "ERR DUPLICATE_KEY duplicate primary key\n");
            append_metrics(&rb, srv);
            protocol_response_append(&rb, "END\n");
            protocol_response_send(&rb, client_fd);
            protocol_response_free(&rb);
            return;
        }
    }

    int row_id = heap_insert_bm_indexed(srv->data_dir, req->table_name,
                                        &schema,
                                        req->payload, req->payload_size,
                                        &srv->bm, &srv->im);

    if (row_id < 0) {
        protocol_response_append(&rb, "ERR IO_ERROR failed to insert row\n");
        append_metrics(&rb, srv);
        protocol_response_append(&rb, "END\n");
        protocol_response_send(&rb, client_fd);
        protocol_response_free(&rb);
        return;
    }

    char row_id_line[64];
    snprintf(row_id_line, sizeof(row_id_line), "OK\nROW_ID %d\n", row_id);
    protocol_response_append(&rb, row_id_line);
    append_metrics(&rb, srv);
    protocol_response_append(&rb, "END\n");
    protocol_response_send(&rb, client_fd);
    protocol_response_free(&rb);
}

void handler_delete(Server *srv, int client_fd, Request *req) {
    ResponseBuf rb;
    protocol_response_init(&rb);

    if (req->table_name[0] == '\0') {
        protocol_response_append(&rb, "ERR INVALID_ARGS missing table name\n");
        append_metrics(&rb, srv);
        protocol_response_append(&rb, "END\n");
        protocol_response_send(&rb, client_fd);
        protocol_response_free(&rb);
        return;
    }

    if (get_num_pages(srv->data_dir, req->table_name) == 0) {
        protocol_response_append(&rb, "ERR TABLE_NOT_FOUND table does not exist\n");
        append_metrics(&rb, srv);
        protocol_response_append(&rb, "END\n");
        protocol_response_send(&rb, client_fd);
        protocol_response_free(&rb);
        return;
    }

    // Cargar schema para deserializar filas
    Schema schema;
    if (schema_load(&schema, req->table_name, srv->data_dir) != 0) {
        protocol_response_append(&rb, "ERR IO_ERROR failed to load schema\n");
        append_metrics(&rb, srv);
        protocol_response_append(&rb, "END\n");
        protocol_response_send(&rb, client_fd);
        protocol_response_free(&rb);
        return;
    }

    // Parsear WHERE clause de req->args
    // Formato: "WHERE col op val"
    char where_col[64] = {0};
    char where_op[4]   = {0};
    char where_val[256] = {0};
    int  has_where = 0;

    if (req->args[0] != '\0') {
        char *clause = req->args;
        if (strncmp(clause, "WHERE ", 6) == 0) clause += 6;

        if (sscanf(clause, "%63s", where_col) == 1) {
            char *after_col = clause + strlen(where_col);
            while (*after_col == ' ') after_col++;
            if      (strncmp(after_col, ">=", 2) == 0) { strcpy(where_op, ">="); after_col += 2; }
            else if (strncmp(after_col, "<=", 2) == 0) { strcpy(where_op, "<="); after_col += 2; }
            else if (*after_col == '=')  { strcpy(where_op, "=");  after_col += 1; }
            else if (*after_col == '>')  { strcpy(where_op, ">");  after_col += 1; }
            else if (*after_col == '<')  { strcpy(where_op, "<");  after_col += 1; }
            while (*after_col == ' ') after_col++;
            strncpy(where_val, after_col, sizeof(where_val) - 1);
            has_where = 1;
        }
    }

    if (schema_has_index(&schema) &&
        index_manager_get(&srv->im, req->table_name) == NULL &&
        index_manager_open(&srv->im, req->table_name) != 0) {
        protocol_response_append(&rb, "ERR IO_ERROR failed to open index\n");
        append_metrics(&rb, srv);
        protocol_response_append(&rb, "END\n");
        protocol_response_send(&rb, client_fd);
        protocol_response_free(&rb);
        return;
    }

    int deleted = 0;
    int num_pages = get_num_pages(srv->data_dir, req->table_name);
    int capacity = 32;
    int n_row_ids = 0;
    int *row_ids = malloc(sizeof(int) * capacity);

    if (!row_ids) {
        protocol_response_append(&rb, "ERR IO_ERROR out of memory\n");
        append_metrics(&rb, srv);
        protocol_response_append(&rb, "END\n");
        protocol_response_send(&rb, client_fd);
        protocol_response_free(&rb);
        return;
    }

    for (int page_id = 1; page_id < num_pages; page_id++) {
        char *page = bm_fetch_page(&srv->bm, req->table_name, page_id);
        if (!page) continue;

        PageHeader *header   = (PageHeader *)page;
        SlotEntry  *slot_dir = (SlotEntry *)(page + sizeof(PageHeader));

        for (int slot = 0; slot < header->num_slots; slot++) {
            if (slot_dir[slot].state == SLOT_DELETED) continue;

            int   row_size = get_row_size(page, slot);
            char *row      = read_row(page, slot);
            if (!row || row_size <= 0) continue;

            int match = !has_where; // sin WHERE borra todo

            if (has_where) {
                int col_idx = schema_get_column_index(&schema, where_col);
                if (col_idx >= 0) {
                    void *values[MAX_COLUMNS];
                    int   sizes[MAX_COLUMNS];
                    char  bufs[MAX_COLUMNS][256];
                    for (int i = 0; i < schema.num_columns; i++) {
                        values[i] = bufs[i];
                        sizes[i]  = 0;
                    }
                    if (row_deserialize(&schema, row, row_size, values, sizes) >= 0
                        && sizes[col_idx] > 0) {
                        if (schema.columns[col_idx].type == TYPE_INT) {
                            int row_val  = *(int *)values[col_idx];
                            int cond_val = atoi(where_val);
                            if      (strcmp(where_op, "=")  == 0) match = row_val == cond_val;
                            else if (strcmp(where_op, ">")  == 0) match = row_val >  cond_val;
                            else if (strcmp(where_op, "<")  == 0) match = row_val <  cond_val;
                            else if (strcmp(where_op, ">=") == 0) match = row_val >= cond_val;
                            else if (strcmp(where_op, "<=") == 0) match = row_val <= cond_val;
                        } else if (schema.columns[col_idx].type == TYPE_VARCHAR) {
                            char cond_val_str[256];
                            strncpy(cond_val_str, where_val, sizeof(cond_val_str) - 1);
                            int len = strlen(cond_val_str);
                            if (len >= 2 && cond_val_str[0] == '\''
                                && cond_val_str[len-1] == '\'') {
                                memmove(cond_val_str, cond_val_str+1, len-2);
                                cond_val_str[len-2] = '\0';
                            }
                            unsigned short vlen;
                            memcpy(&vlen, values[col_idx], 2);
                            char row_str[256] = {0};
                            int copy_len = vlen < 255 ? vlen : 255;
                            memcpy(row_str, (char *)values[col_idx] + 2, copy_len);
                            if (strcmp(where_op, "=") == 0)
                                match = strcmp(row_str, cond_val_str) == 0;
                        }
                    }
                }
            }

            if (match) {
                if (n_row_ids == capacity) {
                    int *tmp;

                    capacity *= 2;
                    tmp = realloc(row_ids, sizeof(int) * capacity);
                    if (!tmp) {
                        bm_unpin_page(&srv->bm, req->table_name, page_id, 0);
                        free(row_ids);
                        protocol_response_append(&rb, "ERR IO_ERROR out of memory\n");
                        append_metrics(&rb, srv);
                        protocol_response_append(&rb, "END\n");
                        protocol_response_send(&rb, client_fd);
                        protocol_response_free(&rb);
                        return;
                    }

                    row_ids = tmp;
                }

                row_ids[n_row_ids++] = encode_rowid(page_id, slot);
            }
        }

        bm_unpin_page(&srv->bm, req->table_name, page_id, 0);
    }

    for (int i = 0; i < n_row_ids; i++) {
        if (heap_delete_row_bm(srv->data_dir, req->table_name, &schema,
                               row_ids[i], &srv->bm, &srv->im) == 0) {
            deleted++;
        }
    }

    free(row_ids);

    char deleted_line[64];
    snprintf(deleted_line, sizeof(deleted_line), "OK\nDELETED %d\n", deleted);
    protocol_response_append(&rb, deleted_line);
    append_metrics(&rb, srv);
    protocol_response_append(&rb, "END\n");
    protocol_response_send(&rb, client_fd);
    protocol_response_free(&rb);
}

void handler_reset_metrics(Server *srv, int client_fd) {
    ResponseBuf rb;
    protocol_response_init(&rb);
    bm_reset_metrics(&srv->bm);
    protocol_response_append(&rb, "OK\n");
    append_metrics(&rb, srv);
    protocol_response_append(&rb, "END\n");
    protocol_response_send(&rb, client_fd);
    protocol_response_free(&rb);
}

void handler_update(Server *srv, int client_fd, Request *req) {
    ResponseBuf rb;
    protocol_response_init(&rb);

    if (req->table_name[0] == '\0') {
        protocol_response_append(&rb, "ERR INVALID_ARGS missing table name\n");
        append_metrics(&rb, srv);
        protocol_response_append(&rb, "END\n");
        protocol_response_send(&rb, client_fd);
        protocol_response_free(&rb);
        return;
    }

    if (req->payload_size <= 0) {
        protocol_response_append(&rb, "ERR INVALID_ARGS missing payload\n");
        append_metrics(&rb, srv);
        protocol_response_append(&rb, "END\n");
        protocol_response_send(&rb, client_fd);
        protocol_response_free(&rb);
        return;
    }

    if (get_num_pages(srv->data_dir, req->table_name) == 0) {
        protocol_response_append(&rb, "ERR TABLE_NOT_FOUND table does not exist\n");
        append_metrics(&rb, srv);
        protocol_response_append(&rb, "END\n");
        protocol_response_send(&rb, client_fd);
        protocol_response_free(&rb);
        return;
    }

    int   page_id;
    int   slot_id;
    char *page = fetch_live_row(srv, req->table_name, atoi(req->args),
                                &page_id, &slot_id);
    if (!page) {
        protocol_response_append(&rb, "OK\nUPDATED 0\n");
        append_metrics(&rb, srv);
        protocol_response_append(&rb, "END\n");
        protocol_response_send(&rb, client_fd);
        protocol_response_free(&rb);
        return;
    }

    SlotEntry *slot_dir   = (SlotEntry *)(page + sizeof(PageHeader));
    int        new_row_id = encode_rowid(page_id, slot_id);

    // Does this update change the indexed primary key?
    Schema       schema;
    IndexHandle *index      = NULL;
    int          old_key    = 0;
    int          new_key    = 0;
    int          key_change = 0;

    if (schema_load(&schema, req->table_name, srv->data_dir) == 0 &&
        schema_has_index(&schema)) {
        int pk = schema_get_pk_column(&schema);

        if (schema.columns[pk].type == TYPE_INT &&
            extract_int_column_from_row(&schema, read_row(page, slot_id),
                                        get_row_size(page, slot_id), pk, &old_key) == 0 &&
            extract_int_column_from_row(&schema, req->payload, req->payload_size,
                                        pk, &new_key) == 0) {
            key_change = old_key != new_key;
        }
    }

    if (key_change) {
        const char *error = NULL;

        index = get_or_open_index(srv, req->table_name, &schema);
        if (!index) {
            error = "ERR IO_ERROR failed to open index\n";
        } else if (btree_search(index->fd, &index->meta, new_key) >= 0) {
            error = "ERR DUPLICATE_KEY duplicate primary key\n";
        }

        if (error) {
            bm_unpin_page(&srv->bm, req->table_name, page_id, 0);
            protocol_response_append(&rb, error);
            append_metrics(&rb, srv);
            protocol_response_append(&rb, "END\n");
            protocol_response_send(&rb, client_fd);
            protocol_response_free(&rb);
            return;
        }
    }

    // slot_dir[slot_id].state is SLOT_NORMAL — perform the update.
    int existing_size = get_row_size(page, slot_id);

    if (existing_size == req->payload_size) {
        // Same size: overwrite in place
        char *row_ptr = read_row(page, slot_id);
        if (!row_ptr) {
            bm_unpin_page(&srv->bm, req->table_name, page_id, 0);
            protocol_response_append(&rb, "OK\nUPDATED 0\n");
            append_metrics(&rb, srv);
            protocol_response_append(&rb, "END\n");
            protocol_response_send(&rb, client_fd);
            protocol_response_free(&rb);
            return;
        }
        memcpy(row_ptr, req->payload, req->payload_size);
        bm_unpin_page(&srv->bm, req->table_name, page_id, 1);
    } else {
        // Different size: HOT update — insert new row, redirect old slot
        int new_slot = insert_row(page, req->payload, req->payload_size);

        if (new_slot >= 0) {
            // Inserted on the same page
            new_row_id = encode_rowid(page_id, new_slot);
            slot_dir[slot_id].state  = SLOT_REDIRECT;
            slot_dir[slot_id].offset = new_row_id;
            bm_unpin_page(&srv->bm, req->table_name, page_id, 1);
        } else {
            // No space on this page — insert via heap (may create a new page)
            new_row_id = heap_insert_bm(srv->data_dir, req->table_name,
                                        req->payload, req->payload_size,
                                        &srv->bm);
            if (new_row_id < 0) {
                bm_unpin_page(&srv->bm, req->table_name, page_id, 0);
                protocol_response_append(&rb, "ERR IO_ERROR failed to insert updated row\n");
                append_metrics(&rb, srv);
                protocol_response_append(&rb, "END\n");
                protocol_response_send(&rb, client_fd);
                protocol_response_free(&rb);
                return;
            }
            slot_dir[slot_id].state  = SLOT_REDIRECT;
            slot_dir[slot_id].offset = new_row_id;
            bm_unpin_page(&srv->bm, req->table_name, page_id, 1);
        }
    }

    // An unchanged key needs no index work: its entry still leads to the row
    // through the redirect chain.
    if (key_change &&
        (btree_delete(index->fd, &index->meta, old_key) != 0 ||
         btree_insert(index->fd, &index->meta, new_key, new_row_id) != 0)) {
        fprintf(stderr, "[server] index of '%s' not updated: key %d -> %d\n",
                req->table_name, old_key, new_key);
    }

    protocol_response_append(&rb, "OK\nUPDATED 1\n");
    append_metrics(&rb, srv);
    protocol_response_append(&rb, "END\n");
    protocol_response_send(&rb, client_fd);
    protocol_response_free(&rb);
}

// ============================================================================
// handler_trace_start
// ============================================================================

void handler_trace_start(Server *srv, int client_fd) {
    ResponseBuf rb;
    protocol_response_init(&rb);
    trace_start(srv->trace);
    protocol_response_append(&rb, "OK\n");
    protocol_response_append(&rb, "TRACE_STARTED\n");
    append_metrics(&rb, srv);
    protocol_response_append(&rb, "END\n");
    protocol_response_send(&rb, client_fd);
    protocol_response_free(&rb);
}

// ============================================================================
// handler_trace_stop
// ============================================================================

void handler_trace_stop(Server *srv, int client_fd) {
    trace_stop(srv->trace);

    ResponseBuf rb;
    protocol_response_init(&rb);

    protocol_response_append(&rb, "OK\n");

    char count_line[64];
    snprintf(count_line, sizeof(count_line),
             "TRACE_EVENTS %d %d\n", srv->trace->count, srv->bm.pool.num_frames);
    protocol_response_append(&rb, count_line);

    for (int i = 0; i < srv->trace->count; i++) {
        TraceEvent *ev = &srv->trace->events[i];
        char event_line[192];
        snprintf(event_line, sizeof(event_line),
                 "EVENT %lld %s %d %d %d %d\n",
                 ev->timestamp, ev->table, ev->page_id,
                 ev->hit, ev->frame_id, ev->evicted_frame);
        protocol_response_append(&rb, event_line);

        for (int j = 0; j < ev->n_frames; j++) {
            FrameSnapshot *frame = &ev->frames[j];
            char frame_line[256];
            const char *table_name = (frame->state == FRAME_FREE) ? "." : frame->table;
            snprintf(frame_line, sizeof(frame_line),
                     "FRAME %d %d %s %d %d %d %d %lld\n",
                     frame->frame_id, frame->state, table_name, frame->page_id,
                     frame->dirty, frame->pin_count, frame->ref_bit, frame->last_access);
            protocol_response_append(&rb, frame_line);
        }
    }

    append_metrics(&rb, srv);
    protocol_response_append(&rb, "END\n");
    protocol_response_send(&rb, client_fd);
    protocol_response_free(&rb);
}

// ============================================================================
// handler_trace_clear
// ============================================================================

void handler_trace_clear(Server *srv, int client_fd) {
    ResponseBuf rb;
    protocol_response_init(&rb);
    trace_clear(srv->trace);
    protocol_response_append(&rb, "OK\n");
    protocol_response_append(&rb, "TRACE_CLEARED\n");
    append_metrics(&rb, srv);
    protocol_response_append(&rb, "END\n");
    protocol_response_send(&rb, client_fd);
    protocol_response_free(&rb);
}

void handler_index_lookup(Server *srv, int client_fd, Request *req) {
    ResponseBuf rb;
    IndexHandle *handle;
    Schema schema;
    int key;
    int row_id;

    protocol_response_init(&rb);

    if (req->table_name[0] == '\0' || req->args[0] == '\0') {
        protocol_response_append(&rb, "ERR INVALID_ARGS missing table or key\n");
        append_metrics(&rb, srv);
        protocol_response_append(&rb, "END\n");
        protocol_response_send(&rb, client_fd);
        protocol_response_free(&rb);
        return;
    }

    handle = get_or_open_index(srv, req->table_name, &schema);

    if (!handle) {
        char line[160];

        snprintf(line, sizeof(line), "ERR ERROR no index for table %s\n", req->table_name);
        protocol_response_append(&rb, line);
        append_metrics(&rb, srv);
        protocol_response_append(&rb, "END\n");
        protocol_response_send(&rb, client_fd);
        protocol_response_free(&rb);
        return;
    }

    key = atoi(req->args);
    row_id = btree_search(handle->fd, &handle->meta, key);

    protocol_response_append(&rb, "OK\n");
    if (row_id < 0) {
        protocol_response_append(&rb, "NOT_FOUND\n");
    } else {
        char line[64];

        snprintf(line, sizeof(line), "ROW_ID %d\n", row_id);
        protocol_response_append(&rb, line);
    }
    append_metrics(&rb, srv);
    protocol_response_append(&rb, "END\n");
    protocol_response_send(&rb, client_fd);
    protocol_response_free(&rb);
}

void handler_get(Server *srv, int client_fd, Request *req) {
    ResponseBuf rb;
    int page_id;
    int slot_id;
    protocol_response_init(&rb);

    if (req->table_name[0] == '\0' || req->args[0] == '\0') {
        protocol_response_append(&rb, "ERR INVALID_ARGS missing table or row id\n");
    } else if (get_num_pages(srv->data_dir, req->table_name) == 0) {
        protocol_response_append(&rb, "ERR TABLE_NOT_FOUND table does not exist\n");
    } else {
        char *page = fetch_live_row(srv, req->table_name, atoi(req->args),
                                    &page_id, &slot_id);

        protocol_response_append(&rb, "OK\n");
        if (!page) {
            protocol_response_append(&rb, "NOT_FOUND\n");
        } else {
            char line[48];
            int  size = get_row_size(page, slot_id);

            snprintf(line, sizeof(line), "%d %d\n", encode_rowid(page_id, slot_id), size);
            protocol_response_append(&rb, line);
            protocol_response_append_binary(&rb, read_row(page, slot_id), size);
            bm_unpin_page(&srv->bm, req->table_name, page_id, 0);
        }
    }

    append_metrics(&rb, srv);
    protocol_response_append(&rb, "END\n");
    protocol_response_send(&rb, client_fd);
    protocol_response_free(&rb);
}

void handler_drop_table(Server *srv, int client_fd, Request *req) {
    ResponseBuf rb;
    char db_path[PATH_MAX];
    char idx_path[PATH_MAX];
    char schema_path[PATH_MAX];
    int db_removed;

    protocol_response_init(&rb);

    if (req->table_name[0] == '\0') {
        protocol_response_append(&rb, "ERR ERROR table not found\n");
        protocol_response_append(&rb, "END\n");
        protocol_response_send(&rb, client_fd);
        protocol_response_free(&rb);
        return;
    }

    if (build_table_path(db_path, sizeof(db_path), srv->data_dir, req->table_name, ".db") != 0 ||
        access(db_path, F_OK) != 0) {
        protocol_response_append(&rb, "ERR ERROR table not found\n");
        protocol_response_append(&rb, "END\n");
        protocol_response_send(&rb, client_fd);
        protocol_response_free(&rb);
        return;
    }

    build_table_path(idx_path, sizeof(idx_path), srv->data_dir, req->table_name, ".idx");
    build_table_path(schema_path, sizeof(schema_path), srv->data_dir, req->table_name, ".schema");

    // Forget cached index pages too, or they would be flushed to a new file later.
    char idx_name[MAX_TABLE_NAME + sizeof(INDEX_SUFFIX)];
    snprintf(idx_name, sizeof(idx_name), "%s%s", req->table_name, INDEX_SUFFIX);

    close_index_handle(&srv->im, req->table_name);
    discard_buffered_table_pages(&srv->bm, req->table_name);
    discard_buffered_table_pages(&srv->bm, idx_name);

    db_removed = remove(db_path);
    remove(idx_path);
    remove(schema_path);

    if (db_removed != 0) {
        protocol_response_append(&rb, "ERR IO_ERROR failed to remove table\n");
        protocol_response_append(&rb, "END\n");
        protocol_response_send(&rb, client_fd);
        protocol_response_free(&rb);
        return;
    }

    protocol_response_append(&rb, "OK\n");
    protocol_response_append(&rb, "END\n");
    protocol_response_send(&rb, client_fd);
    protocol_response_free(&rb);
}

void handler_btree_dump(Server *srv, int client_fd, Request *req) {
    ResponseBuf rb;
    Schema schema;
    IndexHandle *handle;
    int queue[4096];
    int levels[4096];
    int head = 0;
    int tail = 0;
    int n_nodes = 0;

    protocol_response_init(&rb);

    if (req->table_name[0] == '\0') {
        protocol_response_append(&rb, "ERR INVALID_ARGS missing table name\n");
        protocol_response_append(&rb, "END\n");
        protocol_response_send(&rb, client_fd);
        protocol_response_free(&rb);
        return;
    }

    handle = get_or_open_index(srv, req->table_name, &schema);
    if (!handle) {
        char line[160];

        snprintf(line, sizeof(line), "ERR ERROR no index for table %s\n", req->table_name);
        protocol_response_append(&rb, line);
        protocol_response_append(&rb, "END\n");
        protocol_response_send(&rb, client_fd);
        protocol_response_free(&rb);
        return;
    }

    protocol_response_append(&rb, "OK\n");

    {
        char line[128];

        snprintf(line, sizeof(line), "BTREE_DUMP %s\n", req->table_name);
        protocol_response_append(&rb, line);
        snprintf(line, sizeof(line), "HEIGHT %d\n", handle->meta.height);
        protocol_response_append(&rb, line);
        snprintf(line, sizeof(line), "N_ENTRIES %d\n", handle->meta.n_entries);
        protocol_response_append(&rb, line);

        if (handle->meta.root_page_id > 0) {
            queue[tail] = handle->meta.root_page_id;
            levels[tail] = 0;
            tail++;
        }

        while (head < tail) {
            BTreeNode node;
            int page_id = queue[head];
            int level = levels[head];

            head++;

            if (btree_read_node(handle->fd, page_id, &node) != 0) {
                continue;
            }

            n_nodes++;

            if (node.type == BTREE_INTERNAL) {
                for (int i = 0; i < node.n_keys + 1 && tail < 4096; i++) {
                    queue[tail] = node.children[i];
                    levels[tail] = level + 1;
                    tail++;
                }
            }
        }

        snprintf(line, sizeof(line), "N_NODES %d\n", n_nodes);
        protocol_response_append(&rb, line);

        for (int i = 0; i < tail; i++) {
            BTreeNode node;
            // Each number takes at most 12 characters, including the comma
            char keys[(BTREE_ORDER + 1) * 12 + 4];
            char children[sizeof(keys)];
            char row_ids[sizeof(keys)];
            char node_line[3 * sizeof(keys) + 256];

            if (btree_read_node(handle->fd, queue[i], &node) != 0) {
                continue;
            }

            append_int_list(keys, sizeof(keys), node.keys, node.n_keys);
            if (node.type == BTREE_INTERNAL) {
                append_int_list(children, sizeof(children), node.children, node.n_keys + 1);
                append_int_list(row_ids, sizeof(row_ids), node.row_ids, 0);
            } else {
                append_int_list(children, sizeof(children), node.children, 0);
                append_int_list(row_ids, sizeof(row_ids), node.row_ids, node.n_keys);
            }

            snprintf(
                node_line,
                sizeof(node_line),
                "NODE page_id=%d type=%s level=%d n_keys=%d keys=%s children=%s row_ids=%s next_leaf=%d\n",
                queue[i],
                node.type == BTREE_INTERNAL ? "INTERNAL" : "LEAF",
                levels[i],
                node.n_keys,
                keys,
                children,
                row_ids,
                node.type == BTREE_LEAF ? node.next_leaf : -1
            );
            protocol_response_append(&rb, node_line);
        }
    }

    append_metrics(&rb, srv);
    protocol_response_append(&rb, "END\n");
    protocol_response_send(&rb, client_fd);
    protocol_response_free(&rb);
}
