#include "tracker.h"
#include "daemon.h"
#include "log.h"
#include "stats_db.h"
#define STR_(x) #x
#define STR(x) STR_(x)
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static const char *SCHEMA =
    "CREATE TABLE IF NOT EXISTS sessions ("
    /* Whose reading: books_settings.profileid of the row that was measured. The
     * books are shared between the reader's users, the sessions are not. */
    "  profile_id INTEGER NOT NULL DEFAULT 0,"
    "  book_id INTEGER NOT NULL,"
    "  start_time INTEGER NOT NULL,"   /* = opentime aus explorer-3 */
    "  end_time INTEGER NOT NULL,"     /* = letztes position_ts */
    "  active_seconds INTEGER NOT NULL DEFAULT 0,"
    "  pages_start INTEGER,"           /* NULL = unbekannt */
    "  pages_end INTEGER,"
    "  recovered INTEGER NOT NULL DEFAULT 0,"
    /* Running total of counted device sleep as of end_time. The next
     * observation subtracts the difference from the window it bills, so a
     * closed cover costs nothing. */
    "  sleep_end INTEGER NOT NULL DEFAULT 0,"
    /* Pages this row is credited with — not pages_end - pages_start. Those two
     * are positions, and a position also moves by navigation: a footnote link
     * jumps hundreds of pages and back. Only what was believed as reading is
     * added here, which makes this the one column a pace may be built on. */
    "  pages_read INTEGER NOT NULL DEFAULT 0,"
    "  PRIMARY KEY (profile_id, book_id, start_time));"
    /* One row per (profile, book): the page and the finished flag are each
     * user's own in the firmware, and this is the copy the screens read. */
    "CREATE TABLE IF NOT EXISTS books ("
    "  profile_id INTEGER NOT NULL DEFAULT 0,"
    "  book_id INTEGER NOT NULL,"
    "  title TEXT, author TEXT, cover TEXT,"
    "  cpage INTEGER, npage INTEGER, completed INTEGER,"
    "  last_seen INTEGER,"
    "  PRIMARY KEY (profile_id, book_id));"
    "CREATE TABLE IF NOT EXISTS meta (key TEXT PRIMARY KEY, value INTEGER);";

/* Retrofits rows written by older versions: recovered spans were capped far
 * too generously and carried a pages_start they had no measured time for.
 * Idempotent, runs on every daemon start. */
static const char *MIGRATE =
    "UPDATE sessions SET pages_start = NULL"
    " WHERE recovered = 1 AND pages_start IS NOT NULL;"
    "UPDATE sessions SET active_seconds = " STR(RECOVERED_CAP_SECONDS)
    " WHERE recovered = 1 AND active_seconds > " STR(RECOVERED_CAP_SECONDS) ";"
    /* No session is worth more wall clock than it spans. Rows written before
     * 1.6.2-rc4 could be: the daemon and the app each credited the same
     * stretch from their own last-seen position, so 22 minutes of reading
     * landed as 44 and one evening reported 208 minutes for 92. The slack of
     * one second is the midnight split, whose first row ends at midnight - 1
     * while holding the seconds up to midnight itself. A row of an early
     * version can end before it starts; it spans nothing, not a negative time. */
    "UPDATE sessions SET active_seconds = MAX(0, end_time - start_time)"
    " WHERE recovered = 0"
    " AND active_seconds > MAX(0, end_time - start_time) + 1;"
    /* What the clamp made of those rows before it knew that. */
    "UPDATE sessions SET active_seconds = 0 WHERE active_seconds < 0;"
    /* Stamped once, on the first run: before this moment the firmware kept no
     * session history, so anything we reconstruct for earlier days is a guess
     * and must not be presented as measured reading. An upgrade from a version
     * without the marker dates it to the first session that was measured. */
    "INSERT OR IGNORE INTO meta (key, value) VALUES ('tracking_since',"
    " COALESCE((SELECT MIN(start_time) FROM sessions WHERE recovered = 0),"
    "          strftime('%s','now')));";

static int exec1(sqlite3 *db, const char *sql)
{
    char *err = NULL;
    if (sqlite3_exec(db, sql, NULL, NULL, &err) != SQLITE_OK) {
        fprintf(stderr, "sql error: %s\n", err ? err : "?");
        sqlite3_free(err);
        return -1;
    }
    return 0;
}

static void split_legacy_midnight(tracker *t);
static void backfill_pages_read(tracker *t);

static sqlite3 *open_explorer(const char *path);

/* Does `table` exist, and does it have `column`? */
static int table_has_column(sqlite3 *db, const char *table, const char *column,
                            int *exists)
{
    char sql[96];
    snprintf(sql, sizeof(sql), "PRAGMA table_info(%s)", table);
    sqlite3_stmt *st = NULL;
    int has = 0, any = 0;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK) {
        while (sqlite3_step(st) == SQLITE_ROW) {
            any = 1;
            const char *name = (const char *)sqlite3_column_text(st, 1);
            if (name && strcmp(name, column) == 0)
                has = 1;
        }
    }
    sqlite3_finalize(st);
    if (exists)
        *exists = any;
    return has;
}

/* A copy of the statistics file before its first change of shape, kept next to
 * it. Never overwritten: the first copy is the one that holds the old data.
 *
 * Made with SQLite's own backup, not by reading the file: closing any other
 * descriptor of a file SQLite has locked drops the process's locks on it (POSIX
 * locks belong to the process, not the descriptor). It runs before the
 * migration's transaction, since a connection that is writing cannot be the
 * source of one; the copy is written aside and moved into place only if it
 * still has the old shape and nobody else has put one there. */
static void backup_before_profiles(sqlite3 *src, const char *stats_path)
{
    char dst[1024], tmp[1100];
    snprintf(dst, sizeof(dst), "%s.pre-profiles", stats_path);
    snprintf(tmp, sizeof(tmp), "%s.%d.tmp", dst, (int)getpid());
    struct stat sb;
    if (stat(dst, &sb) == 0)
        return;
    sqlite3 *out = NULL;
    int ok = 0;
    if (sqlite3_open(tmp, &out) == SQLITE_OK) {
        sqlite3_backup *b = sqlite3_backup_init(out, "main", src, "main");
        if (b) {
            int rc;
            for (int i = 0; i < 6 && ((rc = sqlite3_backup_step(b, -1)) == SQLITE_BUSY ||
                                      rc == SQLITE_LOCKED); i++)
                sqlite3_sleep(250);
            ok = sqlite3_backup_step(b, 0) == SQLITE_DONE;
            sqlite3_backup_finish(b);
        }
    }
    if (out)
        sqlite3_close(out);
    if (ok) {
        /* Keep it only if it really is the old shape: a copy that another
         * process made after migrating must not take the place of one made
         * before. (The storage is FAT, which has no hard links to do this
         * atomically; this check and the one on `dst` are what is left.) */
        sqlite3 *chk = NULL;
        int old_shape = 0;
        if (sqlite3_open(tmp, &chk) == SQLITE_OK) {
            int exists = 0;
            old_shape = !table_has_column(chk, "sessions", "profile_id", &exists) && exists;
        }
        if (chk)
            sqlite3_close(chk);
        if (old_shape && stat(dst, &sb) != 0)
            rename(tmp, dst);
    }
    unlink(tmp);
}

/* temp.book_owner: for each book, the profile that opened it most recently
 * according to the firmware library. Sessions written before profiles existed
 * do not say whose they were; the book's newest reader is the best guess there
 * is, and with a single user (or no library to ask) it is profile 1 anyway.
 * temp.book_opens keeps every (book, profile, opentime): a session that began
 * at the second a profile opened the book is that profile's, whoever read the
 * book last.
 *
 * -1 = the library is there but busy. That is not "nobody owns these books":
 * the migration runs once, and guessing here would give every user's reading to
 * profile 1 for good, so the caller gives up and the next start tries again. */
static int load_book_owners(tracker *t)
{
    sqlite3_exec(t->stats,
                 "CREATE TEMP TABLE IF NOT EXISTS book_owner ("
                 " book_id INTEGER PRIMARY KEY, profile_id INTEGER NOT NULL);"
                 "CREATE TEMP TABLE IF NOT EXISTS book_opens ("
                 " book_id INTEGER NOT NULL, profile_id INTEGER NOT NULL,"
                 " opentime INTEGER NOT NULL);"
                 "DELETE FROM temp.book_owner;"
                 "DELETE FROM temp.book_opens;",
                 NULL, NULL, NULL);
    if (!t->explorer_path || !*t->explorer_path)
        return 0;
    sqlite3 *db = open_explorer(t->explorer_path);
    if (!db)
        return 0;
    /* Longer than a poll would wait: this happens once. */
    sqlite3_busy_timeout(db, 5000);
    sqlite3_stmt *sel = NULL, *ins = NULL, *ins_open = NULL;
    /* Oldest open first, so that the newest overwrites. A firmware without
     * profiles has no such column; there the prepare fails and everything
     * stays with profile 1. */
    if (sqlite3_prepare_v2(db,
                           "SELECT bookid, profileid, IFNULL(opentime,0) FROM books_settings"
                           " WHERE profileid > 0 ORDER BY IFNULL(opentime,0)",
                           -1, &sel, NULL) == SQLITE_OK &&
        sqlite3_prepare_v2(t->stats,
                           "INSERT OR REPLACE INTO temp.book_owner VALUES (?1, ?2)",
                           -1, &ins, NULL) == SQLITE_OK &&
        sqlite3_prepare_v2(t->stats,
                           "INSERT INTO temp.book_opens VALUES (?1, ?2, ?3)",
                           -1, &ins_open, NULL) == SQLITE_OK) {
        while (sqlite3_step(sel) == SQLITE_ROW) {
            sqlite3_bind_int64(ins, 1, sqlite3_column_int64(sel, 0));
            sqlite3_bind_int(ins, 2, sqlite3_column_int(sel, 1));
            sqlite3_step(ins);
            sqlite3_reset(ins);
            /* A profile that never opened the book has 0 there: no match. */
            if (sqlite3_column_int64(sel, 2) > 0) {
                sqlite3_bind_int64(ins_open, 1, sqlite3_column_int64(sel, 0));
                sqlite3_bind_int(ins_open, 2, sqlite3_column_int(sel, 1));
                sqlite3_bind_int64(ins_open, 3, sqlite3_column_int64(sel, 2));
                sqlite3_step(ins_open);
                sqlite3_reset(ins_open);
            }
        }
    }
    /* The library's own last word, from the prepare or from the last step. */
    const int rc = sqlite3_errcode(db);
    sqlite3_finalize(ins_open);
    sqlite3_finalize(ins);
    sqlite3_finalize(sel);
    sqlite3_close(db);
    return rc == SQLITE_BUSY || rc == SQLITE_LOCKED ? -1 : 0;
}

/* The hand-set totals of a version without profiles are one pair of numbers;
 * they go to the profile that holds most of the migrated reading. */
static void move_manual_offsets(tracker *t)
{
    int target = 1;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(t->stats,
                           "SELECT profile_id FROM sessions GROUP BY profile_id"
                           " ORDER BY COUNT(*) DESC, profile_id LIMIT 1",
                           -1, &st, NULL) == SQLITE_OK &&
        sqlite3_step(st) == SQLITE_ROW)
        target = sqlite3_column_int(st, 0);
    sqlite3_finalize(st);
    const char *bases[] = {META_OFFSET_SECONDS, META_OFFSET_BOOKS};
    for (int i = 0; i < 2; i++) {
        char key[96];
        stats_profile_key(key, sizeof(key), bases[i], target);
        if (sqlite3_prepare_v2(t->stats,
                               "UPDATE OR REPLACE meta SET key = ?1 WHERE key = ?2",
                               -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_text(st, 1, key, -1, SQLITE_STATIC);
            sqlite3_bind_text(st, 2, bases[i], -1, SQLITE_STATIC);
            sqlite3_step(st);
        }
        sqlite3_finalize(st);
    }
}

/* Version 2.1.1 and earlier keep one set of statistics. This gives every
 * session and book a profile and leaves the old rows where they were:
 * `sessions` and `books` are rebuilt with profile_id in their keys, in one
 * transaction, after a copy of the file has been kept.
 *
 * The daemon and the app both open the database, and both come through here.
 * BEGIN IMMEDIATE makes the second wait for the first, and the check is made
 * again inside the lock, so the work is done once. 0 = nothing (more) to do. */
/* BEGIN IMMEDIATE and COMMIT can both find the file busy for longer than one
 * busy timeout while another process copies a large table or finishes its own
 * writes; the transaction stays valid, so asking again is right. */
static int exec_busy(sqlite3 *db, const char *sql)
{
    int rc = SQLITE_BUSY;
    for (int i = 0; i < 6 && rc == SQLITE_BUSY; i++)
        rc = sqlite3_exec(db, sql, NULL, NULL, NULL);
    if (rc != SQLITE_OK)
        fprintf(stderr, "sql error: %s\n", sqlite3_errmsg(db));
    return rc == SQLITE_OK ? 0 : -1;
}

static int migrate_profiles(tracker *t, const char *stats_path)
{
    int sessions_exist = 0, books_exist = 0;
    int sessions_new = table_has_column(t->stats, "sessions", "profile_id", &sessions_exist);
    int books_new = table_has_column(t->stats, "books", "profile_id", &books_exist);
    if ((!sessions_exist || sessions_new) && (!books_exist || books_new))
        return 0;

    backup_before_profiles(t->stats, stats_path);
    if (exec_busy(t->stats, "BEGIN IMMEDIATE") != 0)
        return -1;
    sessions_new = table_has_column(t->stats, "sessions", "profile_id", &sessions_exist);
    books_new = table_has_column(t->stats, "books", "profile_id", &books_exist);
    const int redo_sessions = sessions_exist && !sessions_new;
    const int redo_books = books_exist && !books_new;
    if (!redo_sessions && !redo_books) {
        exec_busy(t->stats, "COMMIT");
        return 0;
    }

    int rc = load_book_owners(t);
    if (rc != 0)
        pb_log("migrate: the library is busy");
    int moved_sessions = 0, moved_books = 0;
    if (rc == 0 && redo_sessions) {
        /* Columns that older versions added later; absent in the oldest files. */
        sqlite3_exec(t->stats,
                     "ALTER TABLE sessions ADD COLUMN sleep_end INTEGER NOT NULL"
                     " DEFAULT 0", NULL, NULL, NULL);
        sqlite3_exec(t->stats,
                     "ALTER TABLE sessions ADD COLUMN pages_read INTEGER NOT NULL"
                     " DEFAULT 0", NULL, NULL, NULL);
        rc |= exec1(t->stats, "ALTER TABLE sessions RENAME TO sessions_old");
    }
    if (rc == 0 && redo_books)
        rc |= exec1(t->stats, "ALTER TABLE books RENAME TO books_old");
    if (rc == 0)
        rc = exec1(t->stats, SCHEMA);
    if (rc == 0 && redo_sessions) {
        rc = exec1(t->stats,
                   "INSERT INTO sessions (profile_id, book_id, start_time, end_time,"
                   "  active_seconds, pages_start, pages_end, recovered, sleep_end,"
                   "  pages_read)"
                   " SELECT COALESCE("
                   "  (SELECT p.profile_id FROM temp.book_opens p"
                   "   WHERE p.book_id = s.book_id AND p.opentime = s.start_time"
                   "   ORDER BY p.profile_id LIMIT 1),"
                   "  (SELECT o.profile_id FROM temp.book_owner o"
                   "   WHERE o.book_id = s.book_id), 1),"
                   "  s.book_id, s.start_time, s.end_time, s.active_seconds,"
                   "  s.pages_start, s.pages_end, s.recovered, s.sleep_end,"
                   "  s.pages_read FROM sessions_old s");
        moved_sessions = sqlite3_changes(t->stats);
    }
    if (rc == 0 && redo_books) {
        rc = exec1(t->stats,
                   "INSERT INTO books (profile_id, book_id, title, author, cover,"
                   "  cpage, npage, completed, last_seen)"
                   " SELECT COALESCE((SELECT o.profile_id FROM temp.book_owner o"
                   "                  WHERE o.book_id = b.book_id), 1),"
                   "  b.book_id, b.title, b.author, b.cover, b.cpage, b.npage,"
                   "  b.completed, b.last_seen FROM books_old b");
        moved_books = sqlite3_changes(t->stats);
    }
    if (rc == 0 && redo_sessions)
        move_manual_offsets(t);
    if (rc == 0 && redo_sessions)
        rc = exec1(t->stats, "DROP TABLE sessions_old");
    if (rc == 0 && redo_books)
        rc = exec1(t->stats, "DROP TABLE books_old");
    sqlite3_exec(t->stats, "DROP TABLE IF EXISTS temp.book_owner;"
                           "DROP TABLE IF EXISTS temp.book_opens;", NULL, NULL, NULL);

    if (rc != 0) {
        /* Nothing of it was committed: the file is as it was found. */
        exec1(t->stats, "ROLLBACK");
        pb_log("migrate: to profiles failed, statistics left as they were");
        return -1;
    }
    if (exec_busy(t->stats, "COMMIT") != 0) {
        sqlite3_exec(t->stats, "ROLLBACK", NULL, NULL, NULL); /* may be gone already */
        return -1;
    }
    pb_log("migrate: %d sessions and %d books given to profiles; the old file is"
           " kept as statistics.db.pre-profiles", moved_sessions, moved_books);
    return 0;
}


static int open_stats(tracker *t, const char *stats_path)
{
    if (sqlite3_open(stats_path, &t->stats) != SQLITE_OK)
        return -1;
    sqlite3_busy_timeout(t->stats, 2000);
    /* Before the schema: a file from a version without profiles has tables the
     * schema would leave as they are. */
    if (migrate_profiles(t, stats_path) != 0)
        return -1;
    if (exec1(t->stats, SCHEMA) != 0)
        return -1;
    /* Added in 1.6.4. The statement failing because the column is already
     * there is the check, so the error is the expected case and is ignored;
     * existing rows start at 0, which is also where sleep_total starts. */
    sqlite3_exec(t->stats,
                 "ALTER TABLE sessions ADD COLUMN sleep_end INTEGER NOT NULL"
                 " DEFAULT 0",
                 NULL, NULL, NULL);
    /* Added in 1.6.5, the same way. */
    sqlite3_exec(t->stats,
                 "ALTER TABLE sessions ADD COLUMN pages_read INTEGER NOT NULL"
                 " DEFAULT 0",
                 NULL, NULL, NULL);
    if (exec1(t->stats, MIGRATE) != 0)
        return -1;
    split_legacy_midnight(t);
    backfill_pages_read(t);
    return 0;
}

int tracker_init(tracker *t, const char *stats_path, const char *explorer_path)
{
    memset(t, 0, sizeof(*t));
    t->explorer_path = explorer_path;
    if (open_stats(t, stats_path) == 0)
        return 0;
    /* The callers walk away from a tracker that did not start, and catchUp()
     * tries again every minute: a connection left open here would pile up. */
    tracker_close(t);
    return -1;
}

void tracker_close(tracker *t)
{
    if (t->stats)
        sqlite3_close(t->stats);
    t->stats = NULL;
}

/* Always open the firmware DB briefly and read-only. */
static sqlite3 *open_explorer(const char *path)
{
    sqlite3 *db = NULL;
    if (sqlite3_open_v2(path, &db, SQLITE_OPEN_READONLY, NULL) != SQLITE_OK) {
        if (db)
            sqlite3_close(db);
        return NULL;
    }
    sqlite3_busy_timeout(db, 1000);
    return db;
}

/* The profile column: books_settings.profileid, or — on a firmware old enough
 * to have no profiles — the one user there is, which is the firmware's own id 1
 * everywhere else. */
#define STATE_COLUMNS(PROFILE) \
    "SELECT s.bookid, s.opentime, s.position_ts," \
    "  IFNULL(s.cpage,0), IFNULL(s.npage,0), IFNULL(s.completed,0)," \
    "  IFNULL(b.title,''), IFNULL(b.author,''), " PROFILE ","
#define PROFILE_COLUMN "IFNULL(s.profileid,0)"
#define PROFILE_NONE "1"
#define STATE_SOURCE \
    " FROM books_settings s JOIN books_impl b ON b.id = s.bookid" \
    " WHERE s.opentime > 0 AND s.position_ts > 0"

/* The cover key is the bare file hash. It comes from books_fast_hashes, which
 * has a row for every book the library ever indexed — files only lists what is
 * still on disk, so a deleted book would lose its key and with it any chance
 * of ever showing a thumbnail again. */
#define COVER_FROM_HASHES \
    "  IFNULL((SELECT lower(hex(h.fast_hash)) FROM books_fast_hashes h" \
    "          WHERE h.book_id = s.bookid LIMIT 1), '')"
/* Older explorer-3 schemas have no such table; losing tracking over a cover
 * key would be a poor trade, so those fall back to the file's own hash. */
#define COVER_FROM_FILES \
    "  IFNULL((SELECT lower(hex(f.fast_hash)) FROM files f" \
    "          WHERE f.book_id = s.bookid ORDER BY f.storageid LIMIT 1), '')"

/* ?1 is the profile to look at; below zero it is every profile, which is what
 * the tracker itself wants — it measures whoever opened a book last. Without
 * the column there is one profile, 1. */
#define ONE_PROFILE " AND (?1 < 0 OR s.profileid = ?1)"
#define ONE_PROFILE_NONE " AND (?1 < 0 OR ?1 = 1)"
/* ?2 is one book, or below zero any. */
#define NEWEST " AND (?2 < 0 OR s.bookid = ?2) ORDER BY s.opentime DESC LIMIT 1"

/* The first statement the library's schema accepts: the firmware's own
 * profiles and its cover table first, then the oldest layouts, down to a
 * library with neither. */
#define STATEMENTS(TAIL_PROFILE, TAIL_NONE, TAIL) \
    { STATE_COLUMNS(PROFILE_COLUMN) COVER_FROM_HASHES STATE_SOURCE TAIL_PROFILE TAIL, \
      STATE_COLUMNS(PROFILE_COLUMN) COVER_FROM_FILES STATE_SOURCE TAIL_PROFILE TAIL, \
      STATE_COLUMNS(PROFILE_NONE) COVER_FROM_HASHES STATE_SOURCE TAIL_NONE TAIL, \
      STATE_COLUMNS(PROFILE_NONE) COVER_FROM_FILES STATE_SOURCE TAIL_NONE TAIL }
static const char *STATE_SQL[] = STATEMENTS(ONE_PROFILE, ONE_PROFILE_NONE, NEWEST);
static const char *RECOVER_SQL[] = STATEMENTS("", "", "");
#define N_STATEMENTS 4

/* Prepares the first statement the schema accepts. */
static int prepare_supported(sqlite3 *db, const char **sql, sqlite3_stmt **st)
{
    for (int i = 0; i < N_STATEMENTS; i++)
        if (sqlite3_prepare_v2(db, sql[i], -1, st, NULL) == SQLITE_OK)
            return 0;
    return -1;
}

static void fill_state(sqlite3_stmt *st, pb_state *out)
{
    memset(out, 0, sizeof(*out));
    out->bookid = sqlite3_column_int64(st, 0);
    out->opentime = sqlite3_column_int64(st, 1);
    out->position_ts = sqlite3_column_int64(st, 2);
    out->cpage = sqlite3_column_int(st, 3);
    out->npage = sqlite3_column_int(st, 4);
    out->completed = sqlite3_column_int(st, 5);
    snprintf(out->title, sizeof(out->title), "%s", sqlite3_column_text(st, 6));
    snprintf(out->author, sizeof(out->author), "%s", sqlite3_column_text(st, 7));
    out->profileid = sqlite3_column_int(st, 8);
    snprintf(out->cover, sizeof(out->cover), "%s", sqlite3_column_text(st, 9));
}

int tracker_read_state(const char *explorer_path, pb_state *out)
{
    return tracker_read_state_for(explorer_path, -1, out);
}

static int read_state(const char *explorer_path, int profile, int64_t bookid,
                      pb_state *out)
{
    sqlite3 *db = open_explorer(explorer_path);
    if (!db)
        return -1;
    sqlite3_stmt *st = NULL;
    int rc = 1;
    if (prepare_supported(db, STATE_SQL, &st) == 0) {
        sqlite3_bind_int(st, 1, profile);
        sqlite3_bind_int64(st, 2, bookid);
        if (sqlite3_step(st) == SQLITE_ROW) {
            fill_state(st, out);
            rc = 0;
        }
    } else {
        rc = -1;
    }
    sqlite3_finalize(st);
    sqlite3_close(db);
    return rc;
}

int tracker_read_state_for(const char *explorer_path, int profile, pb_state *out)
{
    return read_state(explorer_path, profile, -1, out);
}

static int file_exists(const char *path)
{
    struct stat sb;
    return stat(path, &sb) == 0;
}

/* Copies the firmware's cover into our own cache the first time a book is
 * seen. Both halves of that matter: the firmware drops its cache entry when
 * the book is deleted, and a finished book is usually deleted soon after — so
 * this copy, taken while the book is still here, is the only thumbnail a
 * finished book will still have next year.
 *
 * Runs in the poll path, so it allocates nothing and does nothing at all once
 * the copy exists. */
static void adopt_cover(const char *hash)
{
    if (!hash || !*hash)
        return;

    char dest[256];
    snprintf(dest, sizeof(dest), OWN_COVER_DIR "/fw_%s.png", hash);
    if (file_exists(dest))
        return;

    /* The firmware prefixes the file with the storage the book sits on. */
    char src[256];
    int found = 0;
    for (int storage = 1; storage <= 4 && !found; storage++) {
        snprintf(src, sizeof(src), COVER_DIR "/%d%s.png", storage, hash);
        found = file_exists(src);
    }
    if (!found)
        return;

    mkdir(OWN_COVER_DIR, 0755);
    FILE *in = fopen(src, "rb");
    if (!in)
        return;
    FILE *out = fopen(dest, "wb");
    if (!out) {
        fclose(in);
        return;
    }

    char buf[8192];
    size_t n;
    int ok = 1;
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
        if (fwrite(buf, 1, n, out) != n) {
            ok = 0;
            break;
        }
    }
    fclose(in);
    if (fclose(out) != 0)
        ok = 0;
    if (!ok)
        unlink(dest); /* half a PNG is worse than none */
}

static void upsert_book(tracker *t, const pb_state *s)
{
    sqlite3_stmt *st = NULL;
    const char *sql =
        "INSERT INTO books (profile_id, book_id, title, author, cover, cpage, npage,"
        " completed, last_seen)"
        " VALUES (?9,?1,?2,?3,?4,?5,?6,?7,?8)"
        " ON CONFLICT(profile_id, book_id) DO UPDATE SET title=?2, author=?3, cover=?4,"
        "  cpage=?5, npage=?6, completed=?7, last_seen=?8";
    if (sqlite3_prepare_v2(t->stats, sql, -1, &st, NULL) != SQLITE_OK)
        return;
    sqlite3_bind_int64(st, 1, s->bookid);
    sqlite3_bind_text(st, 2, s->title, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 3, s->author, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 4, s->cover, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(st, 5, s->cpage);
    sqlite3_bind_int(st, 6, s->npage);
    sqlite3_bind_int(st, 7, s->completed);
    sqlite3_bind_int64(st, 8, s->position_ts);
    sqlite3_bind_int(st, 9, s->profileid);
    sqlite3_step(st);
    sqlite3_finalize(st);
    adopt_cover(s->cover);
}

/* pages_end of this book's last earlier session *of this profile*, -1 if none,
 * and through `end_time` the moment that page was last recorded — which is what
 * says whether the firmware has stamped a position since. Another user's pages
 * in the same book are no baseline for this one. */
static int prev_pages_end_at(tracker *t, int profile, int64_t bookid,
                             int64_t before, int64_t *end_time)
{
    sqlite3_stmt *st = NULL;
    int val = -1;
    const char *sql =
        "SELECT pages_end, end_time FROM sessions WHERE book_id=?1"
        " AND profile_id=?3 AND start_time<?2 AND pages_end IS NOT NULL"
        " ORDER BY start_time DESC LIMIT 1";
    if (end_time)
        *end_time = 0;
    if (sqlite3_prepare_v2(t->stats, sql, -1, &st, NULL) != SQLITE_OK)
        return -1;
    sqlite3_bind_int64(st, 1, bookid);
    sqlite3_bind_int64(st, 2, before);
    sqlite3_bind_int(st, 3, profile);
    if (sqlite3_step(st) == SQLITE_ROW) {
        val = sqlite3_column_int(st, 0);
        if (end_time)
            *end_time = sqlite3_column_int64(st, 1);
    }
    sqlite3_finalize(st);
    return val;
}

static int prev_pages_end(tracker *t, int profile, int64_t bookid, int64_t before)
{
    return prev_pages_end_at(t, profile, bookid, before, NULL);
}

/* Wall clock and the monotonic clock disagree by exactly the time the device
 * spent suspended: CLOCK_MONOTONIC stops with the CPU, time() does not. That
 * difference is the only signal on this firmware that can tell an hour of
 * reading from an hour of the reader lying closed — position_ts cannot, because
 * the firmware writes it when the reader saves state, every 15 to 75 minutes,
 * not on a page turn. */
int64_t pb_monotonic_seconds(void)
{
#ifdef CLOCK_MONOTONIC
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
        return (int64_t)ts.tv_sec;
#endif
    return 0;
}

static int64_t meta_get(tracker *t, const char *key, int64_t missing)
{
    sqlite3_stmt *st = NULL;
    int64_t v = missing;
    if (sqlite3_prepare_v2(t->stats, "SELECT value FROM meta WHERE key=?1", -1,
                           &st, NULL) != SQLITE_OK)
        return v;
    sqlite3_bind_text(st, 1, key, -1, SQLITE_STATIC);
    if (sqlite3_step(st) == SQLITE_ROW)
        v = sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    return v;
}

static void meta_set(tracker *t, const char *key, int64_t value)
{
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(
            t->stats, "INSERT OR REPLACE INTO meta (key,value) VALUES (?1,?2)",
            -1, &st, NULL) != SQLITE_OK)
        return;
    sqlite3_bind_text(st, 1, key, -1, SQLITE_STATIC);
    sqlite3_bind_int64(st, 2, value);
    sqlite3_step(st);
    sqlite3_finalize(st);
}

/* Runs on every observation, which for the daemon is once a poll. Between two
 * polls the monotonic clock advances by the loop's own sleep and no more, while
 * the wall clock also counts whatever the device spent suspended in between;
 * the difference is that suspend, and a long one is the book put down. Only
 * marks one poll apart are classified, so the app's catchUp() — which looks
 * hours after the last mark — contributes nothing rather than blaming a whole
 * afternoon on sleep. The total is persisted only when it grows, because the
 * poll path must not write to flash every thirty seconds. */
static int64_t note_sleep(tracker *t)
{
    const int64_t wall = (int64_t)time(NULL);
    const int64_t mono = pb_monotonic_seconds();
    int64_t total = meta_get(t, "sleep_total", 0);
    const int64_t dw = wall - t->mark_wall;
    const int64_t dm = mono - t->mark_mono;

    /* dm below zero is a reboot, dw below zero the clock being set; either
     * costs one interval of classification and nothing else. */
    if (t->mark_wall > 0 && dm >= 0 && dm <= 2 * POLL_SECONDS && dw > dm) {
        const int64_t slept = dw - dm;
        if (slept >= DEEP_SLEEP_SECONDS) {
            total += slept;
            meta_set(t, "sleep_total", total);
        }
        if (slept >= SLEEP_LOG_SECONDS)
            pb_log("sleep: suspended %d s, poll advanced %d s%s", (int)slept,
                   (int)dm, slept >= DEEP_SLEEP_SECONDS ? " (not read)" : "");
    }
    t->mark_wall = wall;
    t->mark_mono = mono;
    return total;
}

/* Local midnight (as epoch) of the day ts falls into. */
static int64_t local_day_start(int64_t ts)
{
    time_t tt = (time_t)ts;
    struct tm tm;
    localtime_r(&tt, &tm);
    tm.tm_hour = 0;
    tm.tm_min = 0;
    tm.tm_sec = 0;
    tm.tm_isdst = -1;
    return (int64_t)mktime(&tm);
}

static void insert_session(tracker *t, const pb_state *s, int64_t start_time,
                           int64_t active, int pages, int pages_start_known,
                           int recovered)
{
    sqlite3_stmt *st = NULL;
    const char *sql =
        "INSERT OR IGNORE INTO sessions"
        " (book_id, start_time, end_time, active_seconds, pages_start,"
        "  pages_end, recovered, sleep_end, pages_read, profile_id)"
        " VALUES (?1,?2,?3,?4,?5,?6,?7,?8,?9,?10)";
    if (sqlite3_prepare_v2(t->stats, sql, -1, &st, NULL) != SQLITE_OK)
        return;
    sqlite3_bind_int64(st, 1, s->bookid);
    sqlite3_bind_int64(st, 2, start_time);
    sqlite3_bind_int64(st, 3, s->position_ts);
    sqlite3_bind_int64(st, 4, active);
    /* Recovered rows get no pages_start: the pages were read while nothing was
     * tracking, so the delta would not match the (capped) time. */
    int ps = recovered ? -1
                       : prev_pages_end(t, s->profileid, s->bookid, start_time);
    if (ps < 0 && pages_start_known)
        ps = s->cpage; /* session just started: current page = start page */
    if (ps >= 0)
        sqlite3_bind_int(st, 5, ps);
    else
        sqlite3_bind_null(st, 5);
    sqlite3_bind_int(st, 6, s->cpage);
    sqlite3_bind_int(st, 7, recovered);
    sqlite3_bind_int64(st, 8, meta_get(t, "sleep_total", 0));
    sqlite3_bind_int(st, 9, pages > 0 ? pages : 0);
    sqlite3_bind_int(st, 10, s->profileid);
    sqlite3_step(st);
    sqlite3_finalize(st);
}

/* Adds active seconds to one session row and moves its end. The row's own
 * end_time guards the write, because two trackers write here and sqlite
 * serializes them: one that computed its gap from a position the other has
 * already moved past adds nothing instead of adding it twice. (Clamping the
 * total to the row's span belongs in the migration rather than here: the row
 * a midnight split leaves behind ends at midnight - 1, one second short of the
 * time it legitimately holds.) */
static void update_session(tracker *t, int profile, int64_t bookid,
                           int64_t start_time, int64_t end_time,
                           int64_t add_active, int add_pages, int pages_end)
{
    sqlite3_stmt *st = NULL;
    const char *sql =
        "UPDATE sessions SET end_time=?1, active_seconds=active_seconds+?2,"
        " pages_end=?3, sleep_end=?6, pages_read=pages_read+?7"
        " WHERE profile_id=?8 AND book_id=?4 AND start_time=?5 AND end_time<?1";
    if (sqlite3_prepare_v2(t->stats, sql, -1, &st, NULL) != SQLITE_OK)
        return;
    sqlite3_bind_int64(st, 1, end_time);
    sqlite3_bind_int64(st, 2, add_active);
    sqlite3_bind_int(st, 3, pages_end);
    sqlite3_bind_int64(st, 4, bookid);
    sqlite3_bind_int64(st, 5, start_time);
    sqlite3_bind_int64(st, 6, meta_get(t, "sleep_total", 0));
    sqlite3_bind_int(st, 7, add_pages > 0 ? add_pages : 0);
    sqlite3_bind_int(st, 8, profile);
    sqlite3_step(st);
    sqlite3_finalize(st);
}

/* Places a whole session at once, splitting the row at local midnight when the
 * seconds it credits fall on both sides of one. Every day-level aggregate
 * groups by date(end_time), so a single row holding 23:30 to 00:03 puts all 33
 * of its minutes on the new day and leaves the previous one empty.
 * tracker_observe() splits the gaps it watches; this is the same rule for the
 * two paths that write a session that already ran before anything saw it — a
 * first observation (the daemon is not scheduled while a book is on screen, so
 * StatsBridge::catchUp() is regularly the first to see a session at all) and
 * tracker_recover(). The counted window is [position_ts - active, position_ts]
 * and active never exceeds RECOVERED_CAP_SECONDS, so it can cross at most one
 * midnight. Returns the start_time of the row left open — the one later
 * observations extend. */
static int64_t insert_session_split(tracker *t, const pb_state *s,
                                    int64_t start_time, int64_t active,
                                    int pages, int pages_start_known,
                                    int recovered)
{
    const int64_t midnight = local_day_start(s->position_ts);
    int64_t before = midnight - (s->position_ts - active);
    if (midnight <= start_time || before <= 0) {
        insert_session(t, s, start_time, active, pages, pages_start_known,
                       recovered);
        return start_time;
    }
    if (before > active)
        before = active;
    /* The pages go with the seconds: nothing here knows where inside the
     * window they were turned, and the credited seconds are the only measure
     * of how much of the reading fell on each side. */
    const int pages_before =
        active > 0 ? (int)((int64_t)pages * before / active) : 0;

    /* The first row ends at midnight - 1 so date(end_time) is the day it
     * belongs to; it still holds the seconds up to midnight itself, which is
     * the one second of slack the migration's clamp allows for. */
    pb_state head = *s;
    head.position_ts = midnight - 1;
    insert_session(t, &head, start_time, before, pages_before,
                   pages_start_known, recovered);
    insert_session(t, s, midnight, active - before, pages - pages_before, 0,
                   recovered);
    return midnight;
}

/* The one-shot half of the midnight fix: rows already in the database that
 * were placed as a whole and never cut. Reading from 23:30 to 00:03 had put
 * all 33 of its minutes on the new day and left the evening before it empty,
 * and no later observation goes back to correct that. The seconds are moved,
 * never invented: the row keeps what falls before midnight and a new row takes
 * the rest. Local midnight is not expressible in SQLite without repeating a
 * date-arithmetic expression three times, so the rows are picked here instead.
 *
 * The marker in `meta` keeps this off every later open — tracker_init runs on
 * every catchUp(), and this scans the whole table. A future fix to this code
 * needs a new key, since the old one is already stamped. */
static void split_legacy_midnight(tracker *t)
{
    if (sqlite3_exec(t->stats,
                     "INSERT OR IGNORE INTO meta (key,value)"
                     " VALUES ('midnight_split_1_6_3', 1)",
                     NULL, NULL, NULL) != SQLITE_OK ||
        sqlite3_changes(t->stats) == 0)
        return;

    struct {
        int64_t book, start, end, active;
        int pages_end, recovered, profile;
    } todo[64];

    /* Each pass fixes at most as many rows as the batch holds and none of them
     * matches again, so the loop terminates; the bound is a backstop. */
    for (int pass = 0; pass < 64; pass++) {
        sqlite3_stmt *st = NULL;
        const char *sql =
            "SELECT book_id, start_time, end_time, active_seconds, pages_end,"
            " recovered, profile_id FROM sessions WHERE active_seconds > 0";
        if (sqlite3_prepare_v2(t->stats, sql, -1, &st, NULL) != SQLITE_OK)
            return;
        int n = 0;
        while (n < (int)(sizeof(todo) / sizeof(todo[0])) &&
               sqlite3_step(st) == SQLITE_ROW) {
            const int64_t start = sqlite3_column_int64(st, 1);
            const int64_t end = sqlite3_column_int64(st, 2);
            const int64_t active = sqlite3_column_int64(st, 3);
            const int64_t midnight = local_day_start(end);
            /* Only a row whose credited window genuinely straddles the
             * midnight before its end: one that starts after it, or whose
             * seconds all fall after it, is already on the right day — the
             * head a live split leaves behind included. */
            if (midnight <= start || end - active >= midnight)
                continue;
            todo[n].book = sqlite3_column_int64(st, 0);
            todo[n].start = start;
            todo[n].end = end;
            todo[n].active = active;
            todo[n].pages_end = sqlite3_column_int(st, 4);
            todo[n].recovered = sqlite3_column_int(st, 5);
            todo[n].profile = sqlite3_column_int(st, 6);
            n++;
        }
        sqlite3_finalize(st);
        if (n == 0)
            return;

        for (int i = 0; i < n; i++) {
            const int64_t midnight = local_day_start(todo[i].end);
            const int64_t before = midnight - (todo[i].end - todo[i].active);

            /* The tail row first: if it cannot be written — a session already
             * starts at this midnight — the original row is left alone rather
             * than shortened, so no reading is lost. */
            sqlite3_stmt *st2 = NULL;
            const char *ins =
                "INSERT OR IGNORE INTO sessions (book_id, start_time, end_time,"
                " active_seconds, pages_start, pages_end, recovered, profile_id)"
                " VALUES (?1,?2,?3,?4,?5,?6,?7,?8)";
            if (sqlite3_prepare_v2(t->stats, ins, -1, &st2, NULL) != SQLITE_OK)
                return;
            sqlite3_bind_int64(st2, 1, todo[i].book);
            sqlite3_bind_int64(st2, 2, midnight);
            sqlite3_bind_int64(st2, 3, todo[i].end);
            sqlite3_bind_int64(st2, 4, todo[i].active - before);
            /* The pages were all turned before the cut as far as anything here
             * knows, so the tail carries none of them; a recovered row has no
             * pages_start at all. */
            if (todo[i].recovered)
                sqlite3_bind_null(st2, 5);
            else
                sqlite3_bind_int(st2, 5, todo[i].pages_end);
            sqlite3_bind_int(st2, 6, todo[i].pages_end);
            sqlite3_bind_int(st2, 7, todo[i].recovered);
            sqlite3_bind_int(st2, 8, todo[i].profile);
            sqlite3_step(st2);
            sqlite3_finalize(st2);
            if (sqlite3_changes(t->stats) == 0)
                continue;

            sqlite3_stmt *st3 = NULL;
            const char *upd =
                "UPDATE sessions SET end_time=?1, active_seconds=?2"
                " WHERE book_id=?3 AND start_time=?4 AND profile_id=?5";
            if (sqlite3_prepare_v2(t->stats, upd, -1, &st3, NULL) != SQLITE_OK)
                return;
            sqlite3_bind_int64(st3, 1, midnight - 1);
            sqlite3_bind_int64(st3, 2, before);
            sqlite3_bind_int64(st3, 3, todo[i].book);
            sqlite3_bind_int64(st3, 4, todo[i].start);
            sqlite3_bind_int(st3, 5, todo[i].profile);
            sqlite3_step(st3);
            sqlite3_finalize(st3);
        }
    }
}

/* Rows written before pages_read existed carry their pages only as the two
 * positions, so the column starts as what the aggregates used to compute from
 * them. That keeps the jump distances those rows may hold — nothing here can
 * tell a jump from reading after the fact — but a pace that is no worse than
 * yesterday's beats one wiped to zero until new sessions accumulate. Guarded
 * by a marker rather than by `pages_read = 0`, which a legitimately uncredited
 * new row also matches: without it every window that was all jump would be
 * handed its jump back on the next open. */
static void backfill_pages_read(tracker *t)
{
    if (sqlite3_exec(t->stats,
                     "INSERT OR IGNORE INTO meta (key,value)"
                     " VALUES ('pages_read_1_6_5', 1)",
                     NULL, NULL, NULL) != SQLITE_OK ||
        sqlite3_changes(t->stats) == 0)
        return;
    sqlite3_exec(t->stats,
                 "UPDATE sessions SET pages_read = pages_end - pages_start"
                 " WHERE recovered = 0 AND pages_start IS NOT NULL"
                 " AND pages_end > pages_start",
                 NULL, NULL, NULL);
}

/* Is there a row for this very open already? Its first row always starts at
 * the opentime, whatever a midnight has cut off it since. */
static int session_known(tracker *t, const pb_state *s)
{
    sqlite3_stmt *st = NULL;
    int known = 0;
    if (sqlite3_prepare_v2(t->stats,
                           "SELECT 1 FROM sessions WHERE profile_id=?1"
                           " AND book_id=?2 AND start_time=?3",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int(st, 1, s->profileid);
        sqlite3_bind_int64(st, 2, s->bookid);
        sqlite3_bind_int64(st, 3, s->opentime);
        known = sqlite3_step(st) == SQLITE_ROW;
    }
    sqlite3_finalize(st);
    return known;
}

int tracker_recover(tracker *t)
{
    sqlite3 *db = open_explorer(t->explorer_path);
    if (!db)
        return -1;
    sqlite3_stmt *st = NULL;
    if (prepare_supported(db, RECOVER_SQL, &st) != 0) {
        sqlite3_close(db);
        return -1;
    }
    /* The session that is open right now is the one about to be measured, and
     * it must not be stamped as a reconstruction on the way past. This runs at
     * daemon start, and the shim starts the daemon seconds after a book is
     * opened: whether a page had been turned by then decided whether the whole
     * evening ended up marked `recovered` and dropped from every average. */
    pb_state cur;
    const int have_cur = tracker_read_state(t->explorer_path, &cur) == 0;

    int n = 0;
    while (sqlite3_step(st) == SQLITE_ROW) {
        pb_state s;
        fill_state(st, &s);
        if (have_cur && s.bookid == cur.bookid && s.opentime == cur.opentime)
            continue;
        int64_t span = s.position_ts - s.opentime;
        if (span <= 0)
            continue; /* reopened where it was left: nothing to reconstruct */
        if (span > RECOVERED_CAP_SECONDS)
            span = RECOVERED_CAP_SECONDS;
        /* No pages either: a recovered row has no pages_start, and the pages
         * it would claim were turned while nothing was measuring.
         *
         * Asked before inserting rather than left to INSERT OR IGNORE: a
         * session measured as one row has none starting at midnight, and the
         * second half of the split would be added on top of it. */
        if (!session_known(t, &s))
            insert_session_split(t, &s, s.opentime, span, 0, 0, 1);
        upsert_book(t, &s);
        n++;
    }
    sqlite3_finalize(st);
    sqlite3_close(db);
    return n;
}

/* Adds a measured window to a row that is already there, and splits it at
 * local midnight on the way in. All day-level stats group by date(end_time), so
 * a single row holding 23:30 to 00:03 puts all 33 of its minutes on the new day
 * and leaves the previous one empty; insert_session_split() is the same rule
 * for a session written whole. The counted window is [end_ts - active, end_ts].
 *
 * `row_end` is what the row says its end is, which decides whether a midnight
 * lies inside the window at all. Returns the start_time of the row the session
 * continues in: the one passed in, or the row opened at midnight.
 *
 * A window worth no seconds still opens the new day's row, because the session
 * itself continues there. */
static int64_t credit_window(tracker *t, const pb_state *s, int64_t row_start,
                             int64_t row_end, int64_t end_ts, int64_t active,
                             int pages)
{
    const int64_t midnight = local_day_start(end_ts);
    if (row_end < midnight) {
        int64_t before = midnight - (end_ts - active);
        if (before < 0)
            before = 0;
        if (before > active)
            before = active;
        const int pages_before =
            active > 0 ? (int)((int64_t)pages * before / active) : 0;
        /* The seconds before midnight belong to the evening just gone, which is
         * not always the day the row ends on: a book can stay open for days.
         * Moving that older row's end would take the reading it already holds
         * along to the later day, so the evening gets a row of its own. */
        const int64_t evening = local_day_start(midnight - 1);
        if (before > 0 && row_end < evening) {
            pb_state day = *s;
            day.position_ts = evening;
            insert_session(t, &day, evening, 0, 0, 0, 0);
            row_start = evening;
        }
        if (before > 0)
            update_session(t, s->profileid, s->bookid, row_start, midnight - 1,
                           before, pages_before, s->cpage);
        /* The new row is opened empty and ending at midnight: the update below
         * is what credits it, and it only credits a row whose end it actually
         * moves forward. */
        pb_state split = *s;
        split.position_ts = midnight;
        insert_session(t, &split, midnight, 0, 0, 0, 0);
        row_start = midnight;
        active -= before;
        pages -= pages_before;
    }
    update_session(t, s->profileid, s->bookid, row_start, end_ts, active, pages,
                   s->cpage);
    return row_start;
}

/* The one rule the tracker measures by: a span of wall clock is worth reading
 * only as far as the pages turned across it make plausible. A flat cap cannot
 * tell twenty unwatched minutes of reading from a single page turned after an
 * hour away, and paid the same ten minutes for both — which is how a 19-minute
 * evening reached the screen as one minute. `pages` below zero means there is
 * no page evidence at all, and then the flat cap is all that is left.
 * RECOVERED_CAP_SECONDS is the backstop: no single unobserved stretch, however
 * many pages it claims, is worth more than an hour and a half. */
static int64_t credited(int64_t span, int pages)
{
    if (span <= 0)
        return 0;
    int64_t bound = pages < 0
                        ? IDLE_CAP_SECONDS
                        : (int64_t)(pages > 0 ? pages : 1) * SECONDS_PER_PAGE_CAP;
    if (bound > RECOVERED_CAP_SECONDS)
        bound = RECOVERED_CAP_SECONDS;
    return span < bound ? span : bound;
}

/* The same rule read the other way round: a forward move of the position is
 * reading only as far as the span it happened in can account for. Books that
 * keep their footnotes at the back are read by tapping a link and tapping
 * back, and the firmware saves a position hundreds of pages from the last one
 * — which under credited() vouches for the entire window and, worse, is added
 * to the pace as pages that were never read. A jump forward is treated like
 * the jump backwards already was: it buys nothing, and what is read from
 * wherever the reader lands is credited by the observations that follow.
 * The floor keeps the rate rule off the small deltas short windows carry:
 * two firmware saves can be seconds apart, and three pages turned between
 * them would otherwise fail it. */
static int page_jump(int64_t span, int pages)
{
    return pages >= JUMP_MIN_PAGES &&
           (int64_t)pages * SECONDS_PER_PAGE_MIN > span;
}

/* Picks up the row an earlier observation left open for this (book, open),
 * so a tracker that has just been created continues the session instead of
 * starting one. Every caller builds a fresh tracker sooner or later — the
 * daemon after a restart, and StatsBridge::catchUp() on every single refresh —
 * and without this the stretch since the last observation is not capped but
 * dropped: 18 minutes and 30 turned pages used to land as nothing at all.
 * 0 = adopted, and the caller may go straight to the gap logic. */
static int resume_session(tracker *t, const pb_state *s)
{
    sqlite3_stmt *st = NULL;
    const char *sql =
        "SELECT start_time, end_time, pages_end, sleep_end FROM sessions"
        " WHERE profile_id=?3 AND book_id=?1 AND recovered=0 AND start_time>=?2"
        " ORDER BY start_time DESC LIMIT 1";
    if (sqlite3_prepare_v2(t->stats, sql, -1, &st, NULL) != SQLITE_OK)
        return -1;
    sqlite3_bind_int64(st, 1, s->bookid);
    sqlite3_bind_int64(st, 2, s->opentime);
    sqlite3_bind_int(st, 3, s->profileid);

    int found = -1;
    if (sqlite3_step(st) == SQLITE_ROW) {
        t->cur_book = s->bookid;
        t->cur_open = s->opentime;
        t->cur_profile = s->profileid;
        t->cur_row_start = sqlite3_column_int64(st, 0);
        t->cur_pos_ts = sqlite3_column_int64(st, 1);
        t->cur_pages = sqlite3_column_type(st, 2) == SQLITE_NULL
                           ? s->cpage
                           : sqlite3_column_int(st, 2);
        t->cur_sleep = sqlite3_column_int64(st, 3);
        found = 0;
    }
    sqlite3_finalize(st);
    return found;
}

/* A position stamped before the open belongs to the session that was still
 * running when it was written. The reader is switched off inside a book: the
 * firmware saves the position on the way down, and on the way up it stamps a
 * fresh opentime while leaving that position where it is. The clamp in
 * tracker_observe() then hides the stretch from the gap logic, and the whole of
 * it is dropped — measured on a real device as 15 minutes and 10 turned pages
 * arriving as a day with no reading at all, because the new session's own
 * window is zero seconds wide and the ten pages inside it read as a jump.
 *
 * So credit it here, to the row that was open at the time, under the same rule
 * as any other window: bounded by the pages turned across it, refused outright
 * if those pages look like navigation. update_session() only ever moves a row's
 * end forward, so a stretch another tracker has already paid for adds nothing.
 */
static void close_previous_session(tracker *t, const pb_state *s)
{
    sqlite3_stmt *st = NULL;
    /* Nothing is owed up to a position an estimate already ends at: at daemon
     * start tracker_recover() pays for a session nobody watched, up to that same
     * position_ts, and crediting it here again counted the evening twice. */
    const char *sql =
        "SELECT start_time, end_time, pages_end FROM sessions"
        " WHERE profile_id=?3 AND book_id=?1 AND recovered=0 AND start_time<?2"
        " AND NOT EXISTS (SELECT 1 FROM sessions r WHERE r.profile_id=?3"
        "  AND r.book_id=?1 AND r.recovered=1 AND r.end_time>=?4)"
        " ORDER BY start_time DESC LIMIT 1";
    if (sqlite3_prepare_v2(t->stats, sql, -1, &st, NULL) != SQLITE_OK)
        return;
    sqlite3_bind_int64(st, 1, s->bookid);
    sqlite3_bind_int64(st, 2, s->opentime);
    sqlite3_bind_int(st, 3, s->profileid);
    sqlite3_bind_int64(st, 4, s->position_ts);

    int64_t row_start = 0, row_end = 0;
    int pages_end = -1;
    int found = 0;
    if (sqlite3_step(st) == SQLITE_ROW) {
        row_start = sqlite3_column_int64(st, 0);
        row_end = sqlite3_column_int64(st, 1);
        if (sqlite3_column_type(st, 2) != SQLITE_NULL)
            pages_end = sqlite3_column_int(st, 2);
        found = 1;
    }
    sqlite3_finalize(st);
    if (!found || row_end >= s->position_ts)
        return; /* nothing to close, or someone has already closed it */

    const int64_t span = s->position_ts - row_end;
    /* -1 is "no page evidence", which credited() answers with the flat cap.
     * A real move backwards is a different thing and buys nothing at all, the
     * way it does in the gap path: the reader went to a bookmark, and what is
     * read from there is credited by the observations that follow. */
    const int has_pages = pages_end >= 0;
    const int delta = has_pages ? s->cpage - pages_end : -1;
    int64_t active = has_pages && delta < 0 ? 0 : credited(span, delta);
    /* Silently: the state that brought us here lasts until the firmware saves
     * a position again, and StatsBridge::catchUp() builds a fresh tracker on
     * every refresh, so a line here would repeat for as long as it holds. What
     * is worth a log line is the credit, which happens once. */
    if (page_jump(span, delta))
        active = 0;
    if (active <= 0)
        return;
    const int pages = delta > 0 ? delta : 0;
    credit_window(t, s, row_start, row_end, s->position_ts, active, pages);
    pb_log("close: %d s and %d pages credited to the session before the reopen",
           (int)active, pages);
}

static int observe_book(tracker *t, const pb_state *s, int64_t sleep_total)
{
    /* position_ts can predate opentime: the firmware stamps the open
     * immediately but only moves the position on a page turn, so a book
     * reopened where it was left carries the timestamp of the *previous*
     * session. Two things then go wrong unless the open is treated as the
     * start of the clock:
     *
     *   - the row would end before it began (start = opentime, end = an older
     *     position_ts), which is how 16 zero-length rows with end_time <
     *     start_time got into a real database;
     *   - the first page turn would be measured from that stale timestamp, so
     *     a gap of hours would land, capped, as a flat ten minutes of reading.
     *     Two of those in one afternoon added 20 minutes to a day with 15
     *     minutes of actual reading. */
    pb_state open = *s;
    if (open.position_ts < open.opentime) {
        /* Before the clamp takes the evidence away: that older position is the
         * previous session's last save, and the reading up to it is still
         * unpaid.
         *
         * Only when this tracker has not seen the session yet. A reopened book
         * keeps its stale position_ts until the firmware saves again, which is
         * up to 75 minutes of polls, and asking the database on every one of
         * them buys nothing: the transition is what carries the unpaid
         * stretch. */
        if (t->cur_open != s->opentime || t->cur_profile != s->profileid)
            close_previous_session(t, s);
        open.position_ts = open.opentime;
    }

    /* What has already been paid for is what the row says, not what this
     * process remembers — and it is re-read on every observation, not only
     * when the session changes. Two trackers watch the same book: the daemon's,
     * which lives across polls, and the fresh one StatsBridge::catchUp() builds
     * on every refresh; a second daemon can be spawned besides. One that
     * measures from its own last-seen position bills a stretch another has
     * already billed, and on a real device three sessions in one evening came
     * out at exactly twice the wall clock they spanned. */
    if (resume_session(t, &open) != 0) {
        /* Nothing has written this session yet, so it is genuinely new. The
         * span from the open to the last page turn is reading nobody watched,
         * and the pages since this book's previous session say how much of it
         * to believe. */
        int64_t prev_end = 0;
        const int prev =
            prev_pages_end_at(t, open.profileid, open.bookid, open.opentime,
                              &prev_end);
        /* A cpage no position_ts vouches for is not a position. Measured on a
         * PB629: a book left at page 177 read back as page 4 on the reopen
         * while position_ts still belonged to the previous session — most
         * likely the reflowable EPUB being repaginated, which moves cpage
         * without the firmware saving anything. The window here is zero
         * seconds wide and credits nothing either way; the damage is that the
         * 4 becomes the baseline the *next* window is measured from, and the
         * real save at page 211 seventeen minutes later then looked like a
         * 207-page jump. The whole evening, both sides of midnight, was
         * dropped. The test is the timestamp and not the value: a page the
         * reader genuinely turned back to before closing the book came with a
         * save, so its position_ts stands past the last row's end and the
         * reading that follows is measured from there as before. Both halves
         * are needed: nothing saved since the open, and nothing saved since
         * the row before it. */
        if (prev >= 0 && s->position_ts <= prev_end &&
            s->position_ts <= s->opentime) {
            if (open.cpage != prev)
                pb_log("open: page %d carries no save, baseline stays %d",
                       open.cpage, prev);
            open.cpage = prev;
        }
        const int delta = prev < 0 ? -1 : open.cpage - prev;
        const int64_t span = open.position_ts - open.opentime;
        int64_t active = credited(span, delta);
        if (page_jump(span, delta)) {
            pb_log("jump: %d pages in %d s, not read", delta, (int)span);
            active = 0;
        }
        /* Pages are credited only where seconds are. A window that bought no
         * time — a stale position_ts, or one the device slept through — bought
         * no reading either, and pages without minutes beside them are exactly
         * what makes a pace lie. */
        const int pages = active > 0 && delta > 0 ? delta : 0;
        t->cur_row_start =
            insert_session_split(t, &open, open.opentime, active, pages, 1, 0);
        upsert_book(t, &open);
        t->cur_book = open.bookid;
        t->cur_open = open.opentime;
        t->cur_profile = open.profileid;
        t->cur_pos_ts = open.position_ts;
        t->cur_pages = open.cpage;
        t->cur_sleep = sleep_total;
        return 1;
    }

    if (s->position_ts > t->cur_pos_ts) {
        /* The window between two position saves is wall clock, and on this
         * device wall clock includes the hours the reader lay closed: the
         * firmware writes position_ts when it saves state, not on a page turn,
         * so one window routinely holds twenty minutes of reading and an hour
         * of sleep. Bill only what the device was awake for. A real evening:
         * 18:39 to 19:54, thirteen pages — 65 minutes of it were credited
         * because thirteen pages buy that much, and the cover had been shut
         * for most of them. */
        int64_t span = s->position_ts - t->cur_pos_ts;
        int64_t asleep = sleep_total - t->cur_sleep;
        /* Only the sleep that fits inside the window may be deducted from it.
         * The firmware saves the position as the reader loses the screen, so
         * the poll that sees a new position_ts is regularly the first one after
         * the cover was shut — and the sleep it just recorded lies *after* the
         * window, not in it. Without this, fifty real minutes ending at a save
         * would be wiped by the ninety minutes of standby that followed. The
         * bound is deliberately the pessimistic one: what could not possibly
         * have been inside is removed, and the rest is allowed to count as
         * sleep, so this never invents reading time. */
        const int64_t after = (int64_t)time(NULL) - s->position_ts;
        if (asleep > 0 && after > 0)
            asleep -= after < asleep ? after : asleep;
        if (asleep > 0) {
            span -= asleep;
            if (span < 0)
                span = 0;
            pb_log("credit: window %d s, asleep %d s, %d pages",
                   (int)(s->position_ts - t->cur_pos_ts), (int)asleep,
                   s->cpage - t->cur_pages);
        }

        /* A page backwards is a jump — to a bookmark, or back to re-read — and
         * buys nothing on its own; the pages read forward from there are
         * credited by the observations that follow. A move far enough forward
         * is the same jump in the other direction, and costs the window the
         * same way. */
        const int delta = s->cpage - t->cur_pages;
        const int delta_fwd = delta > 0 ? delta : 0;
        int64_t gap = delta < 0 ? 0 : credited(span, delta);
        if (page_jump(span, delta)) {
            pb_log("jump: %d pages in %d s awake, not read", delta, (int)span);
            gap = 0;
        }
        /* Pages follow the seconds: a window worth no time is worth no pages
         * either, or a stretch the device slept through would add pages to the
         * pace with no minutes to divide them by. */
        int pages = gap > 0 ? delta_fwd : 0;

        t->cur_row_start = credit_window(t, s, t->cur_row_start, t->cur_pos_ts,
                                         s->position_ts, gap, pages);
        upsert_book(t, s);
        t->cur_pos_ts = s->position_ts;
        t->cur_pages = s->cpage;
        t->cur_sleep = sleep_total;
        return 2;
    }
    return 0;
}

/* Looks once more at the session measured before this one. The firmware saves
 * a book's position as it is closed, and tracker_read_state() only ever sees
 * the newest open: when another book — or another user's — is opened before the
 * next look, that last save, up to 75 minutes of reading, went unread for good.
 *
 * Deliberately across all profiles, like tracker_read_state(): whoever read
 * last is who is owed. A row that ends after the new open is not the session
 * before it (its clock was wrong), so it does not count as the last one. */
static void settle_previous(tracker *t, const pb_state *s, int64_t sleep_total)
{
    sqlite3_stmt *st = NULL;
    int64_t bookid = -1;
    int profile = -1;
    if (sqlite3_prepare_v2(t->stats,
                           "SELECT book_id, profile_id FROM sessions"
                           " WHERE recovered=0 AND end_time<=?1"
                           " ORDER BY end_time DESC LIMIT 1",
                           -1, &st, NULL) != SQLITE_OK)
        return;
    sqlite3_bind_int64(st, 1, s->opentime);
    if (sqlite3_step(st) == SQLITE_ROW) {
        bookid = sqlite3_column_int64(st, 0);
        profile = sqlite3_column_int(st, 1);
    }
    sqlite3_finalize(st);
    /* The same book reopened is close_previous_session()'s case. */
    if (bookid <= 0 || (bookid == s->bookid && profile == s->profileid))
        return;

    pb_state prev;
    if (read_state(t->explorer_path, profile, bookid, &prev) == 0)
        observe_book(t, &prev, sleep_total);
}

int tracker_observe(tracker *t, const pb_state *s)
{
    /* Before the early return: the marks have to stay one poll apart, and a
     * tick with no book open is still a poll. */
    const int64_t sleep_total = note_sleep(t);

    if (!s || s->bookid <= 0)
        return 0;

    /* Only on a session no tracker has written yet: that is the switch, and it
     * happens once, so an ordinary poll asks nothing extra. */
    const int same = t->cur_book == s->bookid && t->cur_open == s->opentime &&
                     t->cur_profile == s->profileid;
    if (!same && !session_known(t, s))
        settle_previous(t, s, sleep_total);
    return observe_book(t, s, sleep_total);
}
