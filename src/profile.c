#include "profile.h"
#include "log.h"
#include <errno.h>
#include <limits.h>
#include <sqlite3.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

const char *profile_link_path(void)
{
    const char *p = getenv("POCKETBOOK_STATISTICS_PROFILE_LINK");
    return p ? p : PROFILES_CURRENT_LINK;
}

/* One line each time the answer changes, so the log says which link was read
 * and who it named without growing by a line per screen refresh. */
static void note_profile(const char *how, const char *detail, int id)
{
    static int last = -2;
    static char last_how[16];
    if (id == last && strcmp(how, last_how) == 0)
        return;
    last = id;
    snprintf(last_how, sizeof(last_how), "%s", how);
    pb_log("profile: %s (%s) -> id %d", how, detail ? detail : "", id);
}

/* The last component of a link target: "/mnt/ext1/system/profiles/Elsa/" and
 * "../Elsa" both give "Elsa". 0 = ok. */
static int link_name(const char *target, char *out, size_t size)
{
    size_t len = strlen(target);
    while (len > 1 && target[len - 1] == '/')
        len--;
    size_t start = len;
    while (start > 0 && target[start - 1] != '/')
        start--;
    const size_t n = len - start;
    if (n == 0 || n >= size)
        return -1;
    memcpy(out, target + start, n);
    out[n] = '\0';
    return 0;
}

static sqlite3 *open_explorer(const char *path)
{
    sqlite3 *db = NULL;
    if (!path || sqlite3_open_v2(path, &db, SQLITE_OPEN_READONLY, NULL) != SQLITE_OK) {
        if (db)
            sqlite3_close(db);
        return NULL;
    }
    sqlite3_busy_timeout(db, 1000);
    return db;
}

static void copy_name(char *name, size_t size, const char *text)
{
    if (name && size)
        snprintf(name, size, "%s", text ? text : "");
}

int profile_active(const char *explorer_path, char *name, size_t name_size)
{
    copy_name(name, name_size, "");

    char target[PATH_MAX];
    const char *used = profile_link_path();
    const ssize_t r = readlink(used, target, sizeof(target) - 1);
    if (r < 0 && errno != ENOENT) {
        note_profile("unreadable", used, PROFILE_UNKNOWN);
        return PROFILE_UNKNOWN; /* there, but not something we can follow */
    }

    sqlite3 *db = open_explorer(explorer_path);
    sqlite3_stmt *st = NULL;
    int id = PROFILE_UNKNOWN;

    if (r < 0) {
        /* No link at all: a reader with profiles switched off, which has one
         * user and the firmware's own id for it. The name is a courtesy, so a
         * database that cannot give it is not a reason to lose the answer. */
        id = PROFILE_DEFAULT_ID;
        copy_name(name, name_size, "default");
        if (db &&
            sqlite3_prepare_v2(db, "SELECT name FROM profiles WHERE id = ?1", -1,
                               &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int(st, 1, PROFILE_DEFAULT_ID);
            if (sqlite3_step(st) == SQLITE_ROW && sqlite3_column_text(st, 0))
                copy_name(name, name_size,
                          (const char *)sqlite3_column_text(st, 0));
        }
        sqlite3_finalize(st);
        if (db)
            sqlite3_close(db);
        note_profile("no link", NULL, id);
        return id;
    }

    target[r] = '\0';
    char dir[256];
    if (link_name(target, dir, sizeof(dir)) != 0 || !db) {
        if (db)
            sqlite3_close(db);
        note_profile("bad target", target, PROFILE_UNKNOWN);
        return PROFILE_UNKNOWN;
    }
    /* The directory is named after the profile. An exact match wins; a
     * difference of case alone is still the same person. */
    if (sqlite3_prepare_v2(db,
                           "SELECT id, name FROM profiles"
                           " WHERE lower(name) = lower(?1)"
                           " ORDER BY (name = ?1) DESC, id LIMIT 1",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, dir, -1, SQLITE_STATIC);
        if (sqlite3_step(st) == SQLITE_ROW) {
            id = sqlite3_column_int(st, 0);
            copy_name(name, name_size, (const char *)sqlite3_column_text(st, 1));
        }
    }
    sqlite3_finalize(st);
    sqlite3_close(db);
    {
        char what[300];
        snprintf(what, sizeof(what), "%s -> %s", used, dir);
        note_profile(id == PROFILE_UNKNOWN ? "not in table" : "link", what, id);
    }
    return id;
}
