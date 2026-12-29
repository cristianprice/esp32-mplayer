/* Busy-file registry. See file_busy.h. Kept free of ESP-IDF calls (pthread works on both the chip and the
 * host) so it can be host-tested. */
#include <pthread.h>
#include <string.h>
#include "file_busy.h"

/* One open file. refs == 0 means the slot is free. gen changes every time a slot is freed, so a token kept
 * after its file was closed (and the slot reused) no longer matches and is ignored. */
typedef struct {
    char path[STORAGE_BUSY_PATH_MAX];   /* normalised */
    unsigned refs;
    unsigned gen;
} entry_t;

#define SLOT_BITS 4                     /* token = gen << SLOT_BITS | slot; STORAGE_BUSY_MAX must fit */
#define GEN_MASK  0x7ffffu              /* keeps tokens positive */
_Static_assert(STORAGE_BUSY_MAX <= (1 << SLOT_BITS), "slot index must fit in the token");

static entry_t table[STORAGE_BUSY_MAX];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

bool storage_path_normalise(const char *path, char *out, size_t size)
{
    if (!path || size < 2) return false;
    size_t len = 0;
    out[len++] = '/';
    const char *p = path;
    while (*p) {
        while (*p == '/') p++;                    /* collapse "//" and skip the leading '/' */
        const char *seg = p;
        while (*p && *p != '/') p++;
        size_t n = p - seg;
        if (!n || (n == 1 && seg[0] == '.')) continue;
        if (n == 2 && seg[0] == '.' && seg[1] == '.') {
            /* drop the last segment, but never go above the root */
            while (len > 1 && out[len - 1] != '/') len--;
            if (len > 1) len--;
            continue;
        }
        if (len > 1) {
            if (len + 1 >= size) return false;
            out[len++] = '/';
        }
        if (len + n >= size) return false;
        for (size_t i = 0; i < n; i++) {
            char c = seg[i];
            out[len++] = (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;   /* FAT is case-insensitive */
        }
    }
    out[len] = 0;
    return true;
}

/* Slot holding the normalised path, or -1. Caller holds the lock. */
static int find(const char *norm)
{
    for (int i = 0; i < STORAGE_BUSY_MAX; i++)
        if (table[i].refs && !strcmp(table[i].path, norm)) return i;
    return -1;
}

int storage_mark_open(const char *path)
{
    char norm[STORAGE_BUSY_PATH_MAX];
    if (!path || !path[0] || !storage_path_normalise(path, norm, sizeof(norm))) return -1;
    pthread_mutex_lock(&lock);
    int slot = find(norm);
    if (slot < 0) {
        for (int i = 0; i < STORAGE_BUSY_MAX && slot < 0; i++)
            if (!table[i].refs) slot = i;
        if (slot >= 0) strcpy(table[slot].path, norm);
    }
    int token = -1;
    if (slot >= 0) {
        table[slot].refs++;
        token = (int)((table[slot].gen & GEN_MASK) << SLOT_BITS | (unsigned)slot);
    }
    pthread_mutex_unlock(&lock);
    return token;
}

void storage_mark_close(int token)
{
    if (token < 0) return;
    unsigned slot = (unsigned)token & ((1u << SLOT_BITS) - 1);
    unsigned gen = (unsigned)token >> SLOT_BITS;
    if (slot >= STORAGE_BUSY_MAX) return;
    pthread_mutex_lock(&lock);
    entry_t *e = &table[slot];
    if (e->refs && (e->gen & GEN_MASK) == gen && --e->refs == 0) e->gen++;   /* last user: free the slot */
    pthread_mutex_unlock(&lock);
}

bool storage_file_busy(const char *path)
{
    char norm[STORAGE_BUSY_PATH_MAX];
    if (!path || !storage_path_normalise(path, norm, sizeof(norm))) return false;
    pthread_mutex_lock(&lock);
    bool busy = find(norm) >= 0;
    pthread_mutex_unlock(&lock);
    return busy;
}
