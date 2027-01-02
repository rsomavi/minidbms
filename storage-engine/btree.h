#ifndef BTREE_H
#define BTREE_H

#include "page.h"
#include "buffer_manager.h"

// Keys per node: the largest value that fits in a page.
// A node takes 12 * BTREE_ORDER + 16 bytes, so 340 keys use all 4096.
#define BTREE_ORDER 340
#define BTREE_MAX_HEIGHT 32

#define BTREE_INTERNAL 0
#define BTREE_LEAF     1

typedef struct {
    int type;
    int n_keys;
    int keys[BTREE_ORDER];
    int children[BTREE_ORDER + 1];
    int row_ids[BTREE_ORDER];
    int next_leaf;
} BTreeNode;

_Static_assert(sizeof(BTreeNode) <= PAGE_SIZE, "a B+ tree node must fit in a page");

typedef struct {
    int root_page_id;
    int n_entries;
    int height;
    int key_type;
    int next_free_page;
} BTreeMeta;

// Links an open index file to the buffer manager.
//   buffered=1: pages go through the buffer pool as "<table>.idx"
//   buffered=0: pages are read and written directly; reads are only counted
// A file that was never attached is accessed directly and not counted.
// Returns 0 on success, -1 if there is no room or the name is too long.
int btree_attach(int fd, BufferManager *bm, const char *table_name, int buffered);
void btree_detach(int fd);

int btree_open(const char *data_dir, const char *table_name);
int btree_read_meta(int fd, BTreeMeta *meta);
int btree_write_meta(int fd, const BTreeMeta *meta);
int btree_read_node(int fd, int page_id, BTreeNode *node);
int btree_write_node(int fd, int page_id, const BTreeNode *node);
int btree_alloc_page(int fd, BTreeMeta *meta);
int btree_init(const char *data_dir, const char *table_name);
int btree_search(int fd, const BTreeMeta *meta, int key);
int btree_insert(int fd, BTreeMeta *meta, int key, int row_id);
int btree_delete(int fd, BTreeMeta *meta, int key);

#endif /* BTREE_H */
