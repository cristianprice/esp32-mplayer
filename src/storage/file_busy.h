#pragma once
/*
 * Busy-file registry: which files on the SD card are open for playback right now.
 *
 * Why it exists: FATFS frees a file's clusters when it is deleted or truncated, even while another task still
 * reads it; the reader then decodes whatever is written there next. The FTP server asks this registry before
 * DELE, RNFR and STOR and answers "450 File is in use" instead of touching a file the player has open.
 *
 * The real safety net is FatFs's own lock table (CONFIG_FATFS_FS_LOCK in sdkconfig.defaults), which refuses
 * delete/rename/write-open of ANY open file and covers readers that never call this API. The registry adds
 * what FatFs cannot: a clear answer before the call (STOR would otherwise truncate first) and an "in use"
 * message instead of a generic EACCES. Missing a mark (e.g. a reader not wired yet) is therefore not unsafe.
 *
 * Paths are compared after normalisation: "/sdcard//Music/./A.MP3" and "/sdcard/music/a.mp3" are the same file
 * (FAT names are case-insensitive). 8.3 aliases ("LONGNA~1.MP3") are not matched; FS_LOCK still catches those.
 *
 * Tasks/locking: all functions are thread-safe (one pthread mutex, held only for a short table scan).
 * Memory: a small static table in internal RAM (STORAGE_BUSY_MAX paths). Pure C, host-tested in
 * tests/file_busy_test.c.
 */
#include <stdbool.h>
#include <stddef.h>

#define STORAGE_BUSY_MAX      6     /* distinct files open at once: audio + video + spares */
#define STORAGE_BUSY_PATH_MAX 256   /* normalised path length limit, matches the FTP server's */

/* Marks a file as open for reading. Returns a token for storage_mark_close(), or -1 if the path is empty/too
 * long or the table is full. Opening the same file twice shares one entry (reference counted). A -1 never
 * stops playback: callers just carry on without the extra protection. */
int storage_mark_open(const char *path);

/* Releases a token from storage_mark_open(). -1 (or any invalid token) is ignored, so callers can pass the
 * result of a failed mark without checking it. */
void storage_mark_close(int token);

/* True if the file at path (any spelling, see above) is currently marked open. */
bool storage_file_busy(const char *path);

/* Normalises path into out (size bytes): collapses "//", drops "." segments, resolves ".." (never above "/"),
 * removes a trailing '/', and lower-cases ASCII letters. Relative paths are treated as rooted at "/".
 * Returns false if the result does not fit. Exposed for the host test. */
bool storage_path_normalise(const char *path, char *out, size_t size);
