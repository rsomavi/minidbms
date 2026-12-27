// index_buffer.c - disk reads with and without buffering the index pages
//
// Build: make        Run: ./index_buffer > index_buffer.csv
//
// Every configuration has the same number of frames. In "direct" mode all of
// them hold data pages; in "buffered" mode data and index pages share them.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../storage-engine/heap.h"

#define N_ROWS     20000
#define N_LOOKUPS  5000
#define SCAN_EVERY 500    // mixed workload: one full scan every 500 lookups

static char dir[64];
static int  row_ids[N_ROWS];

static void build_table(void) {
    static BufferManager bm;
    static IndexManager  im;
    static Schema schema;
    char text[100], row[256];
    memset(text, 'x', sizeof(text));

    strcpy(schema.table_name, "t");
    schema.num_columns = 2;
    schema.columns[0] = (ColumnDef){ "id",   TYPE_INT,     4,   0, 1 };
    schema.columns[1] = (ColumnDef){ "text", TYPE_VARCHAR, 100, 0, 0 };
    schema_save(&schema, dir);

    bm_init(&bm, 1024, dir, policy_lru_create());
    index_manager_init(&im, dir);
    index_manager_set_buffer(&im, &bm, 1);
    index_manager_open(&im, "t");
    for (int k = 0; k < N_ROWS; k++) {
        void *values[] = { &k, text };
        int   sizes[]  = { 4, sizeof(text) };
        int   size     = 0;
        row_serialize(&schema, values, sizes, row, sizeof(row), &size);
        row_ids[k] = heap_insert_bm_indexed(dir, "t", &schema, row, size, &bm, &im);
        if (row_ids[k] < 0) { fprintf(stderr, "insert failed\n"); exit(1); }
    }
    IndexHandle *h = index_manager_get(&im, "t");
    fprintf(stderr, "%d rows, %d data pages, %d index pages, height %d\n",
            N_ROWS, get_num_pages(dir, "t") - 1, h->meta.next_free_page, h->meta.height);
    bm_destroy(&bm);
    index_manager_close_all(&im);
}

static void run(const char *workload, const char *policy, int frames, int buffered) {
    static BufferManager bm;
    static IndexManager  im;
    int num_pages = get_num_pages(dir, "t");

    bm_init(&bm, frames, dir, strcmp(policy, "lru") == 0
                              ? policy_lru_create() : policy_clock_create(frames));
    index_manager_init(&im, dir);
    index_manager_set_buffer(&im, &bm, buffered);
    index_manager_open(&im, "t");
    IndexHandle *h = index_manager_get(&im, "t");
    bm_reset_metrics(&bm);
    srand(7);

    for (int i = 0; i < N_LOOKUPS; i++) {
        int key    = rand() % N_ROWS;
        int row_id = btree_search(h->fd, &h->meta, key);
        if (row_id != row_ids[key]) { fprintf(stderr, "wrong row id\n"); exit(1); }
        bm_fetch_page(&bm, "t", decode_rowid_page(row_id));
        bm_unpin_page(&bm, "t", decode_rowid_page(row_id), 0);

        if (strcmp(workload, "mixed") == 0 && i % SCAN_EVERY == SCAN_EVERY - 1) {
            for (int p = 1; p < num_pages; p++) {
                bm_fetch_page(&bm, "t", p);
                bm_unpin_page(&bm, "t", p, 0);
            }
        }
    }

    long long index_reads = bm.index_misses + bm.index_direct_reads;
    long long total       = bm_get_disk_reads(&bm);
    printf("%s,%s,%d,%s,%lld,%lld,%lld\n", workload, policy, frames,
           buffered ? "buffered" : "direct", total - index_reads, index_reads, total);
    bm_destroy(&bm);
    index_manager_close_all(&im);
}

int main(void) {
    const char *workloads[] = { "lookups", "mixed" };
    const char *policies[]  = { "lru", "clock" };
    int frames[] = { 16, 64, 256, 1024 };

    strcpy(dir, "/tmp/index_buffer_XXXXXX");
    if (!mkdtemp(dir)) return 1;
    build_table();

    printf("workload,policy,frames,index,data_reads,index_reads,total_reads\n");
    for (int w = 0; w < 2; w++)
        for (int p = 0; p < 2; p++)
            for (int f = 0; f < 4; f++)
                for (int b = 0; b < 2; b++)
                    run(workloads[w], policies[p], frames[f], b);

    char cmd[96];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
    return system(cmd) != 0;
}
