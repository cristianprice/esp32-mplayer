/* Host test for src/storage/file_busy.c:
 * cc -Wall -Wextra -Werror -Isrc/storage tests/file_busy_test.c src/storage/file_busy.c -lpthread && ./a.out */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "file_busy.h"

static void expect_norm(const char *in, const char *want)
{
    char out[STORAGE_BUSY_PATH_MAX];
    assert(storage_path_normalise(in, out, sizeof(out)));
    if (strcmp(out, want)) {
        printf("normalise(\"%s\") = \"%s\", want \"%s\"\n", in, out, want);
        assert(0);
    }
}

/* Separators, ".", "..", trailing slashes and case all collapse to one spelling */
static void normalises_paths(void)
{
    expect_norm("/sdcard/music/a.mp3", "/sdcard/music/a.mp3");
    expect_norm("/SDCARD//Music/./A.MP3", "/sdcard/music/a.mp3");
    expect_norm("/sdcard/music/", "/sdcard/music");
    expect_norm("/sdcard/x/../music/a.mp3", "/sdcard/music/a.mp3");
    expect_norm("/../../sdcard", "/sdcard");          /* ".." never goes above the root */
    expect_norm("/a/b/../..", "/");
    expect_norm("", "/");
    expect_norm("relative/f.wav", "/relative/f.wav");
    expect_norm("/sdcard/Café É.mp3", "/sdcard/café É.mp3");   /* only ASCII is folded */
}

/* Too-long results are rejected instead of truncated (a truncated path could match another file) */
static void rejects_overflow(void)
{
    char out[8];
    assert(storage_path_normalise("/abc", out, sizeof(out)));
    assert(!storage_path_normalise("/abcdefgh", out, sizeof(out)));
    assert(!storage_path_normalise("/abc/defg", out, sizeof(out)));
    char longp[STORAGE_BUSY_PATH_MAX + 10];
    memset(longp, 'a', sizeof(longp) - 1);
    longp[0] = '/';
    longp[sizeof(longp) - 1] = 0;
    assert(storage_mark_open(longp) == -1);
    assert(storage_mark_open("") == -1);
    assert(storage_mark_open(NULL) == -1);
}

/* Any spelling of a marked file is busy; it stops being busy after the last close */
static void refcounts_shared_entries(void)
{
    assert(!storage_file_busy("/sdcard/a.mp3"));
    int t1 = storage_mark_open("/sdcard/A.mp3");
    int t2 = storage_mark_open("/sdcard//a.MP3");
    assert(t1 >= 0 && t1 == t2);                       /* same file shares one entry */
    assert(storage_file_busy("/SDCARD/a.mp3"));
    assert(!storage_file_busy("/sdcard/b.mp3"));
    storage_mark_close(t1);
    assert(storage_file_busy("/sdcard/a.mp3"));        /* one user left */
    storage_mark_close(t2);
    assert(!storage_file_busy("/sdcard/a.mp3"));
}

/* A token kept after its file closed must not release whatever reuses the slot */
static void ignores_stale_and_invalid_tokens(void)
{
    int old = storage_mark_open("/sdcard/old.mp3");
    storage_mark_close(old);
    int now = storage_mark_open("/sdcard/new.mp3");
    assert(now >= 0 && now != old);
    storage_mark_close(old);                           /* stale: ignored */
    assert(storage_file_busy("/sdcard/new.mp3"));
    storage_mark_close(-1);
    storage_mark_close(0x7fffffff);
    assert(storage_file_busy("/sdcard/new.mp3"));
    storage_mark_close(now);
    assert(!storage_file_busy("/sdcard/new.mp3"));
}

/* A full table fails soft (-1) and frees up again */
static void full_table_fails_soft(void)
{
    int t[STORAGE_BUSY_MAX];
    char p[32];
    for (int i = 0; i < STORAGE_BUSY_MAX; i++) {
        snprintf(p, sizeof(p), "/sdcard/f%d", i);
        t[i] = storage_mark_open(p);
        assert(t[i] >= 0);
    }
    assert(storage_mark_open("/sdcard/extra") == -1);
    assert(storage_mark_open("/sdcard/F0") == t[0]);   /* an already open file still gets its entry */
    storage_mark_close(t[0]);
    storage_mark_close(t[0]);
    assert(storage_mark_open("/sdcard/extra") >= 0);
    for (int i = 1; i < STORAGE_BUSY_MAX; i++) storage_mark_close(t[i]);
}

int main(void)
{
    normalises_paths();
    rejects_overflow();
    refcounts_shared_entries();
    ignores_stale_and_invalid_tokens();
    full_table_fails_soft();
    puts("file_busy_test: all passed");
    return 0;
}
