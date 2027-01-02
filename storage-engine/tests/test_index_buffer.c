// test_index_buffer.c - B+ tree pages going through the buffer pool
// Build and run: make test_index_buffer && ./test_index_buffer

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../index_manager.h"

#define N_KEYS 120000  // large enough for internal nodes to split
#define N_OPS  300000

static int  passed = 0;
static int  failed = 0;
static char dir[64];

static void check(int cond, const char *msg) {
    printf("  %s: %s\n", cond ? "PASS" : "FAIL", msg);
    if (cond) passed++; else failed++;
}

static EvictionPolicy *make_policy(const char *name, int frames) {
    if (strcmp(name, "lru") == 0)   return policy_lru_create();
    if (strcmp(name, "clock") == 0) return policy_clock_create(frames);
    return policy_nocache_create();
}

static void start(BufferManager *bm, IndexManager *im,
                  const char *policy, int frames, int buffered) {
    bm_init(bm, frames, dir, make_policy(policy, frames));
    index_manager_init(im, dir);
    index_manager_set_buffer(im, bm, buffered);
}

static void stop(BufferManager *bm, IndexManager *im) {
    bm_destroy(bm);
    index_manager_close_all(im);
}

static int matches(IndexHandle *h, const int *expected) {
    for (int k = 0; k < N_KEYS; k++)
        if (btree_search(h->fd, &h->meta, k) != expected[k]) return 0;
    return 1;
}

// Random inserts and deletes, checked against a plain array, then reopened.
static void test_random_ops(const char *policy, int frames, int buffered) {
    static BufferManager bm;
    static IndexManager  im;
    static int expected[N_KEYS];
    char msg[128];
    int ok = 1;

    snprintf(msg, sizeof(msg), "%s/t.idx", dir);
    unlink(msg);
    for (int k = 0; k < N_KEYS; k++) expected[k] = -1;
    srand(42);

    start(&bm, &im, policy, frames, buffered);
    index_manager_open(&im, "t");
    IndexHandle *h = index_manager_get(&im, "t");

    for (int i = 0; i < N_OPS; i++) {
        int k = rand() % N_KEYS;
        if (rand() % 4) {
            int rc = btree_insert(h->fd, &h->meta, k, i);
            ok &= rc == (expected[k] >= 0);   // 1 = duplicate, 0 = inserted
            if (expected[k] < 0) expected[k] = i;
        } else {
            int rc = btree_delete(h->fd, &h->meta, k);
            ok &= rc == (expected[k] >= 0 ? 0 : -1);
            expected[k] = -1;
        }
    }
    ok &= matches(h, expected);
    ok &= bp_count_pinned(&bm.pool) == 0;
    ok &= h->meta.height == 3;
    stop(&bm, &im);

    // Everything must have reached the file.
    start(&bm, &im, policy, frames, !buffered);
    index_manager_open(&im, "t");
    ok &= matches(index_manager_get(&im, "t"), expected);
    stop(&bm, &im);

    snprintf(msg, sizeof(msg), "random ops + reopen: %s, %d frames, %s",
             policy, frames, buffered ? "buffered" : "direct");
    check(ok, msg);
}

static void test_counters(void) {
    static BufferManager bm;
    static IndexManager  im;

    start(&bm, &im, "lru", 64, 1);
    index_manager_open(&im, "t");
    IndexHandle *h = index_manager_get(&im, "t");
    bm_reset_metrics(&bm);
    btree_search(h->fd, &h->meta, 5);
    long long refs = bm.index_hits + bm.index_misses;
    check(refs == h->meta.height, "one page reference per tree level");
    long long misses = bm.index_misses;
    btree_search(h->fd, &h->meta, 5);
    check(bm.index_misses == misses, "repeated lookup needs no disk read");
    check(bm.index_direct_reads == 0, "buffered mode never bypasses the pool");
    stop(&bm, &im);

    start(&bm, &im, "lru", 64, 0);
    index_manager_open(&im, "t");
    h = index_manager_get(&im, "t");
    bm_reset_metrics(&bm);
    btree_search(h->fd, &h->meta, 5);
    btree_search(h->fd, &h->meta, 5);
    check(bm.index_direct_reads == 2 * h->meta.height,
          "direct mode reads every level from disk every time");
    check(bm_get_hits(&bm) + bm_get_misses(&bm) == 0,
          "direct mode does not touch the pool");
    check(bm_get_disk_reads(&bm) == bm.index_direct_reads,
          "disk reads include direct index reads");
    stop(&bm, &im);
}

int main(void) {
    const char *policies[] = { "lru", "clock", "nocache" };
    int frames[] = { 1, 2, 5, 64 };

    strcpy(dir, "/tmp/test_ib_XXXXXX");
    if (!mkdtemp(dir)) return 1;

    test_random_ops("lru", 2, 0);
    for (int p = 0; p < 3; p++)
        for (int f = 0; f < 4; f++)
            test_random_ops(policies[p], frames[f], 1);
    test_counters();

    char cmd[128];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
    if (system(cmd) != 0) return 1;
    printf("\n=== RESULT: %d passed, %d failed ===\n", passed, failed);
    return failed > 0;
}
