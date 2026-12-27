// test_slot_entry.c — Tests exhaustivos del formato SlotEntry en page.c/page.h
//
// Verifica que el refactoring de slot_dir: int[] → SlotEntry[] es correcto,
// incluyendo transiciones de estado, integridad del campo offset, capacidad,
// invariantes de memoria y casos extremos diseñados para detectar bugs.
//
// Compilar: gcc -Wall -Wextra -g -o test_slot_entry test_slot_entry.c ../page.c ../disk.c
// Ejecutar: ./test_slot_entry

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../page.h"

// ============================================================================
// Infraestructura de test
// ============================================================================

static int tests_passed = 0;
static int tests_failed  = 0;

#define ASSERT(cond, msg) do { \
    if (!(cond)) { \
        printf("    FAIL: %s (linea %d)\n", msg, __LINE__); \
        tests_failed++; \
        return 0; \
    } \
} while(0)

#define ASSERT_INT(expected, actual, msg) do { \
    if ((expected) != (actual)) { \
        printf("    FAIL: %s — esperado %d, obtenido %d (linea %d)\n", \
               msg, (int)(expected), (int)(actual), __LINE__); \
        tests_failed++; \
        return 0; \
    } \
} while(0)

#define ASSERT_MEM(expected, actual, size, msg) do { \
    if (memcmp(expected, actual, size) != 0) { \
        printf("    FAIL: %s — buffers difieren (linea %d)\n", msg, __LINE__); \
        tests_failed++; \
        return 0; \
    } \
} while(0)

#define ASSERT_PTR_NULL(ptr, msg) do { \
    if ((ptr) != NULL) { \
        printf("    FAIL: %s — esperado NULL (linea %d)\n", msg, __LINE__); \
        tests_failed++; \
        return 0; \
    } \
} while(0)

#define ASSERT_PTR_NOTNULL(ptr, msg) do { \
    if ((ptr) == NULL) { \
        printf("    FAIL: %s — esperado no-NULL (linea %d)\n", msg, __LINE__); \
        tests_failed++; \
        return 0; \
    } \
} while(0)

#define RUN_TEST(fn) do { \
    printf("  %-70s", #fn); \
    fflush(stdout); \
    int _r = fn(); \
    if (_r) { printf("PASS\n"); tests_passed++; } \
    else    { printf("(ver arriba)\n"); tests_failed++; } \
} while(0)

// Acceso directo al slot_dir de una página (white-box)
static inline SlotEntry *slot_dir(char *page) {
    return (SlotEntry *)(page + sizeof(PageHeader));
}

// Número máximo de slots que caben en una página vacía
static const int MAX_SLOTS = (PAGE_SIZE - (int)sizeof(PageHeader)) / (int)sizeof(SlotEntry);


// ============================================================================
// BLOQUE 1: Estructura y constantes de SlotEntry
// ============================================================================

static int test_slotentry_size_mayor_que_int(void) {
    // SlotEntry (int + uint8_t + padding) debe ser más grande que un int
    ASSERT((int)sizeof(SlotEntry) > (int)sizeof(int),
           "sizeof(SlotEntry) > sizeof(int)");
    return 1;
}

static int test_slotentry_size_exacto(void) {
    // int(4) + uint8_t(1) + padding(3) = 8 bytes con alineación natural
    ASSERT_INT(8, (int)sizeof(SlotEntry), "sizeof(SlotEntry) == 8");
    return 1;
}

static int test_constantes_distintas(void) {
    ASSERT(SLOT_NORMAL  != SLOT_DELETED,  "SLOT_NORMAL != SLOT_DELETED");
    ASSERT(SLOT_NORMAL  != SLOT_REDIRECT, "SLOT_NORMAL != SLOT_REDIRECT");
    ASSERT(SLOT_DELETED != SLOT_REDIRECT, "SLOT_DELETED != SLOT_REDIRECT");
    return 1;
}

static int test_slotentry_campos_accesibles(void) {
    SlotEntry e;
    e.offset = 1234;
    e.state  = SLOT_REDIRECT;
    ASSERT_INT(1234,          e.offset, "campo offset accesible");
    ASSERT_INT(SLOT_REDIRECT, e.state,  "campo state accesible");
    return 1;
}

static int test_max_slots_razonable(void) {
    // Con PAGE_SIZE=4096 y sizeof(SlotEntry)=8: (4096-12)/8 = 510 slots máximo
    ASSERT(MAX_SLOTS > 0,   "MAX_SLOTS positivo");
    ASSERT(MAX_SLOTS < 600, "MAX_SLOTS razonable (< 600)");
    ASSERT_INT((PAGE_SIZE - (int)sizeof(PageHeader)) / (int)sizeof(SlotEntry),
               MAX_SLOTS, "MAX_SLOTS calculo correcto");
    return 1;
}


// ============================================================================
// BLOQUE 2: init_page — inicialización del directorio de slots
// ============================================================================

static int test_init_todos_slots_son_deleted(void) {
    char page[PAGE_SIZE];
    init_page(page);
    SlotEntry *sd = slot_dir(page);
    for (int i = 0; i < MAX_SLOTS; i++) {
        if (sd[i].state != SLOT_DELETED) {
            printf("    FAIL: slot_dir[%d].state == %d, esperado SLOT_DELETED (linea %d)\n",
                   i, sd[i].state, __LINE__);
            tests_failed++;
            return 0;
        }
    }
    return 1;
}

static int test_init_offsets_son_cero(void) {
    char page[PAGE_SIZE];
    init_page(page);
    SlotEntry *sd = slot_dir(page);
    for (int i = 0; i < MAX_SLOTS; i++) {
        if (sd[i].offset != 0) {
            printf("    FAIL: slot_dir[%d].offset == %d, esperado 0 (linea %d)\n",
                   i, sd[i].offset, __LINE__);
            tests_failed++;
            return 0;
        }
    }
    return 1;
}

static int test_init_dos_veces_resetea_directorio(void) {
    char page[PAGE_SIZE];
    init_page(page);
    // Insertar y borrar para "ensuciar" el directorio
    insert_row(page, "x", 1);
    insert_row(page, "y", 1);
    delete_row(page, 0);
    // Segunda init: todo debe volver a SLOT_DELETED
    init_page(page);
    SlotEntry *sd = slot_dir(page);
    for (int i = 0; i < MAX_SLOTS; i++) {
        if (sd[i].state != SLOT_DELETED) {
            printf("    FAIL: slot_dir[%d].state != SLOT_DELETED tras segundo init (linea %d)\n",
                   i, __LINE__);
            tests_failed++;
            return 0;
        }
    }
    return 1;
}

static int test_init_free_space_start_correcto(void) {
    char page[PAGE_SIZE];
    init_page(page);
    PageHeader *h = (PageHeader *)page;
    ASSERT_INT((int)sizeof(PageHeader), h->free_space_start,
               "free_space_start inicial == sizeof(PageHeader)");
    return 1;
}


// ============================================================================
// BLOQUE 3: Estado tras insert_row
// ============================================================================

static int test_insert_estado_normal(void) {
    char page[PAGE_SIZE];
    init_page(page);
    int slot = insert_row(page, "hola", 4);
    ASSERT(slot >= 0, "insert retorna slot valido");
    ASSERT_INT(SLOT_NORMAL, slot_dir(page)[slot].state,
               "slot insertado tiene estado SLOT_NORMAL");
    return 1;
}

static int test_insert_offset_no_cero(void) {
    char page[PAGE_SIZE];
    init_page(page);
    int slot = insert_row(page, "dato", 4);
    ASSERT(slot_dir(page)[slot].offset > 0,
           "offset en slot insertado es > 0");
    return 1;
}

static int test_insert_offset_apunta_al_size_prefix(void) {
    char page[PAGE_SIZE];
    init_page(page);
    char data[] = "prueba";
    int slot = insert_row(page, data, 6);
    int offset = slot_dir(page)[slot].offset;
    // En offset debe estar el size prefix (6)
    int stored_size;
    memcpy(&stored_size, page + offset, sizeof(int));
    ASSERT_INT(6, stored_size, "offset apunta al size prefix correcto");
    // Inmediatamente despues del size prefix estan los datos
    ASSERT_MEM(data, page + offset + sizeof(int), 6,
               "datos correctos tras el size prefix");
    return 1;
}

static int test_insert_multiples_offsets_distintos(void) {
    char page[PAGE_SIZE];
    init_page(page);
    int s0 = insert_row(page, "aaa", 3);
    int s1 = insert_row(page, "bbb", 3);
    int s2 = insert_row(page, "ccc", 3);
    SlotEntry *sd = slot_dir(page);
    ASSERT(sd[s0].offset != sd[s1].offset, "slots 0 y 1 tienen offsets distintos");
    ASSERT(sd[s1].offset != sd[s2].offset, "slots 1 y 2 tienen offsets distintos");
    ASSERT(sd[s0].offset != sd[s2].offset, "slots 0 y 2 tienen offsets distintos");
    return 1;
}

static int test_insert_free_space_start_crece_sizeof_slotentry(void) {
    char page[PAGE_SIZE];
    init_page(page);
    PageHeader *h = (PageHeader *)page;
    int before = h->free_space_start;
    insert_row(page, "x", 1);
    ASSERT_INT(before + (int)sizeof(SlotEntry), h->free_space_start,
               "free_space_start crece en sizeof(SlotEntry) tras 1er insert");
    before = h->free_space_start;
    insert_row(page, "y", 1);
    ASSERT_INT(before + (int)sizeof(SlotEntry), h->free_space_start,
               "free_space_start crece en sizeof(SlotEntry) tras 2do insert");
    return 1;
}

static int test_insert_free_space_start_n_slots(void) {
    char page[PAGE_SIZE];
    init_page(page);
    PageHeader *h = (PageHeader *)page;
    char d[] = "ab";
    for (int i = 0; i < 10; i++) insert_row(page, d, 2);
    ASSERT_INT((int)sizeof(PageHeader) + 10 * (int)sizeof(SlotEntry),
               h->free_space_start,
               "free_space_start == sizeof(PageHeader) + 10*sizeof(SlotEntry) tras 10 inserts");
    return 1;
}


// ============================================================================
// BLOQUE 4: Estado tras delete_row
// ============================================================================

static int test_delete_estado_deleted(void) {
    char page[PAGE_SIZE];
    init_page(page);
    int slot = insert_row(page, "borrar", 6);
    delete_row(page, slot);
    ASSERT_INT(SLOT_DELETED, slot_dir(page)[slot].state,
               "slot borrado tiene estado SLOT_DELETED");
    return 1;
}

static int test_delete_no_afecta_slots_adyacentes(void) {
    char page[PAGE_SIZE];
    init_page(page);
    int s0 = insert_row(page, "s0", 2);
    int s1 = insert_row(page, "s1", 2);
    int s2 = insert_row(page, "s2", 2);
    delete_row(page, s1);
    SlotEntry *sd = slot_dir(page);
    ASSERT_INT(SLOT_NORMAL,  sd[s0].state, "slot 0 sigue NORMAL tras borrar slot 1");
    ASSERT_INT(SLOT_DELETED, sd[s1].state, "slot 1 es DELETED");
    ASSERT_INT(SLOT_NORMAL,  sd[s2].state, "slot 2 sigue NORMAL tras borrar slot 1");
    return 1;
}

static int test_delete_read_row_retorna_null(void) {
    char page[PAGE_SIZE];
    init_page(page);
    int slot = insert_row(page, "dato", 4);
    delete_row(page, slot);
    ASSERT_PTR_NULL(read_row(page, slot), "read_row retorna NULL tras delete");
    return 1;
}

static int test_delete_get_row_size_retorna_menos1(void) {
    char page[PAGE_SIZE];
    init_page(page);
    int slot = insert_row(page, "dato", 4);
    delete_row(page, slot);
    ASSERT_INT(-1, get_row_size(page, slot),
               "get_row_size retorna -1 tras delete");
    return 1;
}

static int test_delete_no_modifica_free_space_start(void) {
    // Borrar un slot no recupera espacio en el directorio
    char page[PAGE_SIZE];
    init_page(page);
    PageHeader *h = (PageHeader *)page;
    insert_row(page, "a", 1);
    insert_row(page, "b", 1);
    int before = h->free_space_start;
    delete_row(page, 0);
    ASSERT_INT(before, h->free_space_start,
               "free_space_start no cambia al borrar (no compacta directorio)");
    return 1;
}

static int test_delete_doble_no_crash(void) {
    char page[PAGE_SIZE];
    init_page(page);
    int slot = insert_row(page, "x", 1);
    delete_row(page, slot);
    delete_row(page, slot);  // segunda llamada no debe crashear
    ASSERT_INT(SLOT_DELETED, slot_dir(page)[slot].state,
               "slot sigue DELETED tras doble delete");
    return 1;
}


// ============================================================================
// BLOQUE 5: El estado es la autoridad (no el offset)
// ============================================================================

static int test_estado_deleted_ignora_offset_valido(void) {
    // Si state==DELETED, read_row/get_row_size deben retornar NULL/-1
    // aunque el offset apunte a datos válidos
    char page[PAGE_SIZE];
    init_page(page);
    int slot = insert_row(page, "dato", 4);
    // Forzar estado DELETED dejando el offset intacto
    slot_dir(page)[slot].state = SLOT_DELETED;
    ASSERT_PTR_NULL(read_row(page, slot),
                    "read_row retorna NULL con offset valido pero state DELETED");
    ASSERT_INT(-1, get_row_size(page, slot),
               "get_row_size retorna -1 con offset valido pero state DELETED");
    return 1;
}

static int test_estado_deleted_ignora_offset_corrupto(void) {
    // Incluso con un offset basura, si state==DELETED debe retornar NULL/-1
    char page[PAGE_SIZE];
    init_page(page);
    int slot = insert_row(page, "dato", 4);
    slot_dir(page)[slot].state  = SLOT_DELETED;
    slot_dir(page)[slot].offset = 9999;  // offset inválido
    ASSERT_PTR_NULL(read_row(page, slot),
                    "read_row ignora offset corrupto cuando state es DELETED");
    ASSERT_INT(-1, get_row_size(page, slot),
               "get_row_size ignora offset corrupto cuando state es DELETED");
    return 1;
}

static int test_estado_normal_con_offset_restaurado(void) {
    // Restaurar state a NORMAL con el offset correcto: debe funcionar
    char page[PAGE_SIZE];
    init_page(page);
    int slot = insert_row(page, "recuperar", 9);
    int saved_offset = slot_dir(page)[slot].offset;
    // Simular corrupción y recuperación
    slot_dir(page)[slot].state  = SLOT_DELETED;
    slot_dir(page)[slot].offset = 42;
    slot_dir(page)[slot].state  = SLOT_NORMAL;
    slot_dir(page)[slot].offset = saved_offset;
    ASSERT_PTR_NOTNULL(read_row(page, slot),
                       "read_row funciona tras restaurar state y offset");
    ASSERT_INT(9, get_row_size(page, slot),
               "get_row_size correcto tras restaurar state y offset");
    return 1;
}

static int test_redirect_no_tratado_como_deleted(void) {
    // SLOT_REDIRECT != SLOT_DELETED: read_row/get_row_size no deben retornar NULL/-1
    char page[PAGE_SIZE];
    init_page(page);
    int slot = insert_row(page, "redirect", 8);
    // Simular que se marcó como redirect (HOT, no implementado aún)
    slot_dir(page)[slot].state = SLOT_REDIRECT;
    // El offset sigue siendo válido — debe leerse
    ASSERT_PTR_NOTNULL(read_row(page, slot),
                       "SLOT_REDIRECT no es tratado como borrado por read_row");
    ASSERT_INT(8, get_row_size(page, slot),
               "SLOT_REDIRECT retorna tamaño correcto desde offset");
    return 1;
}


// ============================================================================
// BLOQUE 6: Reutilización de slots borrados
// ============================================================================

static int test_reuso_estado_restaurado_a_normal(void) {
    char page[PAGE_SIZE];
    init_page(page);
    int s0 = insert_row(page, "primero", 7);
    int s1 = insert_row(page, "segundo", 7);
    (void)s1;
    delete_row(page, s0);
    // El siguiente insert debe reutilizar s0
    int s2 = insert_row(page, "nuevo", 5);
    ASSERT_INT(s0, s2, "slot borrado s0 es reutilizado");
    ASSERT_INT(SLOT_NORMAL, slot_dir(page)[s2].state,
               "slot reutilizado tiene estado SLOT_NORMAL");
    return 1;
}

static int test_reuso_offset_actualizado(void) {
    // El offset del slot reutilizado debe apuntar al nuevo dato, no al antiguo
    char page[PAGE_SIZE];
    init_page(page);
    int s0 = insert_row(page, "aaaaaaa", 7);
    delete_row(page, s0);
    int s1 = insert_row(page, "nuevo", 5);
    ASSERT_INT(s0, s1, "slot reutilizado es s0");
    int offset = slot_dir(page)[s1].offset;
    int stored_size;
    memcpy(&stored_size, page + offset, sizeof(int));
    ASSERT_INT(5, stored_size, "offset del slot reutilizado apunta al nuevo dato (size=5)");
    ASSERT_MEM("nuevo", page + offset + sizeof(int), 5, "datos nuevos correctos");
    return 1;
}

static int test_reuso_free_space_start_no_crece(void) {
    char page[PAGE_SIZE];
    init_page(page);
    PageHeader *h = (PageHeader *)page;
    insert_row(page, "a", 1);
    insert_row(page, "b", 1);
    delete_row(page, 0);
    int before = h->free_space_start;
    insert_row(page, "c", 1);  // reutiliza slot 0
    ASSERT_INT(before, h->free_space_start,
               "free_space_start no crece al reutilizar slot borrado");
    return 1;
}

static int test_reuso_slot_vecino_intacto(void) {
    char page[PAGE_SIZE];
    init_page(page);
    int s0 = insert_row(page, "s0dat", 5);
    int s1 = insert_row(page, "s1dat", 5);
    int s2 = insert_row(page, "s2dat", 5);
    delete_row(page, s1);
    insert_row(page, "nuevo", 5);  // reutiliza s1
    // s0 y s2 deben estar intactos
    char *r0 = read_row(page, s0);
    char *r2 = read_row(page, s2);
    ASSERT_PTR_NOTNULL(r0, "slot s0 sigue legible tras reutilizar s1");
    ASSERT_PTR_NOTNULL(r2, "slot s2 sigue legible tras reutilizar s1");
    ASSERT_MEM("s0dat", r0, 5, "dato de s0 intacto");
    ASSERT_MEM("s2dat", r2, 5, "dato de s2 intacto");
    return 1;
}

static int test_reuso_primer_slot_borrado(void) {
    char page[PAGE_SIZE];
    init_page(page);
    for (int i = 0; i < 5; i++) insert_row(page, "x", 1);
    delete_row(page, 0);
    int sn = insert_row(page, "nuevo", 5);
    ASSERT_INT(0, sn, "primer slot borrado (slot 0) es reutilizado");
    ASSERT_INT(SLOT_NORMAL, slot_dir(page)[0].state,
               "slot 0 reutilizado tiene estado SLOT_NORMAL");
    return 1;
}


// ============================================================================
// BLOQUE 7: Capacidad de página con SlotEntry
// ============================================================================

static int test_capacidad_menor_que_con_int(void) {
    // Con SlotEntry (8 bytes) caben menos filas que con int (4 bytes)
    // Para fila de 4 bytes: antes 4084/12≈340, ahora 4084/16≈255
    char page[PAGE_SIZE];
    init_page(page);
    char d[5] = "XXXX";
    int count = 0;
    while (insert_row(page, d, 4) >= 0) count++;
    // Con SlotEntry: floor(4084 / (4+4+8)) = floor(4084/16) = 255
    ASSERT_INT(255, count, "caben exactamente 255 filas de 4 bytes con SlotEntry");
    return 1;
}

static int test_capacidad_insert_retorna_menos1_cuando_llena(void) {
    char page[PAGE_SIZE];
    init_page(page);
    char d[4] = "XXX";
    while (insert_row(page, d, 4) >= 0) {}
    int result = insert_row(page, d, 4);
    ASSERT_INT(-1, result, "insert retorna -1 cuando pagina esta llena");
    return 1;
}

static int test_capacidad_invariante_free_space(void) {
    // Al llenar la página: free_space_start <= free_space_end siempre
    char page[PAGE_SIZE];
    init_page(page);
    PageHeader *h = (PageHeader *)page;
    char d[4] = "XXX";
    while (insert_row(page, d, 4) >= 0) {
        ASSERT(h->free_space_start <= h->free_space_end,
               "invariante free_space_start <= free_space_end durante llenado");
    }
    ASSERT(h->free_space_start <= h->free_space_end,
           "invariante se mantiene cuando pagina esta llena");
    return 1;
}

static int test_capacidad_datos_no_solapan_directorio(void) {
    // Verificar que los datos (desde free_space_end) no invaden el directorio
    // (hasta free_space_start)
    char page[PAGE_SIZE];
    init_page(page);
    PageHeader *h = (PageHeader *)page;
    char d[4] = "XXX";
    while (insert_row(page, d, 4) >= 0) {}
    // El directorio ocupa [sizeof(PageHeader), free_space_start)
    // Los datos ocupan [free_space_end, PAGE_SIZE)
    // Deben ser disjuntos
    ASSERT(h->free_space_start <= h->free_space_end,
           "directorio y datos no se solapan (free_space_start <= free_space_end)");
    // El último slot escrito está en free_space_start - sizeof(SlotEntry)
    int last_slot_end = h->free_space_start;
    int row_data_start = h->free_space_end;
    ASSERT(last_slot_end <= row_data_start,
           "ultimo slot del directorio no invade el area de datos");
    return 1;
}

static int test_capacidad_delete_no_recupera_espacio_datos(void) {
    // Borrar slots libera estado pero NO compacta los datos de fila.
    // Tras llenar y borrar todo, no se puede insertar nada nuevo.
    char page[PAGE_SIZE];
    init_page(page);
    PageHeader *h = (PageHeader *)page;
    char d[4] = "XXX";
    int n = 0;
    while (insert_row(page, d, 4) >= 0) n++;
    // Borrar todos los slots
    for (int i = 0; i < n; i++) delete_row(page, i);
    // free_space_end no cambió: datos siguen en la misma posición
    // No hay espacio para nuevos datos aunque haya slots reutilizables
    int result = insert_row(page, d, 4);
    ASSERT_INT(-1, result,
               "insert falla sin espacio de datos aunque haya slots reutilizables");
    // Verificar que free_space_end sigue donde estaba
    ASSERT(h->free_space_end < PAGE_SIZE,
           "free_space_end no fue restaurado al borrar (datos no compactados)");
    return 1;
}


// ============================================================================
// BLOQUE 8: Slots más allá de num_slots
// ============================================================================

static int test_slots_mas_alla_de_num_slots_son_deleted_por_init(void) {
    // Después de insertar N slots, los slots [N, safe_limit) deben seguir
    // siendo SLOT_DELETED (inicializados por init_page).
    // safe_limit es el primer slot cuya posición en página >= free_space_end;
    // más allá de ese punto la memoria la ocupa el área de datos de filas.
    char page[PAGE_SIZE];
    init_page(page);
    int N = 10;
    for (int i = 0; i < N; i++) insert_row(page, "ab", 2);
    PageHeader *h  = (PageHeader *)page;
    SlotEntry  *sd = slot_dir(page);
    int safe_limit = (h->free_space_end - (int)sizeof(PageHeader)) / (int)sizeof(SlotEntry);
    for (int i = N; i < safe_limit; i++) {
        if (sd[i].state != SLOT_DELETED) {
            printf("    FAIL: slot_dir[%d].state=%d != SLOT_DELETED (linea %d)\n",
                   i, sd[i].state, __LINE__);
            tests_failed++;
            return 0;
        }
    }
    return 1;
}

static int test_read_row_fuera_de_num_slots_retorna_null(void) {
    char page[PAGE_SIZE];
    init_page(page);
    insert_row(page, "x", 1);
    // num_slots == 1, acceder a slot 1 o mayor debe retornar NULL
    ASSERT_PTR_NULL(read_row(page, 1),   "read_row(1) fuera de num_slots retorna NULL");
    ASSERT_PTR_NULL(read_row(page, 100), "read_row(100) fuera de num_slots retorna NULL");
    return 1;
}

static int test_get_row_size_fuera_de_num_slots_retorna_menos1(void) {
    char page[PAGE_SIZE];
    init_page(page);
    insert_row(page, "x", 1);
    ASSERT_INT(-1, get_row_size(page, 1),
               "get_row_size(1) fuera de num_slots retorna -1");
    ASSERT_INT(-1, get_row_size(page, -1),
               "get_row_size(-1) retorna -1");
    return 1;
}


// ============================================================================
// BLOQUE 9: Stress y patrones complejos de estado
// ============================================================================

static int test_stress_insert_delete_alternado_estado_correcto(void) {
    // 100 ciclos insert-delete: al final todos los slots deben ser DELETED
    char page[PAGE_SIZE];
    init_page(page);
    char d[] = "ciclo";
    for (int i = 0; i < 100; i++) {
        int slot = insert_row(page, d, 5);
        ASSERT(slot >= 0, "insert en ciclo retorna slot valido");
        ASSERT_INT(SLOT_NORMAL, slot_dir(page)[slot].state,
                   "estado NORMAL tras insert en ciclo");
        delete_row(page, slot);
        ASSERT_INT(SLOT_DELETED, slot_dir(page)[slot].state,
                   "estado DELETED tras delete en ciclo");
    }
    return 1;
}

static int test_stress_borrar_pares_reuse_estado_correcto(void) {
    char page[PAGE_SIZE];
    init_page(page);
    int slots[20];
    char d[8];
    for (int i = 0; i < 20; i++) {
        sprintf(d, "r%02d", i);
        slots[i] = insert_row(page, d, 3);
    }
    // Borrar pares
    for (int i = 0; i < 20; i += 2) {
        delete_row(page, slots[i]);
        ASSERT_INT(SLOT_DELETED, slot_dir(page)[slots[i]].state,
                   "slot par tiene estado DELETED tras borrar");
    }
    // Impares siguen NORMAL
    for (int i = 1; i < 20; i += 2) {
        ASSERT_INT(SLOT_NORMAL, slot_dir(page)[slots[i]].state,
                   "slot impar sigue NORMAL");
    }
    // Reinsertar en pares (reuso)
    for (int i = 0; i < 20; i += 2) {
        int sn = insert_row(page, "nuevo", 5);
        ASSERT_INT(SLOT_NORMAL, slot_dir(page)[sn].state,
                   "slot reutilizado tiene estado NORMAL");
    }
    return 1;
}

static int test_stress_todos_los_offsets_en_rango(void) {
    // Todos los offsets de slots NORMAL deben estar en [free_space_end, PAGE_SIZE)
    char page[PAGE_SIZE];
    init_page(page);
    PageHeader *h = (PageHeader *)page;
    char d[4] = "XXX";
    while (insert_row(page, d, 4) >= 0) {}
    SlotEntry *sd = slot_dir(page);
    for (int i = 0; i < h->num_slots; i++) {
        if (sd[i].state == SLOT_NORMAL) {
            ASSERT(sd[i].offset >= h->free_space_end,
                   "offset de slot NORMAL esta en el area de datos");
            ASSERT(sd[i].offset < PAGE_SIZE,
                   "offset de slot NORMAL no supera PAGE_SIZE");
        }
    }
    return 1;
}

static int test_stress_mix_insert_delete_verifica_datos(void) {
    // Insertar 15 filas, borrar impares, reemplazar con datos distintos,
    // verificar que todos los estados y datos son correctos
    char page[PAGE_SIZE];
    init_page(page);
    int slots[15];
    char original[15][8];
    for (int i = 0; i < 15; i++) {
        sprintf(original[i], "orig%02d", i);
        slots[i] = insert_row(page, original[i], 6);
    }
    // Borrar impares
    for (int i = 1; i < 15; i += 2) {
        delete_row(page, slots[i]);
    }
    // Reemplazar impares con nuevos datos
    char nuevo[8];
    for (int i = 1; i < 15; i += 2) {
        sprintf(nuevo, "new%02d", i);
        int sn = insert_row(page, nuevo, 5);
        ASSERT(sn >= 0, "insert de reemplazo retorna slot valido");
        ASSERT_INT(SLOT_NORMAL, slot_dir(page)[sn].state,
                   "slot de reemplazo tiene estado NORMAL");
    }
    // Verificar pares: datos originales intactos
    for (int i = 0; i < 15; i += 2) {
        char *r = read_row(page, slots[i]);
        ASSERT_PTR_NOTNULL(r, "slot par sigue legible");
        ASSERT_MEM(original[i], r, 6, "dato original par intacto");
    }
    return 1;
}

static int test_stress_pagina_llena_estado_consistente(void) {
    // Llenar completamente, verificar num_slots*sizeof(SlotEntry)+sizeof(PageHeader) == free_space_start
    char page[PAGE_SIZE];
    init_page(page);
    PageHeader *h = (PageHeader *)page;
    char d[4] = "XXX";
    while (insert_row(page, d, 4) >= 0) {}
    int expected_fss = (int)sizeof(PageHeader) + h->num_slots * (int)sizeof(SlotEntry);
    ASSERT_INT(expected_fss, h->free_space_start,
               "free_space_start == sizeof(PageHeader) + num_slots*sizeof(SlotEntry) cuando llena");
    return 1;
}


// ============================================================================
// MAIN
// ============================================================================

int main(void) {
    printf("=== TEST SLOT ENTRY ===\n\n");

    printf("-- Bloque 1: Estructura y constantes de SlotEntry --\n");
    RUN_TEST(test_slotentry_size_mayor_que_int);
    RUN_TEST(test_slotentry_size_exacto);
    RUN_TEST(test_constantes_distintas);
    RUN_TEST(test_slotentry_campos_accesibles);
    RUN_TEST(test_max_slots_razonable);

    printf("\n-- Bloque 2: init_page — inicializacion del directorio --\n");
    RUN_TEST(test_init_todos_slots_son_deleted);
    RUN_TEST(test_init_offsets_son_cero);
    RUN_TEST(test_init_dos_veces_resetea_directorio);
    RUN_TEST(test_init_free_space_start_correcto);

    printf("\n-- Bloque 3: Estado tras insert_row --\n");
    RUN_TEST(test_insert_estado_normal);
    RUN_TEST(test_insert_offset_no_cero);
    RUN_TEST(test_insert_offset_apunta_al_size_prefix);
    RUN_TEST(test_insert_multiples_offsets_distintos);
    RUN_TEST(test_insert_free_space_start_crece_sizeof_slotentry);
    RUN_TEST(test_insert_free_space_start_n_slots);

    printf("\n-- Bloque 4: Estado tras delete_row --\n");
    RUN_TEST(test_delete_estado_deleted);
    RUN_TEST(test_delete_no_afecta_slots_adyacentes);
    RUN_TEST(test_delete_read_row_retorna_null);
    RUN_TEST(test_delete_get_row_size_retorna_menos1);
    RUN_TEST(test_delete_no_modifica_free_space_start);
    RUN_TEST(test_delete_doble_no_crash);

    printf("\n-- Bloque 5: El estado es la autoridad (no el offset) --\n");
    RUN_TEST(test_estado_deleted_ignora_offset_valido);
    RUN_TEST(test_estado_deleted_ignora_offset_corrupto);
    RUN_TEST(test_estado_normal_con_offset_restaurado);
    RUN_TEST(test_redirect_no_tratado_como_deleted);

    printf("\n-- Bloque 6: Reutilizacion de slots borrados --\n");
    RUN_TEST(test_reuso_estado_restaurado_a_normal);
    RUN_TEST(test_reuso_offset_actualizado);
    RUN_TEST(test_reuso_free_space_start_no_crece);
    RUN_TEST(test_reuso_slot_vecino_intacto);
    RUN_TEST(test_reuso_primer_slot_borrado);

    printf("\n-- Bloque 7: Capacidad de pagina con SlotEntry --\n");
    RUN_TEST(test_capacidad_menor_que_con_int);
    RUN_TEST(test_capacidad_insert_retorna_menos1_cuando_llena);
    RUN_TEST(test_capacidad_invariante_free_space);
    RUN_TEST(test_capacidad_datos_no_solapan_directorio);
    RUN_TEST(test_capacidad_delete_no_recupera_espacio_datos);

    printf("\n-- Bloque 8: Slots mas alla de num_slots --\n");
    RUN_TEST(test_slots_mas_alla_de_num_slots_son_deleted_por_init);
    RUN_TEST(test_read_row_fuera_de_num_slots_retorna_null);
    RUN_TEST(test_get_row_size_fuera_de_num_slots_retorna_menos1);

    printf("\n-- Bloque 9: Stress y patrones complejos --\n");
    RUN_TEST(test_stress_insert_delete_alternado_estado_correcto);
    RUN_TEST(test_stress_borrar_pares_reuse_estado_correcto);
    RUN_TEST(test_stress_todos_los_offsets_en_rango);
    RUN_TEST(test_stress_mix_insert_delete_verifica_datos);
    RUN_TEST(test_stress_pagina_llena_estado_consistente);

    printf("\n=== RESULTADO: %d passed, %d failed, %d total ===\n",
           tests_passed, tests_failed, tests_passed + tests_failed);

    return tests_failed > 0 ? 1 : 0;
}
