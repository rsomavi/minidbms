#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../btree.h"
#include "../buffer_manager.h"
#include "../eviction_policy.h"
#include "../heap.h"
#include "../index_manager.h"
#include "../schema.h"

static int tests_passed = 0;
static int tests_failed = 0;
static char TEST_DIR[64];

#define ASSERT(cond, msg) do { \
    if (!(cond)) { \
        printf("    FAIL: %s (linea %d)\n", msg, __LINE__); \
        tests_failed++; \
        return 0; \
    } \
} while (0)

#define ASSERT_INT(expected, actual, msg) do { \
    if ((expected) != (actual)) { \
        printf("    FAIL: %s — esperado %ld, obtenido %ld (linea %d)\n", \
               msg, (long)(expected), (long)(actual), __LINE__); \
        tests_failed++; \
        return 0; \
    } \
} while (0)

#define ASSERT_MEM(expected, actual, size, msg) do { \
    if (memcmp((expected), (actual), (size)) != 0) { \
        printf("    FAIL: %s — buffers difieren (linea %d)\n", msg, __LINE__); \
        tests_failed++; \
        return 0; \
    } \
} while (0)

#define RUN_TEST(fn) do { \
    printf("  %-65s", #fn); \
    fflush(stdout); \
    cleanup_files(); \
    int _result = fn(); \
    if (_result) { printf("PASS\n"); tests_passed++; } \
    else         { printf("(ver arriba)\n"); } \
} while (0)

static void cleanup_files(void) {
    char cmd[256];

    snprintf(cmd, sizeof(cmd), "rm -f %s/*.idx 2>/dev/null", TEST_DIR);
    system(cmd);
    snprintf(cmd, sizeof(cmd), "rm -f %s/*.db 2>/dev/null", TEST_DIR);
    system(cmd);
}

static int open_initialized_tree(const char *table_name, int *fd, BTreeMeta *meta) {
    *fd = btree_open(TEST_DIR, table_name);
    if (*fd < 0) {
        return -1;
    }

    if (btree_read_meta(*fd, meta) != 0) {
        close(*fd);
        *fd = -1;
        return -1;
    }

    return 0;
}

static BTreeNode make_leaf_node(int n_keys) {
    BTreeNode node;

    memset(&node, 0, sizeof(node));
    node.type = BTREE_LEAF;
    node.n_keys = n_keys;
    node.next_leaf = -1;
    for (int i = 0; i < n_keys; i++) {
        node.keys[i] = (i + 1) * 10;
        node.row_ids[i] = 1000 + i;
    }

    return node;
}

static BTreeNode make_internal_node(void) {
    BTreeNode node;

    memset(&node, 0, sizeof(node));
    node.type = BTREE_INTERNAL;
    node.n_keys = 2;
    node.keys[0] = 20;
    node.keys[1] = 40;
    node.children[0] = 2;
    node.children[1] = 3;
    node.children[2] = 4;
    node.next_leaf = -1;

    return node;
}

static Schema make_pk_schema(const char *table_name) {
    Schema schema;

    memset(&schema, 0, sizeof(schema));
    strncpy(schema.table_name, table_name, sizeof(schema.table_name) - 1);
    schema.table_name[sizeof(schema.table_name) - 1] = '\0';
    schema.num_columns = 2;

    strcpy(schema.columns[0].name, "id");
    schema.columns[0].type = TYPE_INT;
    schema.columns[0].max_size = 4;
    schema.columns[0].nullable = 0;
    schema.columns[0].is_primary_key = 1;

    strcpy(schema.columns[1].name, "name");
    schema.columns[1].type = TYPE_VARCHAR;
    schema.columns[1].max_size = 32;
    schema.columns[1].nullable = 1;
    schema.columns[1].is_primary_key = 0;

    return schema;
}

static Schema make_no_pk_schema(const char *table_name) {
    Schema schema = make_pk_schema(table_name);
    schema.columns[0].is_primary_key = 0;
    return schema;
}

static BufferManager *make_bm_nocache(void) {
    BufferManager *bm = malloc(sizeof(BufferManager));

    if (!bm) {
        return NULL;
    }

    if (bm_init(bm, 8, TEST_DIR, policy_nocache_create()) != 0) {
        free(bm);
        return NULL;
    }

    return bm;
}

static void destroy_bm(BufferManager *bm) {
    if (!bm) {
        return;
    }

    bm_destroy(bm);
    free(bm);
}

static int serialize_pk_row(const Schema *schema, int id, const char *name,
                            char *buf, int *out_size) {
    void *values[2];
    int sizes[2];

    values[0] = &id;
    sizes[0] = 4;
    values[1] = (void *)name;
    sizes[1] = name ? (int)strlen(name) : 0;

    return row_serialize(schema, values, sizes, buf, PAGE_SIZE, out_size);
}

// Ascending inserts needed to split a full root and reach height 3.
#define ROOT_SPLIT_KEYS (BTREE_ORDER + 1 + BTREE_ORDER * (BTREE_ORDER / 2))

static int insert_keys(int fd, BTreeMeta *meta, const int *keys, int count, int row_id_base) {
    for (int i = 0; i < count; i++) {
        int rc = btree_insert(fd, meta, keys[i], row_id_base + keys[i]);
        if (rc != 0) {
            return rc;
        }
    }

    return 0;
}

static int assert_search_keys(int fd, const BTreeMeta *meta, const int *keys, int count, int row_id_base) {
    for (int i = 0; i < count; i++) {
        ASSERT_INT(row_id_base + keys[i], btree_search(fd, meta, keys[i]), "busqueda devuelve row_id esperado");
    }

    return 1;
}

static int make_permutation(int *keys, int count, int step) {
    if (count <= 0 || step <= 0) {
        return -1;
    }

    for (int i = 0; i < count; i++) {
        keys[i] = ((i * step) % count) + 1;
    }

    return 0;
}

static int assert_leaf_chain_sorted(int fd, const BTreeMeta *meta, int expected_count) {
    BTreeNode node;
    BTreeNode current;
    int page_id;
    int last_key = -1;
    int seen = 0;

    page_id = meta->root_page_id;
    ASSERT(page_id > 0, "root_page_id valido");

    ASSERT_INT(0, btree_read_node(fd, page_id, &node), "lee raiz para recorrer hojas");
    while (node.type == BTREE_INTERNAL) {
        page_id = node.children[0];
        ASSERT(page_id > 0, "child izquierdo valido");
        ASSERT_INT(0, btree_read_node(fd, page_id, &node), "desciende al leaf mas izquierdo");
    }

    while (1) {
        current = node;
        ASSERT_INT(BTREE_LEAF, current.type, "cadena next_leaf solo contiene hojas");

        for (int i = 0; i < current.n_keys; i++) {
            ASSERT(current.keys[i] > last_key, "keys en cadena de hojas estan ordenadas");
            last_key = current.keys[i];
            seen++;
        }

        if (current.next_leaf < 0) {
            break;
        }

        ASSERT_INT(0, btree_read_node(fd, current.next_leaf, &node), "lee siguiente hoja");
    }

    ASSERT_INT(expected_count, seen, "cadena de hojas cubre todas las claves insertadas");
    return 1;
}

static int test_btree_open_creates_file(void) {
    char path[128];
    int fd;

    snprintf(path, sizeof(path), "%s/users.idx", TEST_DIR);
    ASSERT(access(path, F_OK) != 0, "archivo idx no existe antes de btree_open");

    fd = btree_open(TEST_DIR, "users");
    ASSERT(fd >= 0, "btree_open crea y abre el archivo");
    close(fd);

    ASSERT(access(path, F_OK) == 0, "archivo idx existe despues de btree_open");
    return 1;
}

static int test_btree_init_creates_valid_file(void) {
    char path[128];
    struct stat st;

    ASSERT_INT(0, btree_init(TEST_DIR, "users"), "btree_init retorna 0");

    snprintf(path, sizeof(path), "%s/users.idx", TEST_DIR);
    ASSERT_INT(0, stat(path, &st), "stat del archivo idx retorna 0");
    ASSERT_INT(PAGE_SIZE * 2, st.st_size, "archivo inicial tiene 2 paginas");
    return 1;
}

static int test_btree_init_meta_defaults(void) {
    BTreeMeta meta;
    int fd;

    ASSERT_INT(0, btree_init(TEST_DIR, "users"), "btree_init retorna 0");
    ASSERT_INT(0, open_initialized_tree("users", &fd, &meta), "abre arbol inicializado");

    ASSERT_INT(1, meta.root_page_id, "root_page_id inicial");
    ASSERT_INT(0, meta.n_entries, "n_entries inicial");
    ASSERT_INT(1, meta.height, "height inicial");
    ASSERT_INT(0, meta.key_type, "key_type inicial");
    ASSERT_INT(2, meta.next_free_page, "next_free_page inicial");

    close(fd);
    return 1;
}

static int test_btree_init_root_is_empty_leaf(void) {
    BTreeNode root;
    int fd;

    ASSERT_INT(0, btree_init(TEST_DIR, "users"), "btree_init retorna 0");
    fd = btree_open(TEST_DIR, "users");
    ASSERT(fd >= 0, "btree_open retorna fd valido");

    ASSERT_INT(0, btree_read_node(fd, 1, &root), "lee nodo raiz");
    ASSERT_INT(BTREE_LEAF, root.type, "raiz inicial es leaf");
    ASSERT_INT(0, root.n_keys, "raiz inicial vacia");
    ASSERT_INT(-1, root.next_leaf, "next_leaf inicial");

    close(fd);
    return 1;
}

static int test_meta_roundtrip_persists_fields(void) {
    BTreeMeta meta;
    BTreeMeta loaded;
    int fd;

    ASSERT_INT(0, btree_init(TEST_DIR, "users"), "btree_init retorna 0");
    fd = btree_open(TEST_DIR, "users");
    ASSERT(fd >= 0, "btree_open retorna fd valido");

    meta.root_page_id = 7;
    meta.n_entries = 123;
    meta.height = 3;
    meta.key_type = 0;
    meta.next_free_page = 22;

    ASSERT_INT(0, btree_write_meta(fd, &meta), "btree_write_meta retorna 0");
    ASSERT_INT(0, btree_read_meta(fd, &loaded), "btree_read_meta retorna 0");
    ASSERT_MEM(&meta, &loaded, sizeof(BTreeMeta), "roundtrip de metadata");

    close(fd);
    return 1;
}

static int test_meta_write_zero_fills_page(void) {
    char page[PAGE_SIZE];
    BTreeMeta meta;
    int fd;

    ASSERT_INT(0, btree_init(TEST_DIR, "users"), "btree_init retorna 0");
    fd = btree_open(TEST_DIR, "users");
    ASSERT(fd >= 0, "btree_open retorna fd valido");

    meta.root_page_id = 9;
    meta.n_entries = 8;
    meta.height = 2;
    meta.key_type = 0;
    meta.next_free_page = 12;

    ASSERT_INT(0, btree_write_meta(fd, &meta), "btree_write_meta retorna 0");
    ASSERT_INT(PAGE_SIZE, pread(fd, page, PAGE_SIZE, 0), "pread de pagina meta");

    for (int i = (int)sizeof(BTreeMeta); i < PAGE_SIZE; i++) {
        ASSERT_INT(0, (unsigned char)page[i], "resto de pagina meta en cero");
    }

    close(fd);
    return 1;
}

static int test_leaf_node_roundtrip(void) {
    BTreeNode node = make_leaf_node(3);
    BTreeNode loaded;
    int fd;

    ASSERT_INT(0, btree_init(TEST_DIR, "users"), "btree_init retorna 0");
    fd = btree_open(TEST_DIR, "users");
    ASSERT(fd >= 0, "btree_open retorna fd valido");

    ASSERT_INT(0, btree_write_node(fd, 1, &node), "escribe leaf");
    ASSERT_INT(0, btree_read_node(fd, 1, &loaded), "lee leaf");
    ASSERT_MEM(&node, &loaded, sizeof(BTreeNode), "roundtrip leaf");

    close(fd);
    return 1;
}

static int test_internal_node_roundtrip(void) {
    BTreeNode node = make_internal_node();
    BTreeNode loaded;
    BTreeMeta meta;
    int fd;
    int page_id;

    ASSERT_INT(0, btree_init(TEST_DIR, "users"), "btree_init retorna 0");
    ASSERT_INT(0, open_initialized_tree("users", &fd, &meta), "abre arbol inicializado");

    page_id = btree_alloc_page(fd, &meta);
    ASSERT_INT(2, page_id, "pagina interna asignada");
    ASSERT_INT(0, btree_write_node(fd, page_id, &node), "escribe internal");
    ASSERT_INT(0, btree_read_node(fd, page_id, &loaded), "lee internal");
    ASSERT_MEM(&node, &loaded, sizeof(BTreeNode), "roundtrip internal");

    close(fd);
    return 1;
}

static int test_node_write_zero_fills_page(void) {
    char page[PAGE_SIZE];
    BTreeNode node = make_leaf_node(2);
    int fd;

    ASSERT_INT(0, btree_init(TEST_DIR, "users"), "btree_init retorna 0");
    fd = btree_open(TEST_DIR, "users");
    ASSERT(fd >= 0, "btree_open retorna fd valido");

    ASSERT_INT(0, btree_write_node(fd, 1, &node), "escribe nodo");
    ASSERT_INT(PAGE_SIZE, pread(fd, page, PAGE_SIZE, PAGE_SIZE), "pread de pagina nodo");

    for (int i = (int)sizeof(BTreeNode); i < PAGE_SIZE; i++) {
        ASSERT_INT(0, (unsigned char)page[i], "resto de pagina nodo en cero");
    }

    close(fd);
    return 1;
}

static int test_read_meta_from_empty_file_fails(void) {
    int fd = btree_open(TEST_DIR, "users");

    ASSERT(fd >= 0, "btree_open retorna fd valido");
    ASSERT_INT(-1, btree_read_meta(fd, NULL), "btree_read_meta con NULL falla");
    close(fd);
    return 1;
}

static int test_read_meta_before_init_fails(void) {
    BTreeMeta meta;
    int fd = btree_open(TEST_DIR, "users");

    ASSERT(fd >= 0, "btree_open retorna fd valido");
    ASSERT_INT(-1, btree_read_meta(fd, &meta), "leer meta en archivo vacio falla");
    close(fd);
    return 1;
}

static int test_read_node_invalid_page_fails(void) {
    BTreeNode node;
    int fd;

    ASSERT_INT(0, btree_init(TEST_DIR, "users"), "btree_init retorna 0");
    fd = btree_open(TEST_DIR, "users");
    ASSERT(fd >= 0, "btree_open retorna fd valido");

    ASSERT_INT(-1, btree_read_node(fd, 5, &node), "leer pagina inexistente falla");

    close(fd);
    return 1;
}

static int test_write_node_page_zero_fails(void) {
    BTreeNode node = make_leaf_node(1);
    int fd;

    ASSERT_INT(0, btree_init(TEST_DIR, "users"), "btree_init retorna 0");
    fd = btree_open(TEST_DIR, "users");
    ASSERT(fd >= 0, "btree_open retorna fd valido");

    ASSERT_INT(-1, btree_write_node(fd, 0, &node), "page 0 reservada para metadata");
    close(fd);
    return 1;
}

static int test_alloc_page_returns_first_free_page(void) {
    BTreeMeta meta;
    int fd;

    ASSERT_INT(0, btree_init(TEST_DIR, "users"), "btree_init retorna 0");
    ASSERT_INT(0, open_initialized_tree("users", &fd, &meta), "abre arbol inicializado");

    ASSERT_INT(2, btree_alloc_page(fd, &meta), "primera pagina libre es 2");
    close(fd);
    return 1;
}

static int test_alloc_page_increments_next_free_page(void) {
    BTreeMeta meta;
    int fd;

    ASSERT_INT(0, btree_init(TEST_DIR, "users"), "btree_init retorna 0");
    ASSERT_INT(0, open_initialized_tree("users", &fd, &meta), "abre arbol inicializado");

    ASSERT_INT(2, btree_alloc_page(fd, &meta), "primera pagina asignada");
    ASSERT_INT(3, meta.next_free_page, "next_free_page incrementado");
    close(fd);
    return 1;
}

static int test_alloc_page_persists_next_free_page(void) {
    BTreeMeta meta;
    BTreeMeta loaded;
    int fd;

    ASSERT_INT(0, btree_init(TEST_DIR, "users"), "btree_init retorna 0");
    ASSERT_INT(0, open_initialized_tree("users", &fd, &meta), "abre arbol inicializado");

    ASSERT_INT(2, btree_alloc_page(fd, &meta), "primera pagina asignada");
    ASSERT_INT(0, btree_read_meta(fd, &loaded), "relee metadata");
    ASSERT_INT(3, loaded.next_free_page, "metadata persistida tras alloc");
    close(fd);
    return 1;
}

static int test_alloc_page_zeroes_new_page(void) {
    char page[PAGE_SIZE];
    BTreeMeta meta;
    int fd;
    int page_id;

    ASSERT_INT(0, btree_init(TEST_DIR, "users"), "btree_init retorna 0");
    ASSERT_INT(0, open_initialized_tree("users", &fd, &meta), "abre arbol inicializado");

    page_id = btree_alloc_page(fd, &meta);
    ASSERT_INT(2, page_id, "primera pagina asignada");
    ASSERT_INT(PAGE_SIZE, pread(fd, page, PAGE_SIZE, (off_t)page_id * PAGE_SIZE), "pread de nueva pagina");

    for (int i = 0; i < PAGE_SIZE; i++) {
        ASSERT_INT(0, (unsigned char)page[i], "nueva pagina inicializada en cero");
    }

    close(fd);
    return 1;
}

static int test_search_empty_tree_returns_minus_one(void) {
    BTreeMeta meta;
    int fd;

    ASSERT_INT(0, btree_init(TEST_DIR, "users"), "btree_init retorna 0");
    ASSERT_INT(0, open_initialized_tree("users", &fd, &meta), "abre arbol inicializado");

    ASSERT_INT(-1, btree_search(fd, &meta, 42), "buscar en arbol vacio retorna -1");
    close(fd);
    return 1;
}

static int test_search_finds_key_in_root_leaf(void) {
    BTreeMeta meta;
    BTreeNode root = make_leaf_node(4);
    int fd;

    ASSERT_INT(0, btree_init(TEST_DIR, "users"), "btree_init retorna 0");
    ASSERT_INT(0, open_initialized_tree("users", &fd, &meta), "abre arbol inicializado");

    root.keys[0] = 5;   root.row_ids[0] = 500;
    root.keys[1] = 15;  root.row_ids[1] = 1500;
    root.keys[2] = 25;  root.row_ids[2] = 2500;
    root.keys[3] = 35;  root.row_ids[3] = 3500;
    ASSERT_INT(0, btree_write_node(fd, 1, &root), "escribe leaf con datos");

    ASSERT_INT(2500, btree_search(fd, &meta, 25), "encuentra clave en raiz leaf");
    close(fd);
    return 1;
}

static int test_search_missing_key_in_leaf_returns_minus_one(void) {
    BTreeMeta meta;
    BTreeNode root = make_leaf_node(3);
    int fd;

    ASSERT_INT(0, btree_init(TEST_DIR, "users"), "btree_init retorna 0");
    ASSERT_INT(0, open_initialized_tree("users", &fd, &meta), "abre arbol inicializado");

    ASSERT_INT(0, btree_write_node(fd, 1, &root), "escribe leaf con datos");
    ASSERT_INT(-1, btree_search(fd, &meta, 99), "clave ausente retorna -1");
    close(fd);
    return 1;
}

static int test_search_descends_left_child(void) {
    BTreeMeta meta;
    BTreeNode root = make_internal_node();
    BTreeNode left = make_leaf_node(2);
    BTreeNode middle = make_leaf_node(2);
    BTreeNode right = make_leaf_node(2);
    int fd;

    ASSERT_INT(0, btree_init(TEST_DIR, "users"), "btree_init retorna 0");
    ASSERT_INT(0, open_initialized_tree("users", &fd, &meta), "abre arbol inicializado");

    left.keys[0] = 5;   left.row_ids[0] = 50;
    left.keys[1] = 10;  left.row_ids[1] = 100;
    middle.keys[0] = 20; middle.row_ids[0] = 200;
    middle.keys[1] = 30; middle.row_ids[1] = 300;
    right.keys[0] = 40; right.row_ids[0] = 400;
    right.keys[1] = 50; right.row_ids[1] = 500;

    ASSERT_INT(2, btree_alloc_page(fd, &meta), "asigna child izquierdo");
    ASSERT_INT(3, btree_alloc_page(fd, &meta), "asigna child medio");
    ASSERT_INT(4, btree_alloc_page(fd, &meta), "asigna child derecho");

    meta.root_page_id = 1;
    meta.height = 2;
    ASSERT_INT(0, btree_write_meta(fd, &meta), "persiste meta actualizada");
    ASSERT_INT(0, btree_write_node(fd, 1, &root), "escribe raiz internal");
    ASSERT_INT(0, btree_write_node(fd, 2, &left), "escribe hijo izquierdo");
    ASSERT_INT(0, btree_write_node(fd, 3, &middle), "escribe hijo medio");
    ASSERT_INT(0, btree_write_node(fd, 4, &right), "escribe hijo derecho");

    ASSERT_INT(100, btree_search(fd, &meta, 10), "busca en hijo izquierdo");
    close(fd);
    return 1;
}

static int test_search_descends_middle_child(void) {
    BTreeMeta meta;
    BTreeNode root = make_internal_node();
    BTreeNode left = make_leaf_node(1);
    BTreeNode middle = make_leaf_node(2);
    BTreeNode right = make_leaf_node(1);
    int fd;

    ASSERT_INT(0, btree_init(TEST_DIR, "users"), "btree_init retorna 0");
    ASSERT_INT(0, open_initialized_tree("users", &fd, &meta), "abre arbol inicializado");

    left.keys[0] = 10; left.row_ids[0] = 100;
    middle.keys[0] = 20; middle.row_ids[0] = 200;
    middle.keys[1] = 30; middle.row_ids[1] = 300;
    right.keys[0] = 40; right.row_ids[0] = 400;

    ASSERT_INT(2, btree_alloc_page(fd, &meta), "asigna child izquierdo");
    ASSERT_INT(3, btree_alloc_page(fd, &meta), "asigna child medio");
    ASSERT_INT(4, btree_alloc_page(fd, &meta), "asigna child derecho");

    meta.height = 2;
    ASSERT_INT(0, btree_write_meta(fd, &meta), "persiste meta");
    ASSERT_INT(0, btree_write_node(fd, 1, &root), "escribe raiz");
    ASSERT_INT(0, btree_write_node(fd, 2, &left), "escribe hijo izquierdo");
    ASSERT_INT(0, btree_write_node(fd, 3, &middle), "escribe hijo medio");
    ASSERT_INT(0, btree_write_node(fd, 4, &right), "escribe hijo derecho");

    ASSERT_INT(200, btree_search(fd, &meta, 20), "clave separadora va al hijo medio");
    close(fd);
    return 1;
}

static int test_search_descends_right_child(void) {
    BTreeMeta meta;
    BTreeNode root = make_internal_node();
    BTreeNode left = make_leaf_node(1);
    BTreeNode middle = make_leaf_node(1);
    BTreeNode right = make_leaf_node(2);
    int fd;

    ASSERT_INT(0, btree_init(TEST_DIR, "users"), "btree_init retorna 0");
    ASSERT_INT(0, open_initialized_tree("users", &fd, &meta), "abre arbol inicializado");

    left.keys[0] = 10; left.row_ids[0] = 100;
    middle.keys[0] = 30; middle.row_ids[0] = 300;
    right.keys[0] = 40; right.row_ids[0] = 400;
    right.keys[1] = 60; right.row_ids[1] = 600;

    ASSERT_INT(2, btree_alloc_page(fd, &meta), "asigna child izquierdo");
    ASSERT_INT(3, btree_alloc_page(fd, &meta), "asigna child medio");
    ASSERT_INT(4, btree_alloc_page(fd, &meta), "asigna child derecho");

    meta.height = 2;
    ASSERT_INT(0, btree_write_meta(fd, &meta), "persiste meta");
    ASSERT_INT(0, btree_write_node(fd, 1, &root), "escribe raiz");
    ASSERT_INT(0, btree_write_node(fd, 2, &left), "escribe hijo izquierdo");
    ASSERT_INT(0, btree_write_node(fd, 3, &middle), "escribe hijo medio");
    ASSERT_INT(0, btree_write_node(fd, 4, &right), "escribe hijo derecho");

    ASSERT_INT(600, btree_search(fd, &meta, 60), "busca en hijo derecho");
    close(fd);
    return 1;
}

static int test_search_invalid_meta_key_type_returns_minus_one(void) {
    BTreeMeta meta;
    int fd;

    ASSERT_INT(0, btree_init(TEST_DIR, "users"), "btree_init retorna 0");
    ASSERT_INT(0, open_initialized_tree("users", &fd, &meta), "abre arbol inicializado");

    meta.key_type = 99;
    ASSERT_INT(-1, btree_search(fd, &meta, 10), "tipo de clave invalido falla");
    close(fd);
    return 1;
}

static int test_search_invalid_child_pointer_returns_minus_one(void) {
    BTreeMeta meta;
    BTreeNode root = make_internal_node();
    int fd;

    ASSERT_INT(0, btree_init(TEST_DIR, "users"), "btree_init retorna 0");
    ASSERT_INT(0, open_initialized_tree("users", &fd, &meta), "abre arbol inicializado");

    root.children[1] = -1;
    meta.height = 2;
    ASSERT_INT(0, btree_write_meta(fd, &meta), "persiste meta");
    ASSERT_INT(0, btree_write_node(fd, 1, &root), "escribe raiz con puntero invalido");

    ASSERT_INT(-1, btree_search(fd, &meta, 20), "child invalido retorna -1");
    close(fd);
    return 1;
}

static int test_insert_into_empty_tree_search_finds_key(void) {
    BTreeMeta meta;
    int fd;

    ASSERT_INT(0, btree_init(TEST_DIR, "users"), "btree_init retorna 0");
    ASSERT_INT(0, open_initialized_tree("users", &fd, &meta), "abre arbol inicializado");

    ASSERT_INT(0, btree_insert(fd, &meta, 42, 4200), "insert en arbol vacio");
    ASSERT_INT(4200, btree_search(fd, &meta, 42), "search encuentra la clave insertada");

    close(fd);
    return 1;
}

static int test_insert_multiple_keys_ascending_all_searchable(void) {
    BTreeMeta meta;
    int fd;
    int keys[10];

    ASSERT_INT(0, btree_init(TEST_DIR, "users"), "btree_init retorna 0");
    ASSERT_INT(0, open_initialized_tree("users", &fd, &meta), "abre arbol inicializado");

    for (int i = 0; i < 10; i++) {
        keys[i] = i + 1;
    }

    ASSERT_INT(0, insert_keys(fd, &meta, keys, 10, 1000), "insert ascendente");
    ASSERT(assert_search_keys(fd, &meta, keys, 10, 1000), "todas las claves ascendentes son buscables");

    close(fd);
    return 1;
}

static int test_insert_multiple_keys_descending_all_searchable(void) {
    BTreeMeta meta;
    int fd;
    int keys[10];

    ASSERT_INT(0, btree_init(TEST_DIR, "users"), "btree_init retorna 0");
    ASSERT_INT(0, open_initialized_tree("users", &fd, &meta), "abre arbol inicializado");

    for (int i = 0; i < 10; i++) {
        keys[i] = 10 - i;
    }

    ASSERT_INT(0, insert_keys(fd, &meta, keys, 10, 2000), "insert descendente");
    ASSERT(assert_search_keys(fd, &meta, keys, 10, 2000), "todas las claves descendentes son buscables");

    close(fd);
    return 1;
}

static int test_insert_duplicate_key_returns_one(void) {
    BTreeMeta meta;
    int fd;

    ASSERT_INT(0, btree_init(TEST_DIR, "users"), "btree_init retorna 0");
    ASSERT_INT(0, open_initialized_tree("users", &fd, &meta), "abre arbol inicializado");

    ASSERT_INT(0, btree_insert(fd, &meta, 9, 900), "primer insert");
    ASSERT_INT(1, btree_insert(fd, &meta, 9, 901), "insert duplicado retorna 1");
    ASSERT_INT(900, btree_search(fd, &meta, 9), "row_id original se conserva");

    close(fd);
    return 1;
}

static int test_insert_until_leaf_split_creates_internal_root(void) {
    BTreeMeta meta;
    BTreeNode root;
    int fd;
    int keys[BTREE_ORDER + 1];

    ASSERT_INT(0, btree_init(TEST_DIR, "users"), "btree_init retorna 0");
    ASSERT_INT(0, open_initialized_tree("users", &fd, &meta), "abre arbol inicializado");

    for (int i = 0; i < BTREE_ORDER + 1; i++) {
        keys[i] = i + 1;
    }

    ASSERT_INT(0, insert_keys(fd, &meta, keys, BTREE_ORDER + 1, 3000), "insert hasta split de leaf");
    ASSERT_INT(0, btree_read_node(fd, meta.root_page_id, &root), "lee nueva raiz");
    ASSERT_INT(BTREE_INTERNAL, root.type, "raiz pasa a internal");
    ASSERT_INT(1, root.n_keys, "raiz internal tiene una clave");

    close(fd);
    return 1;
}

static int test_insert_after_leaf_split_both_halves_searchable(void) {
    BTreeMeta meta;
    int fd;
    int keys[BTREE_ORDER + 1];

    ASSERT_INT(0, btree_init(TEST_DIR, "users"), "btree_init retorna 0");
    ASSERT_INT(0, open_initialized_tree("users", &fd, &meta), "abre arbol inicializado");

    for (int i = 0; i < BTREE_ORDER + 1; i++) {
        keys[i] = i + 1;
    }

    ASSERT_INT(0, insert_keys(fd, &meta, keys, BTREE_ORDER + 1, 4000), "insert hasta split de leaf");
    ASSERT_INT(4001, btree_search(fd, &meta, 1), "busqueda funciona en mitad izquierda");
    ASSERT_INT(4000 + BTREE_ORDER + 1, btree_search(fd, &meta, BTREE_ORDER + 1), "busqueda funciona en mitad derecha");

    close(fd);
    return 1;
}

static int test_insert_after_leaf_split_next_leaf_chain_correct(void) {
    BTreeMeta meta;
    BTreeNode root;
    BTreeNode left;
    BTreeNode right;
    int fd;
    int keys[BTREE_ORDER + 1];

    ASSERT_INT(0, btree_init(TEST_DIR, "users"), "btree_init retorna 0");
    ASSERT_INT(0, open_initialized_tree("users", &fd, &meta), "abre arbol inicializado");

    for (int i = 0; i < BTREE_ORDER + 1; i++) {
        keys[i] = i + 1;
    }

    ASSERT_INT(0, insert_keys(fd, &meta, keys, BTREE_ORDER + 1, 5000), "insert hasta split de leaf");
    ASSERT_INT(0, btree_read_node(fd, meta.root_page_id, &root), "lee raiz");
    ASSERT_INT(0, btree_read_node(fd, root.children[0], &left), "lee hoja izquierda");
    ASSERT_INT(0, btree_read_node(fd, root.children[1], &right), "lee hoja derecha");
    ASSERT_INT(root.children[1], left.next_leaf, "left.next_leaf apunta a hoja derecha");
    ASSERT_INT(-1, right.next_leaf, "hoja derecha termina la cadena");

    close(fd);
    return 1;
}

static int test_insert_after_leaf_split_meta_n_entries_correct(void) {
    BTreeMeta meta;
    int fd;
    int keys[BTREE_ORDER + 1];

    ASSERT_INT(0, btree_init(TEST_DIR, "users"), "btree_init retorna 0");
    ASSERT_INT(0, open_initialized_tree("users", &fd, &meta), "abre arbol inicializado");

    for (int i = 0; i < BTREE_ORDER + 1; i++) {
        keys[i] = i + 1;
    }

    ASSERT_INT(0, insert_keys(fd, &meta, keys, BTREE_ORDER + 1, 6000), "insert hasta split de leaf");
    ASSERT_INT(BTREE_ORDER + 1, meta.n_entries, "meta.n_entries actualizado");

    close(fd);
    return 1;
}

static int test_insert_after_leaf_split_height_becomes_two(void) {
    BTreeMeta meta;
    int fd;
    int keys[BTREE_ORDER + 1];

    ASSERT_INT(0, btree_init(TEST_DIR, "users"), "btree_init retorna 0");
    ASSERT_INT(0, open_initialized_tree("users", &fd, &meta), "abre arbol inicializado");

    for (int i = 0; i < BTREE_ORDER + 1; i++) {
        keys[i] = i + 1;
    }

    ASSERT_INT(0, insert_keys(fd, &meta, keys, BTREE_ORDER + 1, 7000), "insert hasta split de leaf");
    ASSERT_INT(2, meta.height, "split de leaf eleva height a 2");

    close(fd);
    return 1;
}

static int test_insert_enough_keys_to_cause_root_split_height_becomes_three(void) {
    BTreeMeta meta;
    int fd;
    int keys[ROOT_SPLIT_KEYS];

    ASSERT_INT(0, btree_init(TEST_DIR, "users"), "btree_init retorna 0");
    ASSERT_INT(0, open_initialized_tree("users", &fd, &meta), "abre arbol inicializado");

    for (int i = 0; i < ROOT_SPLIT_KEYS; i++) {
        keys[i] = i + 1;
    }

    ASSERT_INT(0, insert_keys(fd, &meta, keys, ROOT_SPLIT_KEYS, 8000), "insert suficiente para split de raiz");
    ASSERT_INT(3, meta.height, "height se vuelve 3 tras split de raiz");

    close(fd);
    return 1;
}

static int test_insert_after_root_split_all_keys_searchable(void) {
    BTreeMeta meta;
    int fd;
    int keys[ROOT_SPLIT_KEYS];

    ASSERT_INT(0, btree_init(TEST_DIR, "users"), "btree_init retorna 0");
    ASSERT_INT(0, open_initialized_tree("users", &fd, &meta), "abre arbol inicializado");

    for (int i = 0; i < ROOT_SPLIT_KEYS; i++) {
        keys[i] = i + 1;
    }

    ASSERT_INT(0, insert_keys(fd, &meta, keys, ROOT_SPLIT_KEYS, 9000), "insert suficiente para split de raiz");
    ASSERT(assert_search_keys(fd, &meta, keys, ROOT_SPLIT_KEYS, 9000), "todas las claves siguen siendo buscables");

    close(fd);
    return 1;
}

static int test_insert_after_root_split_root_page_id_updated(void) {
    BTreeMeta meta;
    int fd;
    int keys[ROOT_SPLIT_KEYS];

    ASSERT_INT(0, btree_init(TEST_DIR, "users"), "btree_init retorna 0");
    ASSERT_INT(0, open_initialized_tree("users", &fd, &meta), "abre arbol inicializado");

    for (int i = 0; i < ROOT_SPLIT_KEYS; i++) {
        keys[i] = i + 1;
    }

    ASSERT_INT(0, insert_keys(fd, &meta, keys, ROOT_SPLIT_KEYS, 10000), "insert suficiente para split de raiz");
    ASSERT(meta.root_page_id != 1, "root_page_id cambia despues de split de raiz");

    close(fd);
    return 1;
}

static int test_insert_after_root_split_height_equals_three(void) {
    BTreeMeta meta;
    int fd;
    int keys[ROOT_SPLIT_KEYS];

    ASSERT_INT(0, btree_init(TEST_DIR, "users"), "btree_init retorna 0");
    ASSERT_INT(0, open_initialized_tree("users", &fd, &meta), "abre arbol inicializado");

    for (int i = 0; i < ROOT_SPLIT_KEYS; i++) {
        keys[i] = i + 1;
    }

    ASSERT_INT(0, insert_keys(fd, &meta, keys, ROOT_SPLIT_KEYS, 11000), "insert suficiente para split de raiz");
    ASSERT_INT(3, meta.height, "height exacto tras split de raiz");

    close(fd);
    return 1;
}

static int test_insert_500_keys_random_order_all_searchable(void) {
    BTreeMeta meta;
    int fd;
    int keys[500];

    ASSERT_INT(0, btree_init(TEST_DIR, "users"), "btree_init retorna 0");
    ASSERT_INT(0, open_initialized_tree("users", &fd, &meta), "abre arbol inicializado");
    ASSERT_INT(0, make_permutation(keys, 500, 137), "crea permutacion deterministica");

    ASSERT_INT(0, insert_keys(fd, &meta, keys, 500, 12000), "insert aleatorio");
    ASSERT(assert_search_keys(fd, &meta, keys, 500, 12000), "todas las claves aleatorias son buscables");

    close(fd);
    return 1;
}

static int test_insert_500_keys_ascending_all_searchable(void) {
    BTreeMeta meta;
    int fd;
    int keys[500];

    ASSERT_INT(0, btree_init(TEST_DIR, "users"), "btree_init retorna 0");
    ASSERT_INT(0, open_initialized_tree("users", &fd, &meta), "abre arbol inicializado");

    for (int i = 0; i < 500; i++) {
        keys[i] = i + 1;
    }

    ASSERT_INT(0, insert_keys(fd, &meta, keys, 500, 13000), "insert ascendente grande");
    ASSERT(assert_search_keys(fd, &meta, keys, 500, 13000), "todas las claves ascendentes son buscables");

    close(fd);
    return 1;
}

static int test_insert_500_keys_descending_all_searchable(void) {
    BTreeMeta meta;
    int fd;
    int keys[500];

    ASSERT_INT(0, btree_init(TEST_DIR, "users"), "btree_init retorna 0");
    ASSERT_INT(0, open_initialized_tree("users", &fd, &meta), "abre arbol inicializado");

    for (int i = 0; i < 500; i++) {
        keys[i] = 500 - i;
    }

    ASSERT_INT(0, insert_keys(fd, &meta, keys, 500, 14000), "insert descendente grande");
    ASSERT(assert_search_keys(fd, &meta, keys, 500, 14000), "todas las claves descendentes son buscables");

    close(fd);
    return 1;
}

static int test_insert_meta_n_entries_equals_successful_inserts(void) {
    BTreeMeta meta;
    int fd;
    int keys[] = {7, 3, 11, 7, 5, 3, 13};
    int expected_success = 5;

    ASSERT_INT(0, btree_init(TEST_DIR, "users"), "btree_init retorna 0");
    ASSERT_INT(0, open_initialized_tree("users", &fd, &meta), "abre arbol inicializado");

    ASSERT_INT(0, btree_insert(fd, &meta, keys[0], 15000 + keys[0]), "insert 0");
    ASSERT_INT(0, btree_insert(fd, &meta, keys[1], 15000 + keys[1]), "insert 1");
    ASSERT_INT(0, btree_insert(fd, &meta, keys[2], 15000 + keys[2]), "insert 2");
    ASSERT_INT(1, btree_insert(fd, &meta, keys[3], 15000 + keys[3]), "duplicado 0");
    ASSERT_INT(0, btree_insert(fd, &meta, keys[4], 15000 + keys[4]), "insert 3");
    ASSERT_INT(1, btree_insert(fd, &meta, keys[5], 15000 + keys[5]), "duplicado 1");
    ASSERT_INT(0, btree_insert(fd, &meta, keys[6], 15000 + keys[6]), "insert 4");
    ASSERT_INT(expected_success, meta.n_entries, "n_entries cuenta solo inserts exitosos");

    close(fd);
    return 1;
}

static int test_insert_next_leaf_chain_covers_all_inserted_keys_in_sorted_order(void) {
    BTreeMeta meta;
    int fd;
    int keys[500];

    ASSERT_INT(0, btree_init(TEST_DIR, "users"), "btree_init retorna 0");
    ASSERT_INT(0, open_initialized_tree("users", &fd, &meta), "abre arbol inicializado");
    ASSERT_INT(0, make_permutation(keys, 500, 137), "crea permutacion deterministica");

    ASSERT_INT(0, insert_keys(fd, &meta, keys, 500, 16000), "insert aleatorio");
    ASSERT(assert_leaf_chain_sorted(fd, &meta, 500), "cadena next_leaf contiene todas las claves ordenadas");

    close(fd);
    return 1;
}

static int test_insert_after_multiple_splits_tree_still_consistent(void) {
    BTreeMeta meta;
    int fd;
    int keys[750];

    ASSERT_INT(0, btree_init(TEST_DIR, "users"), "btree_init retorna 0");
    ASSERT_INT(0, open_initialized_tree("users", &fd, &meta), "abre arbol inicializado");
    ASSERT_INT(0, make_permutation(keys, 750, 149), "crea permutacion deterministica");

    ASSERT_INT(0, insert_keys(fd, &meta, keys, 750, 17000), "insert con multiples splits");
    ASSERT(assert_search_keys(fd, &meta, keys, 750, 17000), "busqueda sigue consistente tras multiples splits");
    ASSERT(assert_leaf_chain_sorted(fd, &meta, 750), "cadena next_leaf sigue consistente");

    close(fd);
    return 1;
}

#define N_PERSIST (BTREE_ORDER + 25)  // one leaf split

static int test_insert_persists_meta_after_reopen(void) {
    BTreeMeta meta;
    BTreeMeta loaded;
    int fd;
    int keys[N_PERSIST];

    ASSERT_INT(0, btree_init(TEST_DIR, "users"), "btree_init retorna 0");
    ASSERT_INT(0, open_initialized_tree("users", &fd, &meta), "abre arbol inicializado");

    for (int i = 0; i < N_PERSIST; i++) {
        keys[i] = i + 1;
    }

    ASSERT_INT(0, insert_keys(fd, &meta, keys, N_PERSIST, 18000), "insert para verificar persistencia");
    close(fd);

    ASSERT_INT(0, open_initialized_tree("users", &fd, &loaded), "reabre arbol");
    ASSERT_INT(N_PERSIST, loaded.n_entries, "n_entries persiste");
    ASSERT_INT(2, loaded.height, "height persiste");
    ASSERT_INT(18001, btree_search(fd, &loaded, 1), "search funciona tras reabrir");
    ASSERT_INT(18000 + N_PERSIST, btree_search(fd, &loaded, N_PERSIST), "search extremo derecho tras reabrir");

    close(fd);
    return 1;
}

static int test_insert_into_invalid_meta_returns_minus_one(void) {
    BTreeMeta meta;
    int fd;

    ASSERT_INT(0, btree_init(TEST_DIR, "users"), "btree_init retorna 0");
    ASSERT_INT(0, open_initialized_tree("users", &fd, &meta), "abre arbol inicializado");

    meta.key_type = 99;
    ASSERT_INT(-1, btree_insert(fd, &meta, 1, 1), "insert falla con key_type invalido");

    close(fd);
    return 1;
}

static int test_insert_leaf_split_keeps_separator_in_right_leaf(void) {
    BTreeMeta meta;
    BTreeNode root;
    BTreeNode right;
    int fd;
    int keys[BTREE_ORDER + 1];
    int separator;

    ASSERT_INT(0, btree_init(TEST_DIR, "users"), "btree_init retorna 0");
    ASSERT_INT(0, open_initialized_tree("users", &fd, &meta), "abre arbol inicializado");

    for (int i = 0; i < BTREE_ORDER + 1; i++) {
        keys[i] = i + 1;
    }

    ASSERT_INT(0, insert_keys(fd, &meta, keys, BTREE_ORDER + 1, 19000), "insert hasta split de leaf");
    ASSERT_INT(0, btree_read_node(fd, meta.root_page_id, &root), "lee raiz");
    separator = root.keys[0];
    ASSERT_INT(0, btree_read_node(fd, root.children[1], &right), "lee hoja derecha");
    ASSERT_INT(separator, right.keys[0], "separador coincide con primera clave de hoja derecha");

    close(fd);
    return 1;
}

static int test_btree_delete_removes_key_search_returns_minus_one(void) {
    BTreeMeta meta;
    int fd;
    int keys[] = {10, 20, 30};

    ASSERT_INT(0, btree_init(TEST_DIR, "users"), "btree_init retorna 0");
    ASSERT_INT(0, open_initialized_tree("users", &fd, &meta), "abre arbol inicializado");
    ASSERT_INT(0, insert_keys(fd, &meta, keys, 3, 20000), "insert inicial");

    ASSERT_INT(0, btree_delete(fd, &meta, 20), "delete de clave existente");
    ASSERT_INT(-1, btree_search(fd, &meta, 20), "search tras delete retorna -1");

    close(fd);
    return 1;
}

static int test_btree_delete_non_existent_key_returns_minus_one(void) {
    BTreeMeta meta;
    int fd;
    int keys[] = {10, 20, 30};

    ASSERT_INT(0, btree_init(TEST_DIR, "users"), "btree_init retorna 0");
    ASSERT_INT(0, open_initialized_tree("users", &fd, &meta), "abre arbol inicializado");
    ASSERT_INT(0, insert_keys(fd, &meta, keys, 3, 21000), "insert inicial");

    ASSERT_INT(-1, btree_delete(fd, &meta, 99), "delete de clave ausente retorna -1");

    close(fd);
    return 1;
}

static int test_btree_delete_updates_meta_n_entries(void) {
    BTreeMeta meta;
    int fd;
    int keys[] = {10, 20, 30};

    ASSERT_INT(0, btree_init(TEST_DIR, "users"), "btree_init retorna 0");
    ASSERT_INT(0, open_initialized_tree("users", &fd, &meta), "abre arbol inicializado");
    ASSERT_INT(0, insert_keys(fd, &meta, keys, 3, 22000), "insert inicial");
    ASSERT_INT(0, btree_delete(fd, &meta, 20), "delete de clave existente");
    ASSERT_INT(2, meta.n_entries, "meta.n_entries decrementa");

    close(fd);
    return 1;
}

static int test_btree_delete_then_insert_same_key_succeeds(void) {
    BTreeMeta meta;
    int fd;
    int keys[] = {10, 20, 30};

    ASSERT_INT(0, btree_init(TEST_DIR, "users"), "btree_init retorna 0");
    ASSERT_INT(0, open_initialized_tree("users", &fd, &meta), "abre arbol inicializado");
    ASSERT_INT(0, insert_keys(fd, &meta, keys, 3, 23000), "insert inicial");
    ASSERT_INT(0, btree_delete(fd, &meta, 20), "delete de clave existente");
    ASSERT_INT(0, btree_insert(fd, &meta, 20, 9999), "reinsert de clave borrada");
    ASSERT_INT(9999, btree_search(fd, &meta, 20), "search encuentra clave reinsertada");

    close(fd);
    return 1;
}

static int test_btree_delete_all_keys_from_leaf_leaf_empty_search_returns_minus_one(void) {
    BTreeMeta meta;
    BTreeNode root;
    int fd;
    int keys[] = {10, 20, 30};

    ASSERT_INT(0, btree_init(TEST_DIR, "users"), "btree_init retorna 0");
    ASSERT_INT(0, open_initialized_tree("users", &fd, &meta), "abre arbol inicializado");
    ASSERT_INT(0, insert_keys(fd, &meta, keys, 3, 24000), "insert inicial");
    ASSERT_INT(0, btree_delete(fd, &meta, 10), "delete 10");
    ASSERT_INT(0, btree_delete(fd, &meta, 20), "delete 20");
    ASSERT_INT(0, btree_delete(fd, &meta, 30), "delete 30");
    ASSERT_INT(0, btree_read_node(fd, meta.root_page_id, &root), "lee raiz");
    ASSERT_INT(0, root.n_keys, "leaf queda vacia");
    ASSERT_INT(-1, btree_search(fd, &meta, 10), "search 10 retorna -1");
    ASSERT_INT(-1, btree_search(fd, &meta, 20), "search 20 retorna -1");
    ASSERT_INT(-1, btree_search(fd, &meta, 30), "search 30 retorna -1");

    close(fd);
    return 1;
}

static int test_schema_has_index_returns_one_for_pk_schema(void) {
    Schema schema = make_pk_schema("users");

    ASSERT_INT(1, schema_has_index(&schema), "schema con PK retorna 1");
    return 1;
}

static int test_schema_has_index_returns_zero_without_pk(void) {
    Schema schema = make_no_pk_schema("users");

    ASSERT_INT(0, schema_has_index(&schema), "schema sin PK retorna 0");
    return 1;
}

static int test_schema_get_pk_column_returns_correct_index(void) {
    Schema schema = make_pk_schema("users");

    ASSERT_INT(0, schema_get_pk_column(&schema), "pk column index correcto");
    return 1;
}

static int test_index_manager_open_creates_idx_file_if_not_exists(void) {
    IndexManager im;
    char path[128];

    snprintf(path, sizeof(path), "%s/users.idx", TEST_DIR);
    ASSERT(access(path, F_OK) != 0, "idx no existe antes");

    index_manager_init(&im, TEST_DIR);
    ASSERT_INT(0, index_manager_open(&im, "users"), "index_manager_open retorna 0");
    ASSERT(access(path, F_OK) == 0, "idx existe despues de open");
    index_manager_close_all(&im);
    return 1;
}

static int test_heap_insert_bm_with_index_manager_inserts_key_in_btree(void) {
    Schema schema = make_pk_schema("users");
    BufferManager *bm;
    IndexManager im;
    IndexHandle *handle;
    char row_buf[PAGE_SIZE];
    int row_size;
    int row_id;

    ASSERT_INT(0, schema_save(&schema, TEST_DIR), "schema_save retorna 0");
    index_manager_init(&im, TEST_DIR);
    ASSERT_INT(0, index_manager_open(&im, "users"), "abre indice");
    bm = make_bm_nocache();
    ASSERT(bm != NULL, "bm creado");
    ASSERT_INT(0, serialize_pk_row(&schema, 7, "ana", row_buf, &row_size), "serializa fila");

    row_id = heap_insert_bm_indexed(TEST_DIR, "users", &schema, row_buf, row_size, bm, &im);
    ASSERT(row_id > 0, "heap_insert_bm_indexed retorna rowid");
    handle = index_manager_get(&im, "users");
    ASSERT(handle != NULL, "handle de indice disponible");
    ASSERT_INT(row_id, btree_search(handle->fd, &handle->meta, 7), "clave insertada en btree");

    destroy_bm(bm);
    index_manager_close_all(&im);
    return 1;
}

static int test_heap_insert_bm_duplicate_pk_returns_error(void) {
    Schema schema = make_pk_schema("users");
    BufferManager *bm;
    IndexManager im;
    char row_buf[PAGE_SIZE];
    int row_size;
    int row_id;

    ASSERT_INT(0, schema_save(&schema, TEST_DIR), "schema_save retorna 0");
    index_manager_init(&im, TEST_DIR);
    ASSERT_INT(0, index_manager_open(&im, "users"), "abre indice");
    bm = make_bm_nocache();
    ASSERT(bm != NULL, "bm creado");

    ASSERT_INT(0, serialize_pk_row(&schema, 7, "ana", row_buf, &row_size), "serializa fila 1");
    row_id = heap_insert_bm_indexed(TEST_DIR, "users", &schema, row_buf, row_size, bm, &im);
    ASSERT(row_id > 0, "primer insert retorna rowid");

    ASSERT_INT(0, serialize_pk_row(&schema, 7, "bea", row_buf, &row_size), "serializa fila duplicada");
    ASSERT_INT(-1, heap_insert_bm_indexed(TEST_DIR, "users", &schema, row_buf, row_size, bm, &im),
               "insert duplicado retorna error");

    destroy_bm(bm);
    index_manager_close_all(&im);
    return 1;
}

static int test_heap_delete_bm_with_index_manager_removes_key_from_btree(void) {
    Schema schema = make_pk_schema("users");
    BufferManager *bm;
    IndexManager im;
    IndexHandle *handle;
    char row_buf[PAGE_SIZE];
    int row_size;
    int row_id;

    ASSERT_INT(0, schema_save(&schema, TEST_DIR), "schema_save retorna 0");
    index_manager_init(&im, TEST_DIR);
    ASSERT_INT(0, index_manager_open(&im, "users"), "abre indice");
    bm = make_bm_nocache();
    ASSERT(bm != NULL, "bm creado");
    ASSERT_INT(0, serialize_pk_row(&schema, 7, "ana", row_buf, &row_size), "serializa fila");

    row_id = heap_insert_bm_indexed(TEST_DIR, "users", &schema, row_buf, row_size, bm, &im);
    ASSERT(row_id > 0, "insert inicial retorna rowid");
    ASSERT_INT(0, heap_delete_row_bm(TEST_DIR, "users", &schema, row_id, bm, &im), "delete por rowid");
    handle = index_manager_get(&im, "users");
    ASSERT(handle != NULL, "handle de indice disponible");
    ASSERT_INT(-1, btree_search(handle->fd, &handle->meta, 7), "clave ya no esta en btree");

    destroy_bm(bm);
    index_manager_close_all(&im);
    return 1;
}

int main(void) {
    snprintf(TEST_DIR, sizeof(TEST_DIR), "test_data_btree");
    mkdir(TEST_DIR, 0777);

    printf("\n=== test_btree ===\n");

    RUN_TEST(test_btree_open_creates_file);
    RUN_TEST(test_btree_init_creates_valid_file);
    RUN_TEST(test_btree_init_meta_defaults);
    RUN_TEST(test_btree_init_root_is_empty_leaf);
    RUN_TEST(test_meta_roundtrip_persists_fields);
    RUN_TEST(test_meta_write_zero_fills_page);
    RUN_TEST(test_leaf_node_roundtrip);
    RUN_TEST(test_internal_node_roundtrip);
    RUN_TEST(test_node_write_zero_fills_page);
    RUN_TEST(test_read_meta_from_empty_file_fails);
    RUN_TEST(test_read_meta_before_init_fails);
    RUN_TEST(test_read_node_invalid_page_fails);
    RUN_TEST(test_write_node_page_zero_fails);
    RUN_TEST(test_alloc_page_returns_first_free_page);
    RUN_TEST(test_alloc_page_increments_next_free_page);
    RUN_TEST(test_alloc_page_persists_next_free_page);
    RUN_TEST(test_alloc_page_zeroes_new_page);
    RUN_TEST(test_search_empty_tree_returns_minus_one);
    RUN_TEST(test_search_finds_key_in_root_leaf);
    RUN_TEST(test_search_missing_key_in_leaf_returns_minus_one);
    RUN_TEST(test_search_descends_left_child);
    RUN_TEST(test_search_descends_middle_child);
    RUN_TEST(test_search_descends_right_child);
    RUN_TEST(test_search_invalid_meta_key_type_returns_minus_one);
    RUN_TEST(test_search_invalid_child_pointer_returns_minus_one);
    RUN_TEST(test_insert_into_empty_tree_search_finds_key);
    RUN_TEST(test_insert_multiple_keys_ascending_all_searchable);
    RUN_TEST(test_insert_multiple_keys_descending_all_searchable);
    RUN_TEST(test_insert_duplicate_key_returns_one);
    RUN_TEST(test_insert_until_leaf_split_creates_internal_root);
    RUN_TEST(test_insert_after_leaf_split_both_halves_searchable);
    RUN_TEST(test_insert_after_leaf_split_next_leaf_chain_correct);
    RUN_TEST(test_insert_after_leaf_split_meta_n_entries_correct);
    RUN_TEST(test_insert_after_leaf_split_height_becomes_two);
    RUN_TEST(test_insert_enough_keys_to_cause_root_split_height_becomes_three);
    RUN_TEST(test_insert_after_root_split_all_keys_searchable);
    RUN_TEST(test_insert_after_root_split_root_page_id_updated);
    RUN_TEST(test_insert_after_root_split_height_equals_three);
    RUN_TEST(test_insert_500_keys_random_order_all_searchable);
    RUN_TEST(test_insert_500_keys_ascending_all_searchable);
    RUN_TEST(test_insert_500_keys_descending_all_searchable);
    RUN_TEST(test_insert_meta_n_entries_equals_successful_inserts);
    RUN_TEST(test_insert_next_leaf_chain_covers_all_inserted_keys_in_sorted_order);
    RUN_TEST(test_insert_after_multiple_splits_tree_still_consistent);
    RUN_TEST(test_insert_persists_meta_after_reopen);
    RUN_TEST(test_insert_into_invalid_meta_returns_minus_one);
    RUN_TEST(test_insert_leaf_split_keeps_separator_in_right_leaf);
    RUN_TEST(test_btree_delete_removes_key_search_returns_minus_one);
    RUN_TEST(test_btree_delete_non_existent_key_returns_minus_one);
    RUN_TEST(test_btree_delete_updates_meta_n_entries);
    RUN_TEST(test_btree_delete_then_insert_same_key_succeeds);
    RUN_TEST(test_btree_delete_all_keys_from_leaf_leaf_empty_search_returns_minus_one);
    RUN_TEST(test_schema_has_index_returns_one_for_pk_schema);
    RUN_TEST(test_schema_has_index_returns_zero_without_pk);
    RUN_TEST(test_schema_get_pk_column_returns_correct_index);
    RUN_TEST(test_index_manager_open_creates_idx_file_if_not_exists);
    RUN_TEST(test_heap_insert_bm_with_index_manager_inserts_key_in_btree);
    RUN_TEST(test_heap_insert_bm_duplicate_pk_returns_error);
    RUN_TEST(test_heap_delete_bm_with_index_manager_removes_key_from_btree);

    cleanup_files();
    rmdir(TEST_DIR);

    printf("\nResumen: %d pasaron, %d fallaron\n", tests_passed, tests_failed);
    return (tests_failed == 0) ? 0 : 1;
}
