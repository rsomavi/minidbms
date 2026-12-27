#ifndef INDEX_MANAGER_H
#define INDEX_MANAGER_H

#include "btree.h"

#define MAX_INDEXED_TABLES 64

typedef struct {
    char      table_name[64];
    int       fd;
    BTreeMeta meta;
} IndexHandle;

typedef struct {
    IndexHandle handles[MAX_INDEXED_TABLES];
    int         n_handles;
    char        data_dir[256];
    BufferManager *bm;        // NULL: indexes are accessed directly
    int         buffered;     // 1: index pages go through the buffer pool
} IndexManager;

void index_manager_init(IndexManager *im, const char *data_dir);

// Chooses how indexes opened from now on access their pages.
// buffered=1 shares the buffer pool with data pages; buffered=0 bypasses it.
void index_manager_set_buffer(IndexManager *im, BufferManager *bm, int buffered);

int index_manager_open(IndexManager *im, const char *table_name);
IndexHandle *index_manager_get(IndexManager *im, const char *table_name);
void index_manager_close_all(IndexManager *im);

#endif /* INDEX_MANAGER_H */
