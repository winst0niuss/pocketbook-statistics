/* Host test: session derivation from explorer-3-like snapshots. */
#include "../src/tracker.h"
#include "../src/daemon.h"
#include "../src/log.h"
#include "../src/profile.h"
#include "../src/stats_db.h"
#include "../src/version.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define EXP_DB "/tmp/bs_test_explorer.db"
#define ST_DB "/tmp/bs_test_stats.db"

static void ex(sqlite3 *db, const char *sql)
{
    char *err = NULL;
    if (sqlite3_exec(db, sql, NULL, NULL, &err) != SQLITE_OK) {
        fprintf(stderr, "FAIL sql: %s\n%s\n", err ? err : "?", sql);
        exit(1);
    }
}

static sqlite3 *make_explorer(void)
{
    unlink(EXP_DB);
    sqlite3 *db;
    assert(sqlite3_open(EXP_DB, &db) == SQLITE_OK);
    ex(db, "CREATE TABLE books_impl (id INTEGER PRIMARY KEY, title TEXT, author TEXT);"
           "CREATE TABLE files (book_id INTEGER, storageid INTEGER, fast_hash BLOB);"
           "CREATE TABLE books_fast_hashes (fast_hash BLOB PRIMARY KEY, book_id INTEGER);"
           "CREATE TABLE books_settings (bookid INTEGER, profileid INTEGER,"
           " position TEXT, position_ts INTEGER, cpage INTEGER, npage INTEGER,"
           " opentime INTEGER, completed INTEGER);");
    ex(db, "INSERT INTO books_impl VALUES (7,'Testbuch','Autorin');"
           "INSERT INTO files VALUES (7,1,x'aabb');"
           "INSERT INTO books_fast_hashes VALUES (x'aabb',7);"
           "INSERT INTO books_settings VALUES (7,1,'p',1000,10,300,1000,0);");
    /* A second book, parked out of every query (`opentime > 0` selects state)
     * until a test needs something other than book 7 to be the open one. */
    ex(db, "INSERT INTO books_impl VALUES (8,'Zweitbuch','Autorin');"
           "INSERT INTO books_settings VALUES (8,1,'p',0,0,100,0,0);");
    return db;
}

/* Makes book 8 the most recently opened one, which is how a real device leaves
 * an older session behind: books_settings keeps only the latest open per book,
 * so only the newest of them can still be running. 0 parks it again. */
static void set_other_open(sqlite3 *db, long open)
{
    char sql[256];
    snprintf(sql, sizeof(sql),
             "UPDATE books_settings SET opentime=%ld, position_ts=%ld, cpage=1"
             " WHERE bookid=8", open, open ? open + 1 : 0);
    ex(db, sql);
}

static void set_state(sqlite3 *db, long open, long pos, int cpage)
{
    char sql[256];
    snprintf(sql, sizeof(sql),
             "UPDATE books_settings SET opentime=%ld, position_ts=%ld, cpage=%d"
             " WHERE bookid=7", open, pos, cpage);
    ex(db, sql);
}

/* Moves the "measured from here on" marker the stats filter by. */
static void set_since(sqlite3 *db, const char *value_sql)
{
    char sql[256];
    snprintf(sql, sizeof(sql),
             "INSERT INTO meta (key,value) VALUES ('tracking_since', %s)"
             " ON CONFLICT(key) DO UPDATE SET value = %s", value_sql, value_sql);
    ex(db, sql);
}

/* Every scenario below that says "today" asks the C library for it, while the
 * aggregates ask SQLite ('now', 'localtime'). The two agree except across the
 * instant the day changes, and a run that starts a moment before midnight
 * finishes in a day the sessions were not written into: the streak then counts
 * from yesterday and comes out one short. The window is a fraction of a second
 * wide and the suite takes about a tenth of one, so simply stand back from it.
 *
 * Waiting is the honest fix here. Freezing the clock would leave the day-level
 * SQL — the part that actually decides what a day is — untested against a real
 * one. */
static void avoid_midnight(void)
{
    for (;;) {
        const time_t now = time(NULL);
        struct tm lt;
        localtime_r(&now, &lt);
        const int left = (23 - lt.tm_hour) * 3600 + (59 - lt.tm_min) * 60
                         + (60 - lt.tm_sec);
        if (left > 5)
            return;
        sleep((unsigned)left + 1);
    }
}

/* Today at noon: scenarios that need real timestamps must not straddle a local
 * midnight, and a session opened in 1970 would be split at every one since. */
static long today_noon(void)
{
    time_t now = time(NULL);
    struct tm lt;
    localtime_r(&now, &lt);
    lt.tm_hour = 12;
    lt.tm_min = 0;
    lt.tm_sec = 0;
    return (long)mktime(&lt);
}

/* Local midnight of the day the test runs in, so a scenario that has to
 * straddle one does not depend on the machine's time zone. */
static long today_midnight(void)
{
    time_t now = time(NULL);
    struct tm lt;
    localtime_r(&now, &lt);
    lt.tm_hour = 0;
    lt.tm_min = 0;
    lt.tm_sec = 0;
    lt.tm_isdst = -1;
    return (long)mktime(&lt);
}

/* Runs this program again as `mode`, see child_main(). A plain fork() is not
 * enough on macOS: the system SQLite logs through os_log, which crashes in a
 * child that never called exec, about once in six runs of this suite. */
static const char *self_path;

static pid_t start_child(const char *mode, const char *arg)
{
    fflush(NULL);
    const pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        execl(self_path, self_path, mode, arg, (char *)NULL);
        _exit(127);
    }
    return pid;
}

static int child_main(const char *mode, const char *arg)
{
    if (strcmp(mode, "--daemon") == 0)
        return run_daemon();
    tracker t;
    if (tracker_init(&t, arg, "") != 0)
        return 1;
    tracker_close(&t);
    return 0;
}

/* For a query that may have nothing to answer yet. */
static long q1_or(sqlite3 *db, const char *sql, long missing)
{
    sqlite3_stmt *st = NULL;
    long v = missing;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK &&
        sqlite3_step(st) == SQLITE_ROW)
        v = (long)sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    return v;
}

static long q1(sqlite3 *db, const char *sql)
{
    sqlite3_stmt *st;
    long v = -999;
    assert(sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK);
    if (sqlite3_step(st) == SQLITE_ROW)
        v = (long)sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    return v;
}

/* Switched off inside a book. The firmware saves the position on the way down
 * and stamps a fresh opentime on the way up, so the save is older than the open
 * that follows it. Taken from a real device, where 14 minutes and 10 turned
 * pages arrived as a day with no reading at all: the new session's own window
 * is zero seconds wide, and ten pages inside it read as a jump. */
/* A page the firmware has not stamped is not a position. A reflowable EPUB is
 * repaginated when it is opened, and while that runs books_settings reports a
 * page from near the front with the *previous* session's position_ts beside
 * it. Measured on a PB629 (07.09.2026): a book left at page 177 read back as
 * page 4 on the reopen, and the real save seventeen minutes later at page 211
 * then looked like a 207-page jump — the evening was dropped on both sides of
 * midnight and the app showed 0 minutes read. */
static void test_reopen_while_repaginating(sqlite3 *exp)
{
    const char *db_path = "/tmp/bs_test_repaginate.db";
    unlink(db_path);
    tracker t;
    assert(tracker_init(&t, db_path, EXP_DB) == 0);
    set_since(t.stats, "0");

    const long t0 = today_noon();
    char sql[256];
    pb_state s;

    /* An evening's session, last saved at page 177. */
    set_state(exp, t0, t0 + 30, 177);
    assert(tracker_read_state(EXP_DB, &s) == 0);
    assert(tracker_observe(&t, &s) == 1);

    /* The book is reopened. position_ts still belongs to the session before,
     * and cpage is whatever the pagination has reached so far. */
    set_state(exp, t0 + 1600, t0 + 30, 4);
    assert(tracker_read_state(EXP_DB, &s) == 0);
    assert(tracker_observe(&t, &s) == 1);
    snprintf(sql, sizeof(sql),
             "SELECT pages_end FROM sessions WHERE start_time=%ld", t0 + 1600);
    assert(q1(t.stats, sql) == 177);

    /* Seventeen minutes of reading, then the firmware saves at page 211: 34
     * pages across 1004 s is a pace, not a jump, and the whole window counts.
     * The tracker is rebuilt first, because on the device it is catchUp() that
     * sees this — a fresh tracker resuming the row. */
    tracker_close(&t);
    assert(tracker_init(&t, db_path, EXP_DB) == 0);
    set_state(exp, t0 + 1600, t0 + 2604, 211);
    assert(tracker_read_state(EXP_DB, &s) == 0);
    assert(tracker_observe(&t, &s) == 2);
    snprintf(sql, sizeof(sql),
             "SELECT active_seconds FROM sessions WHERE start_time=%ld",
             t0 + 1600);
    assert(q1(t.stats, sql) == 1004);
    snprintf(sql, sizeof(sql),
             "SELECT pages_read FROM sessions WHERE start_time=%ld", t0 + 1600);
    assert(q1(t.stats, sql) == 34);

    /* The mirror case: a page turned back to *with* a save behind it is a real
     * position, and the reading that follows is measured from there. */
    tracker_close(&t);
    unlink(db_path);
    assert(tracker_init(&t, db_path, EXP_DB) == 0);
    set_since(t.stats, "0");
    set_state(exp, t0, t0 + 30, 177);
    assert(tracker_read_state(EXP_DB, &s) == 0);
    assert(tracker_observe(&t, &s) == 1);
    set_state(exp, t0 + 1600, t0 + 900, 100); /* saved at 100 before the reopen */
    assert(tracker_read_state(EXP_DB, &s) == 0);
    assert(tracker_observe(&t, &s) == 1);
    snprintf(sql, sizeof(sql),
             "SELECT pages_end FROM sessions WHERE start_time=%ld", t0 + 1600);
    assert(q1(t.stats, sql) == 100);
    set_state(exp, t0 + 1600, t0 + 2200, 110);
    assert(tracker_read_state(EXP_DB, &s) == 0);
    assert(tracker_observe(&t, &s) == 2);
    snprintf(sql, sizeof(sql),
             "SELECT pages_read FROM sessions WHERE start_time=%ld", t0 + 1600);
    assert(q1(t.stats, sql) == 10);

    tracker_close(&t);
    unlink(db_path);
}

static void test_reopen_after_poweroff(sqlite3 *exp)
{
    const char *db_path = "/tmp/bs_test_reopen.db";
    unlink(db_path);
    tracker t;
    assert(tracker_init(&t, db_path, EXP_DB) == 0);
    set_since(t.stats, "0");

    const long t0 = today_noon();
    char sql[256];

    /* The book is opened and the firmware saves the position in the same
     * second: a session with nothing in it yet. */
    set_state(exp, t0, t0, 123);
    pb_state s;
    assert(tracker_read_state(EXP_DB, &s) == 0);
    assert(tracker_observe(&t, &s) == 1);
    assert(q1(t.stats, "SELECT COUNT(*) FROM sessions") == 1);

    /* 14 minutes of reading, ten pages, and the one save that recorded it
     * lands while nothing is polling — the reader is on its way off. Then it
     * comes back up: a fresh daemon, and an opentime stamped after that save. */
    tracker_close(&t);
    assert(tracker_init(&t, db_path, EXP_DB) == 0);
    set_state(exp, t0 + 890, t0 + 838, 133);
    assert(tracker_read_state(EXP_DB, &s) == 0);
    assert(tracker_observe(&t, &s) == 1);

    /* The stretch belongs to the row that was open when it was read. */
    snprintf(sql, sizeof(sql),
             "SELECT active_seconds FROM sessions WHERE start_time=%ld", t0);
    assert(q1(t.stats, sql) == 838);
    snprintf(sql, sizeof(sql),
             "SELECT pages_read FROM sessions WHERE start_time=%ld", t0);
    assert(q1(t.stats, sql) == 10);
    /* The reopen is still a session of its own, and it starts empty. */
    assert(q1(t.stats, "SELECT COUNT(*) FROM sessions") == 2);
    snprintf(sql, sizeof(sql),
             "SELECT active_seconds FROM sessions WHERE start_time=%ld",
             t0 + 890);
    assert(q1(t.stats, sql) == 0);

    /* Seen twice is paid once: update_session only moves a row's end forward,
     * and the app's catchUp() observes the same state seconds later. */
    assert(tracker_read_state(EXP_DB, &s) == 0);
    tracker_observe(&t, &s);
    snprintf(sql, sizeof(sql),
             "SELECT active_seconds FROM sessions WHERE start_time=%ld", t0);
    assert(q1(t.stats, sql) == 838);
    assert(q1(t.stats, "SELECT COUNT(*) FROM sessions") == 2);

    /* A move backwards before the reopen buys nothing either: the reader went
     * to a bookmark, and what is read from there is credited by the
     * observations that follow. */
    tracker_close(&t);
    unlink(db_path);
    assert(tracker_init(&t, db_path, EXP_DB) == 0);
    set_since(t.stats, "0");
    set_state(exp, t0, t0, 123);
    assert(tracker_read_state(EXP_DB, &s) == 0);
    assert(tracker_observe(&t, &s) == 1);
    tracker_close(&t);
    assert(tracker_init(&t, db_path, EXP_DB) == 0);
    set_state(exp, t0 + 890, t0 + 838, 40);
    assert(tracker_read_state(EXP_DB, &s) == 0);
    assert(tracker_observe(&t, &s) == 1);
    snprintf(sql, sizeof(sql),
             "SELECT active_seconds FROM sessions WHERE start_time=%ld", t0);
    assert(q1(t.stats, sql) == 0);

    /* A jump before the reopen is still navigation: 300 pages in a minute is
     * a link to the notes at the back, not a minute of reading. */
    tracker_close(&t);
    unlink(db_path);
    assert(tracker_init(&t, db_path, EXP_DB) == 0);
    set_since(t.stats, "0");
    set_state(exp, t0, t0, 123);
    assert(tracker_read_state(EXP_DB, &s) == 0);
    assert(tracker_observe(&t, &s) == 1);
    tracker_close(&t);
    assert(tracker_init(&t, db_path, EXP_DB) == 0);
    set_state(exp, t0 + 120, t0 + 60, 423);
    assert(tracker_read_state(EXP_DB, &s) == 0);
    assert(tracker_observe(&t, &s) == 1);
    snprintf(sql, sizeof(sql),
             "SELECT active_seconds FROM sessions WHERE start_time=%ld", t0);
    assert(q1(t.stats, sql) == 0);

    tracker_close(&t);
    unlink(db_path);
}

/* The same power-off, across a local midnight. The stretch belongs to two days
 * and has to be written as two rows: every day-level figure groups by
 * date(end_time), so one row holding both would move the whole evening onto
 * the new day. */
static void test_reopen_across_midnight(sqlite3 *exp)
{
    const char *db_path = "/tmp/bs_test_reopen_mid.db";
    unlink(db_path);
    tracker t;
    assert(tracker_init(&t, db_path, EXP_DB) == 0);
    set_since(t.stats, "0");

    const long midnight = today_midnight();
    const long opened = midnight - 1200; /* 23:40, and reading from there */
    char sql[256];
    pb_state s;

    set_state(exp, opened, opened, 100);
    assert(tracker_read_state(EXP_DB, &s) == 0);
    assert(tracker_observe(&t, &s) == 1);

    /* Switched off at 00:10 and back on at 00:15: the save predates the open,
     * 20 pages across half an hour that straddles the day boundary. */
    tracker_close(&t);
    assert(tracker_init(&t, db_path, EXP_DB) == 0);
    set_state(exp, midnight + 900, midnight + 600, 120);
    assert(tracker_read_state(EXP_DB, &s) == 0);
    assert(tracker_observe(&t, &s) == 1);

    /* 1800 seconds, split where the day is: 1200 before, 600 after. */
    snprintf(sql, sizeof(sql),
             "SELECT active_seconds FROM sessions WHERE start_time=%ld", opened);
    assert(q1(t.stats, sql) == 1200);
    snprintf(sql, sizeof(sql),
             "SELECT active_seconds FROM sessions WHERE start_time=%ld", midnight);
    assert(q1(t.stats, sql) == 600);
    /* Neither row carries seconds across the boundary. */
    snprintf(sql, sizeof(sql),
             "SELECT COUNT(*) FROM sessions WHERE date(end_time,'unixepoch','localtime')"
             " <> date(end_time - active_seconds + 1,'unixepoch','localtime')");
    assert(q1(t.stats, sql) == 0);
    /* And the pages went with the seconds, in the same proportion: two thirds
     * of the window fell before midnight, so two thirds of the pages did.
     * Checking only the sum would let a split that gives one side everything
     * pass, and then a day's pace would be built on pages nobody read in it. */
    snprintf(sql, sizeof(sql),
             "SELECT pages_read FROM sessions WHERE start_time=%ld", opened);
    const long pages_before = q1(t.stats, sql);
    snprintf(sql, sizeof(sql),
             "SELECT pages_read FROM sessions WHERE start_time=%ld", midnight);
    const long pages_after = q1(t.stats, sql);
    assert(pages_before == 13); /* 20 * 1200 / 1800, rounded down */
    assert(pages_after == 7);
    assert(pages_before + pages_after == 20);

    tracker_close(&t);
    unlink(db_path);
}

/* The streak on the About screen: days in a row with reading, counted back
 * from today. Sessions are written straight into the stats DB — what is being
 * tested is the walk over the days, not how they got there. */
static void test_streak(void)
{
    const char *db_path = "/tmp/bs_test_streak.db";
    unlink(db_path);
    tracker t;
    assert(tracker_init(&t, db_path, EXP_DB) == 0);
    /* Everything the walk sees has to be inside the tracked window. */
    set_since(t.stats, "0");

    const long noon = today_noon();
    const long day = 86400;
    char sql[256];
    overall_stats o;

    /* Nothing at all is no streak, not a crash. */
    assert(stats_overall(t.stats, 1, &o) == 0 && o.streak_days == 0);

    /* Today, yesterday, the day before: three. */
    for (int i = 0; i < 3; i++) {
        snprintf(sql, sizeof(sql),
                 "INSERT INTO sessions (profile_id,book_id,start_time,end_time,"
                 " active_seconds,pages_start,pages_end,recovered,pages_read)"
                 " VALUES (1,7,%ld,%ld,600,1,5,0,4)",
                 noon - i * day - 600, noon - i * day);
        ex(t.stats, sql);
    }
    assert(stats_overall(t.stats, 1, &o) == 0 && o.streak_days == 3);

    /* A fourth day, but with the fifth missing: the gap ends the run. */
    snprintf(sql, sizeof(sql),
             "INSERT INTO sessions (profile_id,book_id,start_time,end_time,"
             " active_seconds,pages_start,pages_end,recovered,pages_read)"
             " VALUES (1,7,%ld,%ld,600,1,5,0,4)",
             noon - 4 * day - 600, noon - 4 * day);
    ex(t.stats, sql);
    assert(stats_overall(t.stats, 1, &o) == 0 && o.streak_days == 3);

    /* Nothing read yet today: the run still stands, counted from yesterday.
     * Otherwise every morning would report a broken streak. */
    snprintf(sql, sizeof(sql), "DELETE FROM sessions WHERE end_time = %ld", noon);
    ex(t.stats, sql);
    assert(stats_overall(t.stats, 1, &o) == 0 && o.streak_days == 2);

    /* A minute is the floor: seconds spent opening a book to look something up
     * are not a day of reading, and they must not carry a streak either. */
    ex(t.stats, "UPDATE sessions SET active_seconds = 30");
    assert(stats_overall(t.stats, 1, &o) == 0 && o.streak_days == 0);

    /* Two days back is already too far to be a run that reaches today. */
    ex(t.stats, "UPDATE sessions SET active_seconds = 600");
    snprintf(sql, sizeof(sql), "DELETE FROM sessions WHERE end_time = %ld",
             noon - day);
    ex(t.stats, sql);
    assert(stats_overall(t.stats, 1, &o) == 0 && o.streak_days == 0);

    tracker_close(&t);
    unlink(db_path);
}

/* The hand-set totals: an offset in `meta`, and nothing else moved.
 *
 * What the Overview does with the offset is C++ and has no host build, so what
 * is checked here is the half that can be: the value survives a round trip,
 * an absent key reads as no adjustment, and a stored offset leaves every
 * measured figure exactly where it was. */
static void test_manual_totals(void)
{
    const char *db_path = "/tmp/bs_test_totals.db";
    unlink(db_path);
    tracker t;
    assert(tracker_init(&t, db_path, EXP_DB) == 0);
    set_since(t.stats, "0");

    const long noon = today_noon();
    char sql[256];
    snprintf(sql, sizeof(sql),
             "INSERT INTO sessions (profile_id,book_id,start_time,end_time,"
             " active_seconds,pages_start,pages_end,recovered,pages_read)"
             " VALUES (1,7,%ld,%ld,3600,1,30,0,29)", noon - 3600, noon);
    ex(t.stats, sql);

    overall_stats before;
    assert(stats_overall(t.stats, 1, &before) == 0);
    assert(before.total_hours > 0.99 && before.total_hours < 1.01);

    /* A key nobody wrote is no adjustment. */
    assert(stats_meta_int(t.stats, META_OFFSET_SECONDS) == 0);
    assert(stats_meta_int(t.stats, META_OFFSET_BOOKS) == 0);

    /* Ten hours read on another device, and three books with them. */
    assert(stats_meta_set_int(t.stats, META_OFFSET_SECONDS, 10 * 3600) == 0);
    assert(stats_meta_set_int(t.stats, META_OFFSET_BOOKS, 3) == 0);
    assert(stats_meta_int(t.stats, META_OFFSET_SECONDS) == 10 * 3600);
    assert(stats_meta_int(t.stats, META_OFFSET_BOOKS) == 3);

    /* The same rule on the Overview's own pace: an estimate is wall clock
     * reconstructed after the fact, so it may not divide into pages. */
    overall_stats est;
    ex(t.stats, "INSERT INTO sessions (profile_id,book_id,start_time,end_time,"
                " active_seconds,pages_start,pages_end,recovered,pages_read)"
                " VALUES (1,7,20000,23600,3600,1,900,1,899)");
    assert(stats_overall(t.stats, 1, &est) == 0);
    assert(est.pages_per_min == before.pages_per_min);
    assert(est.total_hours > before.total_hours); /* but the hours are real */
    ex(t.stats, "DELETE FROM sessions WHERE start_time=20000");

    /* The measurement is untouched: the offset is added where the card is
     * built, and the pace, today and the streak never see it. */
    overall_stats after;
    assert(stats_overall(t.stats, 1, &after) == 0);
    assert(after.total_hours == before.total_hours);
    assert(after.today_secs == before.today_secs);
    assert(after.pages_per_min == before.pages_per_min);
    assert(after.streak_days == before.streak_days);

    /* Written twice is set, not summed — the dialog stores a target, not a
     * stream of steps. */
    assert(stats_meta_set_int(t.stats, META_OFFSET_SECONDS, 20 * 3600) == 0);
    assert(stats_meta_int(t.stats, META_OFFSET_SECONDS) == 20 * 3600);

    /* Reset is a zero, and it survives the reopen every catchUp() does. */
    assert(stats_meta_set_int(t.stats, META_OFFSET_SECONDS, 0) == 0);
    tracker_close(&t);
    assert(tracker_init(&t, db_path, EXP_DB) == 0);
    assert(stats_meta_int(t.stats, META_OFFSET_SECONDS) == 0);
    assert(stats_meta_int(t.stats, META_OFFSET_BOOKS) == 3);

    tracker_close(&t);
    unlink(db_path);
}

/* The year the streak screen draws. The day of the year is what indexes the
 * grid, so the ends of it and a leap year are where an off-by-one would live,
 * and a session from another year must not appear at all. */
static void test_year_days(void)
{
    const char *db_path = "/tmp/bs_test_year.db";
    unlink(db_path);
    tracker t;
    assert(tracker_init(&t, db_path, EXP_DB) == 0);
    set_since(t.stats, "0");

    /* 2024 was a leap year: 366 days, and 29 February is one of them. */
    struct tm d;
    memset(&d, 0, sizeof(d));
    d.tm_year = 124; /* 2024 */
    d.tm_mday = 1;
    d.tm_hour = 12;
    d.tm_isdst = -1;
    const long jan1 = (long)mktime(&d);
    d.tm_mon = 1;
    d.tm_mday = 29;
    d.tm_isdst = -1;
    const long feb29 = (long)mktime(&d);
    d.tm_mon = 11;
    d.tm_mday = 31;
    d.tm_isdst = -1;
    const long dec31 = (long)mktime(&d);
    /* And one the year does not own. */
    d.tm_year = 125;
    d.tm_mon = 0;
    d.tm_mday = 3;
    d.tm_isdst = -1;
    const long next_year = (long)mktime(&d);

    char sql[256];
    const long days[] = {jan1, feb29, dec31, next_year};
    for (unsigned i = 0; i < sizeof(days) / sizeof(days[0]); i++) {
        snprintf(sql, sizeof(sql),
                 "INSERT INTO sessions (profile_id,book_id,start_time,end_time,"
                 " active_seconds,pages_start,pages_end,recovered,pages_read)"
                 " VALUES (1,7,%ld,%ld,900,1,10,0,9)", days[i] - 900, days[i]);
        ex(t.stats, sql);
    }

    unsigned char grid[366];
    memset(grid, 0, sizeof(grid));
    assert(stats_year_days(t.stats, 1, 2024, grid, 366) == 3);
    assert(grid[0] == 1);   /* 1 January is index 0 */
    assert(grid[59] == 1);  /* 29 February, which only a leap year has */
    assert(grid[365] == 1); /* 31 December of a 366-day year */
    /* Nothing from the year after it. */
    memset(grid, 0, sizeof(grid));
    assert(stats_year_days(t.stats, 1, 2025, grid, 365) == 1);
    assert(grid[2] == 1);

    /* A day under the minute does not count, here or in the streak. */
    ex(t.stats, "UPDATE sessions SET active_seconds = 30");
    memset(grid, 0, sizeof(grid));
    assert(stats_year_days(t.stats, 1, 2024, grid, 366) == 0);

    tracker_close(&t);
    unlink(db_path);
}

/* The log is the only debugger this app has, and the rotation is the one part
 * of it that can damage a log rather than add to it: at 64 KB the file is
 * halved, keeping the newest 32 KB. Nothing checked that until now, because on
 * a host the writer aimed at a device path that does not exist. */
static void test_log_rotation(void)
{
    const char *log_path = "/tmp/bs_test_app.log";
    unlink(log_path);
    setenv("POCKETBOOK_STATISTICS_LOG", log_path, 1);
    assert(strcmp(pb_log_path(), log_path) == 0);

    /* Each line is stamped and about 60 bytes, so this comfortably passes the
     * 64 KB mark and rotates on the way. */
    for (int i = 0; i < 1600; i++)
        pb_log("line %06d 0123456789012345678901234567890123456789", i);

    struct stat st;
    assert(stat(log_path, &st) == 0);
    /* Halved, not emptied, and not left to grow. */
    assert(st.st_size > 16 * 1024);
    assert(st.st_size < 64 * 1024);

    FILE *f = fopen(log_path, "r");
    assert(f != NULL);
    char first[512] = {0}, last[512] = {0};
    assert(fgets(first, sizeof(first), f) != NULL);
    while (fgets(last, sizeof(last), f))
        ;
    fclose(f);

    /* The newest line survived: it is the one worth keeping. */
    assert(strstr(last, "line 001599") != NULL);
    /* And the oldest kept line is a whole line, not the tail of one the seek
     * landed in the middle of. */
    assert(strstr(first, " line 0") != NULL);
    assert(first[0] >= '0' && first[0] <= '9'); /* the timestamp is intact */

    /* Nothing is left behind: the temporary copy is renamed, never dropped. */
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "%s.%d", log_path, (int)getpid());
    assert(stat(tmp, &st) != 0);

    unlink(log_path);

    /* A death by signal has to leave the one line that says where it was: on a
     * reader there is no console, no core and no exit code to read, so without
     * it a crash and a clean exit are the same silence. Run it in a child,
     * because the point of the handler is that the process still dies. */
    pb_log_stage("loading scene");
    pb_log_install_crash_handler();
    pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
        raise(SIGSEGV);
        _exit(0); /* not reached: the handler hands the signal back */
    }
    int status = 0;
    assert(waitpid(child, &status, 0) == child);
    assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV);

    f = fopen(log_path, "r");
    assert(f);
    char crash[256] = {0};
    assert(fgets(crash, sizeof(crash), f) != NULL);
    fclose(f);
    assert(strcmp(crash, "app: killed by signal 11 during loading scene\n") == 0);

    unlink(log_path);
    unsetenv("POCKETBOOK_STATISTICS_LOG");
    assert(strcmp(pb_log_path(), PB_LOG_PATH) == 0);
}

/* An explorer-3 old enough to have no books_fast_hashes. The cover key then
 * comes from the file's own hash instead, which is the whole point of keeping
 * a second statement around: losing tracking over a cover key would be a poor
 * trade. Firmware this old has not been seen, but the fallback is written and
 * so it is worth knowing that it works. */
static void test_legacy_schema(void)
{
    const char *exp_path = "/tmp/bs_test_legacy_explorer.db";
    const char *db_path = "/tmp/bs_test_legacy.db";
    unlink(exp_path);
    unlink(db_path);

    sqlite3 *old_exp;
    assert(sqlite3_open(exp_path, &old_exp) == SQLITE_OK);
    ex(old_exp, "CREATE TABLE books_impl (id INTEGER PRIMARY KEY, title TEXT, author TEXT);"
                "CREATE TABLE files (book_id INTEGER, storageid INTEGER, fast_hash BLOB);"
                "CREATE TABLE books_settings (bookid INTEGER, profileid INTEGER,"
                " position TEXT, position_ts INTEGER, cpage INTEGER, npage INTEGER,"
                " opentime INTEGER, completed INTEGER);");
    ex(old_exp, "INSERT INTO books_impl VALUES (3,'Altbuch','Autorin');"
                "INSERT INTO files VALUES (3,1,x'ccdd');"
                "INSERT INTO books_settings VALUES (3,1,'p',2000,5,200,1900,0);");

    pb_state s;
    assert(tracker_read_state(exp_path, &s) == 0);
    assert(s.bookid == 3);
    assert(strcmp(s.title, "Altbuch") == 0);
    /* The key is there, taken from files because the hash table is not. */
    assert(strcmp(s.cover, "ccdd") == 0);

    /* And a session derived from it is an ordinary session. */
    tracker t;
    assert(tracker_init(&t, db_path, exp_path) == 0);
    assert(tracker_observe(&t, &s) == 1);
    assert(q1(t.stats, "SELECT COUNT(*) FROM sessions WHERE book_id=3") == 1);

    tracker_close(&t);
    sqlite3_close(old_exp);
    unlink(exp_path);
    unlink(db_path);
}

/* Per-book totals, which the Overview turns into "about 5h 22m left". The
 * pace is the half worth testing: it divides pages by the minutes they were
 * read in, and both sides have to exclude what was never measured. */
static void test_stats_book(void)
{
    const char *db_path = "/tmp/bs_test_book.db";
    unlink(db_path);
    tracker t;
    assert(tracker_init(&t, db_path, EXP_DB) == 0);
    set_since(t.stats, "0");

    int64_t secs = -1;
    double ppm = -1;
    /* A book with nothing recorded answers zero, not a stale value. */
    stats_book(t.stats, 1, 7, &secs, &ppm);
    assert(secs == 0 && ppm == 0);

    /* Sixty pages over an hour: one page a minute. */
    ex(t.stats, "INSERT INTO sessions (profile_id,book_id,start_time,end_time,"
                " active_seconds,pages_start,pages_end,recovered,pages_read)"
                " VALUES (1,7,1000,4600,3600,1,61,0,60)");
    stats_book(t.stats, 1, 7, &secs, &ppm);
    assert(secs == 3600);
    assert(ppm > 0.99 && ppm < 1.01);

    /* An estimate counts in the total, never in the pace: it is wall clock
     * reconstructed after the fact and carries no pages. */
    ex(t.stats, "INSERT INTO sessions (profile_id,book_id,start_time,end_time,"
                " active_seconds,pages_start,pages_end,recovered,pages_read)"
                " VALUES (1,7,5000,8600,3600,NULL,NULL,1,0)");
    stats_book(t.stats, 1, 7, &secs, &ppm);
    assert(secs == 7200);
    assert(ppm > 0.99 && ppm < 1.01);

    /* The filter that keeps estimates out of the pace has to hold even when a
     * recovered row carries pages, which it never should: the migration that
     * seeded pages_read skips them and tracker_recover() writes none. The
     * point of the filter is that a row like this one — a future bug, or a
     * database edited by hand — cannot bend the pace. */
    ex(t.stats, "INSERT INTO sessions (profile_id,book_id,start_time,end_time,"
                " active_seconds,pages_start,pages_end,recovered,pages_read)"
                " VALUES (1,7,9000,12600,3600,1,500,1,499)");
    stats_book(t.stats, 1, 7, &secs, &ppm);
    assert(secs == 10800);            /* it counts toward the total */
    assert(ppm > 0.99 && ppm < 1.01); /* and not toward the pace */
    ex(t.stats, "DELETE FROM sessions WHERE start_time=9000");

    /* Another book's reading is not this book's. */
    ex(t.stats, "INSERT INTO sessions (profile_id,book_id,start_time,end_time,"
                " active_seconds,pages_start,pages_end,recovered,pages_read)"
                " VALUES (1,8,1000,4600,3600,1,300,0,299)");
    stats_book(t.stats, 1, 7, &secs, &ppm);
    assert(secs == 7200);
    assert(ppm > 0.99 && ppm < 1.01);

    /* And nothing before tracking started is history at all. */
    set_since(t.stats, "6000");
    stats_book(t.stats, 1, 7, &secs, &ppm);
    assert(secs == 3600); /* only the estimate, which ends at 8600 */
    assert(ppm == 0);     /* and it has no pages to make a pace from */

    tracker_close(&t);
    unlink(db_path);
}

/* Where the app reads and writes. Every one of these is fixed on the device and
 * overridable by environment variable, which is what lets the tests point the
 * code at a temporary file — including the two the liveness check uses, whose
 * override is the only reason test_daemon_alive() can exist. */
static void test_paths(void)
{
    assert(strcmp(stats_db_path(), STATS_DB) == 0);
    assert(strcmp(explorer_db_path(), EXPLORER_DB) == 0);
    assert(strcmp(pidfile_path(), PIDFILE) == 0);
    assert(strcmp(proc_dir_path(), "/proc") == 0);

    setenv("POCKETBOOK_STATISTICS_DB", "/tmp/x.db", 1);
    setenv("POCKETBOOK_STATISTICS_EXPLORER_DB", "/tmp/y.db", 1);
    setenv("POCKETBOOK_STATISTICS_PIDFILE", "/tmp/z.pid", 1);
    setenv("POCKETBOOK_STATISTICS_PROC", "/tmp/proc", 1);
    assert(strcmp(stats_db_path(), "/tmp/x.db") == 0);
    assert(strcmp(explorer_db_path(), "/tmp/y.db") == 0);
    assert(strcmp(pidfile_path(), "/tmp/z.pid") == 0);
    assert(strcmp(proc_dir_path(), "/tmp/proc") == 0);

    unsetenv("POCKETBOOK_STATISTICS_DB");
    unsetenv("POCKETBOOK_STATISTICS_EXPLORER_DB");
    unsetenv("POCKETBOOK_STATISTICS_PIDFILE");
    unsetenv("POCKETBOOK_STATISTICS_PROC");
    assert(strcmp(stats_db_path(), STATS_DB) == 0);
    assert(strcmp(pidfile_path(), PIDFILE) == 0);
}

/* --- The daemon ------------------------------------------------------------
 *
 * Only two things about it have a host build: whether it thinks one of its own
 * is already running, and the marks it leaves behind for the next start. Both
 * are worth it. The first decides whether the day is measured at all, and it
 * was wrong on a real device for months; the second is the only evidence there
 * will ever be about a daemon that is killed without a chance to say so. */

#define TEST_PIDFILE "/tmp/bs_test_daemon.pid"
#define TEST_PROC "/tmp/bs_test_proc"

static void write_pidfile_text(const char *text)
{
    FILE *f = fopen(TEST_PIDFILE, "w");
    assert(f != NULL);
    fputs(text, f);
    fclose(f);
}

/* /proc/<pid>/cmdline as the kernel writes it: arguments separated by NULs,
 * which is the part the check has to get right. */
static void write_cmdline(int pid, const char *args, size_t len)
{
    char dir[128], path[160];
    snprintf(dir, sizeof(dir), "%s/%d", TEST_PROC, pid);
    mkdir(TEST_PROC, 0755);
    mkdir(dir, 0755);
    snprintf(path, sizeof(path), "%s/cmdline", dir);
    FILE *f = fopen(path, "wb");
    assert(f != NULL);
    assert(fwrite(args, 1, len, f) == len);
    fclose(f);
}

static void remove_cmdline(int pid)
{
    char path[160], dir[128];
    snprintf(path, sizeof(path), "%s/%d/cmdline", TEST_PROC, pid);
    snprintf(dir, sizeof(dir), "%s/%d", TEST_PROC, pid);
    unlink(path);
    rmdir(dir);
}

static void test_daemon_alive(void)
{
    setenv("POCKETBOOK_STATISTICS_PIDFILE", TEST_PIDFILE, 1);
    setenv("POCKETBOOK_STATISTICS_PROC", TEST_PROC, 1);
    const int self = (int)getpid();
    char pid_text[32];
    snprintf(pid_text, sizeof(pid_text), "%d\n", self);

    /* No pidfile: nothing has ever started one. */
    unlink(TEST_PIDFILE);
    assert(daemon_alive() == 0);

    /* A live pid whose process is one of ours. This process stands in for the
     * daemon, so the pid is genuinely alive and kill(pid, 0) succeeds. */
    write_pidfile_text(pid_text);
    static const char ours[] =
        "/mnt/ext1/applications/PocketBookStatistics.app\0--daemon\0";
    write_cmdline(self, ours, sizeof(ours) - 1);
    assert(daemon_alive() == 1);

    /* The same live pid, but the process is the firmware's reader. This is the
     * case that cost a real device its measurements: the pidfile survived a
     * reboot and the number had been handed to somebody else. */
    static const char reader[] = "/ebrmain/bin/eink-reader.app\0/mnt/ext1/b.epub\0";
    write_cmdline(self, reader, sizeof(reader) - 1);
    assert(daemon_alive() == 0);

    /* Our own app, but not the daemon: the flag is what tells them apart. */
    static const char app[] = "/mnt/ext1/applications/PocketBookStatistics.app\0";
    write_cmdline(self, app, sizeof(app) - 1);
    assert(daemon_alive() == 0);

    /* An empty cmdline is a zombie, which polls nothing. */
    write_cmdline(self, "", 0);
    assert(daemon_alive() == 0);

    /* A cmdline that cannot be read counts as gone. Not starting a daemon
     * costs a day of measurement; a second one costs a poll loop and cannot
     * double-count. */
    remove_cmdline(self);
    assert(daemon_alive() == 0);

    /* A pid nothing owns, and a pidfile with nothing in it. */
    write_cmdline(self, ours, sizeof(ours) - 1);
    write_pidfile_text("2147483640\n");
    assert(daemon_alive() == 0);
    write_pidfile_text("not a pid\n");
    assert(daemon_alive() == 0);
    write_pidfile_text("");
    assert(daemon_alive() == 0);

    unlink(TEST_PIDFILE);
    remove_cmdline(self);
    rmdir(TEST_PROC);
    unsetenv("POCKETBOOK_STATISTICS_PIDFILE");
    unsetenv("POCKETBOOK_STATISTICS_PROC");
}

static void test_daemon_marks(void)
{
    const char *db_path = "/tmp/bs_test_marks.db";
    unlink(db_path);
    tracker t;
    assert(tracker_init(&t, db_path, EXP_DB) == 0);

    /* A first start on a fresh database: the marks appear, and there is no
     * previous run to report. */
    assert(stats_meta_int(t.stats, META_DAEMON_STARTED) == 0);
    daemon_note_start(t.stats);
    const int64_t first = stats_meta_int(t.stats, META_DAEMON_STARTED);
    assert(first > 0);
    assert(stats_meta_int(t.stats, META_DAEMON_LAST_POLL) == first);
    assert(stats_meta_int(t.stats, META_DAEMON_POLLS) == 0);

    /* A run that polled for a while and was then killed. What it left behind —
     * on a heartbeat or a wake from suspend — is what the next start reads. */
    daemon_note_alive(t.stats, 7, first + 600);
    assert(stats_meta_int(t.stats, META_DAEMON_POLLS) == 7);
    assert(stats_meta_int(t.stats, META_DAEMON_LAST_POLL) == first + 600);
    daemon_note_start(t.stats);
    assert(stats_meta_int(t.stats, META_DAEMON_POLLS) == 0);
    const int64_t second = stats_meta_int(t.stats, META_DAEMON_STARTED);
    assert(second >= first);
    assert(stats_meta_int(t.stats, META_DAEMON_LAST_POLL) == second);

    tracker_close(&t);
    unlink(db_path);
}

/* Update check: tag names from GitHub releases against our own VERSION. */
static void test_version_compare(void)
{
    assert(version_compare("0.5.1", "0.5.1") == 0);
    assert(version_compare("v0.5.1", "0.5.1") == 0);   /* the tag keeps its v */
    assert(version_compare("0.5.1", "v0.5.2") == -1);
    assert(version_compare("v0.6.0", "0.5.9") == 1);
    assert(version_compare("1.2", "1.2.0") == 0);      /* missing part is zero */
    assert(version_compare("0.10.0", "0.9.0") == 1);   /* numeric, not textual */
    /* Release candidates order below their own release and among themselves,
     * so a device on the pre-release channel is offered rc2 after rc1 and the
     * final release after that. */
    assert(version_compare("v1.4.0-rc1", "1.4.0") == -1);
    assert(version_compare("1.4.0", "v1.4.0-rc9") == 1);
    assert(version_compare("1.4.0-rc1", "1.4.0-rc2") == -1);
    assert(version_compare("1.4.0-rc2", "1.4.0-rc2") == 0);
    assert(version_compare("1.4.0-rc2", "1.3.9") == 1);
    assert(version_compare("1.4.0-rc", "1.4.0-rc1") == 0); /* bare rc is the first */
    assert(version_compare("", "0.0.1") == -1);        /* garbage reads as 0.0.0 */

    /* Builds published from a pull request are spelled -prN and share the
     * candidates' counter, so the letters carry no order of their own: what
     * decides is the number CI took from the tags already there. A device on
     * the pre-release channel has to be offered every one of them in turn, and
     * the finished release has to beat them all. */
    assert(version_compare("v2.1.0-pr1", "2.1.0") == -1);
    assert(version_compare("2.1.0", "v2.1.0-pr9") == 1);
    assert(version_compare("2.1.0-pr1", "2.1.0-pr2") == -1);
    assert(version_compare("2.1.0-pr10", "2.1.0-pr9") == 1);  /* numeric, not textual */
    assert(version_compare("2.1.0-pr2", "2.1.0-pr2") == 0);
    assert(version_compare("2.1.0-pr1", "2.0.1") == 1);       /* a newer version wins */
    assert(version_compare("2.1.0-pr4", "2.1.0-rc3") == 1);   /* one shared counter */
    assert(version_compare("2.1.0-rc5", "2.1.0-pr4") == 1);
    assert(version_compare("2.1.0-PR3", "2.1.0-pr2") == 1);   /* case is not part of it */
    assert(version_compare("2.1.0-pr", "2.1.0-pr1") == 0);    /* a bare -pr is the first */
    /* A suffix nobody defined reads as the release it is built on, which is
     * what the parser did before -pr existed. */
    assert(version_compare("2.1.0-beta2", "2.1.0") == 0);
}

/* ---- profiles ----------------------------------------------------------- */

static void set_row(sqlite3 *db, int profile, long open, long pos, int cpage)
{
    char sql[256];
    snprintf(sql, sizeof(sql),
             "UPDATE books_settings SET opentime=%ld, position_ts=%ld, cpage=%d"
             " WHERE bookid=7 AND profileid=%d", open, pos, cpage, profile);
    ex(db, sql);
}

static sqlite3 *make_two_profile_explorer(const char *path)
{
    unlink(path);
    sqlite3 *db;
    assert(sqlite3_open(path, &db) == SQLITE_OK);
    ex(db, "CREATE TABLE books_impl (id INTEGER PRIMARY KEY, title TEXT, author TEXT);"
           "CREATE TABLE files (book_id INTEGER, storageid INTEGER, fast_hash BLOB);"
           "CREATE TABLE books_fast_hashes (fast_hash BLOB PRIMARY KEY, book_id INTEGER);"
           "CREATE TABLE books_settings (bookid INTEGER, profileid INTEGER,"
           " position TEXT, position_ts INTEGER, cpage INTEGER, npage INTEGER,"
           " opentime INTEGER, completed INTEGER);"
           "CREATE TABLE profiles (id INTEGER PRIMARY KEY AUTOINCREMENT, name TEXT);");
    ex(db, "INSERT INTO profiles VALUES (1,'default'),(2,'Elsa'),(3,'Clara'),(4,'Emilio'),"
           " (5,'elsa');"
           "INSERT INTO books_impl VALUES (7,'Gemeinsam','Autorin');"
           "INSERT INTO books_settings VALUES (7,1,'p',0,0,300,0,0);"
           "INSERT INTO books_settings VALUES (7,2,'p',0,0,300,0,0);");
    return db;
}

/* One reader, two users, the same book. The sessions of each stay their own:
 * whoever's row is the newest is who is measured, the other's figures do not
 * move, and neither borrows the other's pages. Nothing here knows who is signed
 * in — the tracker is told only what the firmware's rows say. */
static void test_profiles_apart(void)
{
    const char *exp_path = "/tmp/bs_test_prof_explorer.db";
    const char *db_path = "/tmp/bs_test_prof.db";
    unlink(db_path);
    sqlite3 *exp = make_two_profile_explorer(exp_path);
    tracker t;
    assert(tracker_init(&t, db_path, exp_path) == 0);
    set_since(t.stats, "0");

    const long t0 = today_noon();
    pb_state s;
    char sql[256];

    /* Profile 1 opens the book and reads ten minutes, ten pages. */
    set_row(exp, 1, t0, t0, 10);
    assert(tracker_read_state(exp_path, &s) == 0);
    assert(s.profileid == 1 && s.bookid == 7);
    assert(tracker_observe(&t, &s) == 1);
    set_row(exp, 1, t0, t0 + 600, 20);
    assert(tracker_read_state(exp_path, &s) == 0);
    assert(tracker_observe(&t, &s) == 2);
    assert(q1(t.stats, "SELECT active_seconds FROM sessions WHERE profile_id=1") == 600);

    /* The reader is put down and the other user signs in; the app is opened
     * there, which builds a fresh tracker. The newest row is still profile 1's
     * and nothing has moved, so nothing is credited — to anyone. */
    tracker_close(&t);
    assert(tracker_init(&t, db_path, exp_path) == 0);
    assert(tracker_read_state(exp_path, &s) == 0 && s.profileid == 1);
    assert(tracker_observe(&t, &s) == 0);
    assert(q1(t.stats, "SELECT COUNT(*) FROM sessions WHERE profile_id <> 1") == 0);
    assert(q1(t.stats, "SELECT active_seconds FROM sessions WHERE profile_id=1") == 600);

    /* Profile 2 opens the same book. The position the firmware kept for them is
     * older than the open, and later than where profile 1's session ended — the
     * very window that would have been credited to the other session had the
     * lookup of "the session before this one" not been kept to one profile. */
    set_row(exp, 2, t0 + 3000, t0 + 2000, 40);
    assert(tracker_read_state(exp_path, &s) == 0);
    assert(s.profileid == 2 && s.opentime == t0 + 3000);
    assert(tracker_observe(&t, &s) == 1);
    assert(q1(t.stats, "SELECT COUNT(*) FROM sessions WHERE profile_id=2") == 1);
    assert(q1(t.stats, "SELECT active_seconds FROM sessions WHERE profile_id=2") == 0);
    assert(q1(t.stats, "SELECT active_seconds FROM sessions WHERE profile_id=1") == 600);
    assert(q1(t.stats, "SELECT end_time FROM sessions WHERE profile_id=1") == t0 + 600);
    /* Their first page is their own, not where the other's session ended (20). */
    assert(q1(t.stats, "SELECT pages_start FROM sessions WHERE profile_id=2") == 40);

    /* Profile 2 reads five minutes. */
    set_row(exp, 2, t0 + 3000, t0 + 3300, 45);
    assert(tracker_read_state(exp_path, &s) == 0);
    assert(tracker_observe(&t, &s) == 2);
    assert(q1(t.stats, "SELECT active_seconds FROM sessions WHERE profile_id=2") == 300);
    assert(q1(t.stats, "SELECT active_seconds FROM sessions WHERE profile_id=1") == 600);

    /* Every figure is one person's. */
    overall_stats o1, o2, o3;
    assert(stats_overall(t.stats, 1, &o1) == 0);
    assert(stats_overall(t.stats, 2, &o2) == 0);
    assert(stats_overall(t.stats, 3, &o3) == 0);
    assert(o1.total_hours > 599 / 3600.0 && o1.total_hours < 601 / 3600.0);
    assert(o2.total_hours > 299 / 3600.0 && o2.total_hours < 301 / 3600.0);
    assert(o3.total_hours == 0);
    int64_t secs;
    double ppm;
    stats_book(t.stats, 1, 7, &secs, &ppm);
    assert(secs == 600);
    stats_book(t.stats, 2, 7, &secs, &ppm);
    assert(secs == 300);
    stats_book(t.stats, 3, 7, &secs, &ppm);
    assert(secs == 0);

    /* The copy of each user's page and finished flag is theirs too. */
    snprintf(sql, sizeof(sql), "SELECT cpage FROM books WHERE profile_id=1 AND book_id=7");
    assert(q1(t.stats, sql) == 20);
    snprintf(sql, sizeof(sql), "SELECT cpage FROM books WHERE profile_id=2 AND book_id=7");
    assert(q1(t.stats, sql) == 45);

    /* What a screen may read of the open book: its user's row, never the
     * newest one of the reader — and nobody's for a profile with no reading. */
    assert(tracker_read_state_for(exp_path, 1, &s) == 0 && s.opentime == t0);
    assert(tracker_read_state_for(exp_path, 2, &s) == 0 && s.opentime == t0 + 3000);
    assert(tracker_read_state_for(exp_path, 3, &s) == 1);
    assert(tracker_read_state_for(exp_path, -1, &s) == 0 && s.profileid == 2);

    tracker_close(&t);
    sqlite3_close(exp);
    unlink(exp_path);
    unlink(db_path);
}

/* After a power cut, what the firmware left is reconstructed row by row, and
 * each row belongs to the profile it carries. */
static void test_profiles_recover(void)
{
    const char *exp_path = "/tmp/bs_test_prof_rec_explorer.db";
    const char *db_path = "/tmp/bs_test_prof_rec.db";
    unlink(db_path);
    sqlite3 *exp = make_two_profile_explorer(exp_path);
    const long t0 = today_noon();
    char sql[512];
    ex(exp, "INSERT INTO books_impl VALUES (8,'Zweitbuch','B'),(9,'Drittbuch','C');");
    /* Profile 1 read book 7 and profile 2 book 8, both long closed; book 9 is
     * the one open right now (profile 2's) and is not a reconstruction. */
    ex(exp, "DELETE FROM books_settings;");
    snprintf(sql, sizeof(sql),
             "INSERT INTO books_settings VALUES (7,1,'p',%ld,50,300,%ld,0);"
             "INSERT INTO books_settings VALUES (8,2,'p',%ld,20,100,%ld,0);"
             "INSERT INTO books_settings VALUES (9,2,'p',%ld,5,100,%ld,0);",
             t0 - 8000, t0 - 9000, t0 - 4000, t0 - 5000, t0 - 50, t0 - 100);
    ex(exp, sql);

    tracker t;
    assert(tracker_init(&t, db_path, exp_path) == 0);
    assert(tracker_recover(&t) == 2);
    assert(q1(t.stats, "SELECT COUNT(*) FROM sessions WHERE profile_id=1 AND book_id=7") == 1);
    assert(q1(t.stats, "SELECT COUNT(*) FROM sessions WHERE profile_id=2 AND book_id=8") == 1);
    assert(q1(t.stats, "SELECT COUNT(*) FROM sessions WHERE profile_id=1 AND book_id=8") == 0);
    assert(q1(t.stats, "SELECT COUNT(*) FROM sessions WHERE profile_id=2 AND book_id=7") == 0);
    assert(q1(t.stats, "SELECT COUNT(*) FROM sessions WHERE book_id=9") == 0);
    tracker_close(&t);
    sqlite3_close(exp);
    unlink(exp_path);
    unlink(db_path);
}

static pb_state crafted(int profile, long open, long pos, int cpage)
{
    pb_state s;
    memset(&s, 0, sizeof(s));
    s.bookid = 7;
    s.profileid = profile;
    s.opentime = open;
    s.position_ts = pos;
    s.cpage = cpage;
    s.npage = 300;
    snprintf(s.title, sizeof(s.title), "Gemeinsam");
    return s;
}

/* Each step that looks a session up does it inside one profile, and each is
 * tested on its own: they would otherwise cover for one another, since a lookup
 * that finds the wrong user's row is harmless as long as the write that
 * follows it cannot reach that row either. */
static void test_profiles_lookups(void)
{
    const char *db_path = "/tmp/bs_test_prof_lookup.db";
    unlink(db_path);
    tracker t;
    assert(tracker_init(&t, db_path, "") == 0);
    set_since(t.stats, "0");
    const long t0 = today_noon();
    pb_state s;

    /* Profile 2 read this book earlier: ten pages, sixteen minutes. */
    s = crafted(2, t0 - 10000, t0 - 10000, 5);
    assert(tracker_observe(&t, &s) == 1);
    s = crafted(2, t0 - 10000, t0 - 9000, 15);
    assert(tracker_observe(&t, &s) == 2);
    /* Profile 1 read it later, in between. */
    s = crafted(1, t0, t0, 10);
    assert(tracker_observe(&t, &s) == 1);
    s = crafted(1, t0, t0 + 600, 20);
    assert(tracker_observe(&t, &s) == 2);

    /* Profile 2 reopens it. Their position is stale — saved after the end of
     * their own last session, and before profile 1's began. The reading in
     * between is theirs, and it goes to their session, not to the newest one
     * of the book (which is profile 1's, and whose end is later than this
     * save: "already closed", so nothing would be credited at all). */
    s = crafted(2, t0 + 3000, t0 - 8000, 25);
    assert(tracker_observe(&t, &s) == 1);
    char sql[256];
    snprintf(sql, sizeof(sql),
             "SELECT end_time FROM sessions WHERE profile_id=2 AND start_time=%ld",
             t0 - 10000);
    assert(q1(t.stats, sql) == t0 - 8000);
    snprintf(sql, sizeof(sql),
             "SELECT active_seconds FROM sessions WHERE profile_id=2 AND start_time=%ld",
             t0 - 10000);
    assert(q1(t.stats, sql) == 2000);
    assert(q1(t.stats, "SELECT active_seconds FROM sessions WHERE profile_id=1") == 600);

    /* A session of another user that begins after this one's open is not this
     * one's to resume: profile 1 has a session starting at t0 + 5000, profile 2
     * opens the book at t0 + 4000 and has none at or after that. */
    s = crafted(1, t0 + 5000, t0 + 5000, 10);
    assert(tracker_observe(&t, &s) == 1);
    tracker_close(&t);
    assert(tracker_init(&t, db_path, "") == 0);
    s = crafted(2, t0 + 4000, t0 + 4100, 30);
    assert(tracker_observe(&t, &s) == 1); /* a new session, not profile 1's resumed */
    snprintf(sql, sizeof(sql),
             "SELECT COUNT(*) FROM sessions WHERE profile_id=2 AND start_time=%ld",
             t0 + 4000);
    assert(q1(t.stats, sql) == 1);
    assert(q1(t.stats, "SELECT SUM(active_seconds) FROM sessions WHERE profile_id=1") == 600);

    tracker_close(&t);
    unlink(db_path);
}

/* Two users who opened the same book in the same second have a session each,
 * under the same (book, start): the key carries the profile, and a credit for
 * one must not land on the other. */
static void test_profiles_same_second(void)
{
    const char *db_path = "/tmp/bs_test_prof_same.db";
    unlink(db_path);
    tracker t;
    assert(tracker_init(&t, db_path, "") == 0);
    set_since(t.stats, "0");
    const long t0 = today_noon();
    pb_state s;

    s = crafted(1, t0, t0, 10);
    assert(tracker_observe(&t, &s) == 1);
    s = crafted(2, t0, t0, 10);
    assert(tracker_observe(&t, &s) == 1);
    assert(q1(t.stats, "SELECT COUNT(*) FROM sessions") == 2);

    s = crafted(1, t0, t0 + 600, 20);
    assert(tracker_observe(&t, &s) == 2);
    assert(q1(t.stats, "SELECT active_seconds FROM sessions WHERE profile_id=1") == 600);
    assert(q1(t.stats, "SELECT active_seconds FROM sessions WHERE profile_id=2") == 0);

    s = crafted(2, t0, t0 + 300, 15);
    assert(tracker_observe(&t, &s) == 2);
    assert(q1(t.stats, "SELECT active_seconds FROM sessions WHERE profile_id=1") == 600);
    assert(q1(t.stats, "SELECT active_seconds FROM sessions WHERE profile_id=2") == 300);

    tracker_close(&t);
    unlink(db_path);
}

/* The aggregates, profile against profile: the same table, the same days, and
 * a figure per person that the other's reading does not touch. */
static void test_profile_aggregates(void)
{
    const char *db_path = "/tmp/bs_test_prof_aggr.db";
    unlink(db_path);
    tracker t;
    assert(tracker_init(&t, db_path, EXP_DB) == 0);
    set_since(t.stats, "0");

    const long noon = today_noon();
    const long day = 86400;
    char sql[256];
    /* Profile 1: today and the two days before, ten minutes and 20 pages each
     * time. Profile 2: only today, five minutes and 15 pages. */
    for (int i = 0; i < 3; i++) {
        snprintf(sql, sizeof(sql),
                 "INSERT INTO sessions (profile_id,book_id,start_time,end_time,"
                 " active_seconds,pages_start,pages_end,recovered,pages_read)"
                 " VALUES (1,7,%ld,%ld,600,1,21,0,20)",
                 noon - i * day - 600, noon - i * day);
        ex(t.stats, sql);
    }
    snprintf(sql, sizeof(sql),
             "INSERT INTO sessions (profile_id,book_id,start_time,end_time,"
             " active_seconds,pages_start,pages_end,recovered,pages_read)"
             " VALUES (2,7,%ld,%ld,300,1,16,0,15)", noon - 300, noon);
    ex(t.stats, sql);

    overall_stats o1, o2, o3;
    assert(stats_overall(t.stats, 1, &o1) == 0);
    assert(stats_overall(t.stats, 2, &o2) == 0);
    assert(stats_overall(t.stats, 3, &o3) == 0);
    assert(o1.streak_days == 3 && o2.streak_days == 1 && o3.streak_days == 0);
    assert(stats_streak_days(t.stats, 1) == 3);
    assert(stats_streak_days(t.stats, 2) == 1);
    assert(o1.today_secs == 600 && o2.today_secs == 300 && o3.today_secs == 0);
    /* 20 pages in ten minutes is 2 a minute; 15 in five is 3. */
    assert(o1.pages_per_min > 1.99 && o1.pages_per_min < 2.01);
    assert(o2.pages_per_min > 2.99 && o2.pages_per_min < 3.01);
    assert(o3.pages_per_min == 0);

    /* The year's grid: the days of this year that fall in the three. */
    time_t now = time(NULL);
    struct tm lt;
    localtime_r(&now, &lt);
    int in_year = 0;
    for (int i = 0; i < 3; i++) {
        time_t d = (time_t)(noon - i * day);
        struct tm dl;
        localtime_r(&d, &dl);
        if (dl.tm_year == lt.tm_year)
            in_year++;
    }
    unsigned char grid[366];
    memset(grid, 0, sizeof(grid));
    assert(stats_year_days(t.stats, 1, lt.tm_year + 1900, grid, 366) == in_year);
    memset(grid, 0, sizeof(grid));
    assert(stats_year_days(t.stats, 2, lt.tm_year + 1900, grid, 366) == 1);
    memset(grid, 0, sizeof(grid));
    assert(stats_year_days(t.stats, 3, lt.tm_year + 1900, grid, 366) == 0);

    tracker_close(&t);
    unlink(db_path);
}

/* The hand-set offsets are one person's, like the figures they adjust. */
static void test_profile_keys(void)
{
    const char *db_path = "/tmp/bs_test_prof_keys.db";
    unlink(db_path);
    tracker t;
    assert(tracker_init(&t, db_path, EXP_DB) == 0);
    char k1[64], k2[64], k1b[64];
    stats_profile_key(k1, sizeof(k1), META_OFFSET_SECONDS, 1);
    stats_profile_key(k2, sizeof(k2), META_OFFSET_SECONDS, 2);
    stats_profile_key(k1b, sizeof(k1b), META_OFFSET_BOOKS, 1);
    assert(strcmp(k1, k2) != 0 && strcmp(k1, k1b) != 0);
    assert(stats_meta_set_int(t.stats, k1, 3600) == 0);
    assert(stats_meta_set_int(t.stats, k2, 7200) == 0);
    assert(stats_meta_int(t.stats, k1) == 3600);
    assert(stats_meta_int(t.stats, k2) == 7200);
    stats_profile_key(k2, sizeof(k2), META_OFFSET_SECONDS, 3);
    assert(stats_meta_int(t.stats, k2) == 0);
    tracker_close(&t);
    unlink(db_path);
}

/* Which profile is signed in: the `current` link names a directory, the
 * directory is a row of `profiles`. */
static void test_profile_active(void)
{
    const char *dir = "/tmp/bs_test_profiles_dir";
    const char *link = "/tmp/bs_test_profiles_dir/current";
    const char *exp_path = "/tmp/bs_test_prof_active.db";
    char cmd[256];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
    assert(system(cmd) == 0);
    assert(mkdir(dir, 0755) == 0);
    sqlite3 *exp = make_two_profile_explorer(exp_path);
    sqlite3_close(exp);
    setenv("POCKETBOOK_STATISTICS_PROFILE_LINK", link, 1);
    assert(strcmp(profile_link_path(), link) == 0);

    char name[64];
    /* The way the firmware makes it: an absolute path to the profile. */
    assert(symlink("/mnt/ext1/system/profiles/Elsa", link) == 0);
    assert(profile_active(exp_path, name, sizeof(name)) == 2);
    assert(strcmp(name, "Elsa") == 0);
    /* No name wanted. */
    assert(profile_active(exp_path, NULL, 0) == 2);

    unlink(link);
    assert(symlink("/mnt/ext1/system/profiles/Elsa/", link) == 0);
    assert(profile_active(exp_path, name, sizeof(name)) == 2);
    unlink(link);
    assert(symlink("../Clara", link) == 0);
    assert(profile_active(exp_path, name, sizeof(name)) == 3);
    assert(strcmp(name, "Clara") == 0);
    unlink(link);
    assert(symlink("/mnt/ext1/system/profiles/default", link) == 0);
    assert(profile_active(exp_path, name, sizeof(name)) == 1);
    /* Case alone is still the same person, and the name is the table's. */
    unlink(link);
    assert(symlink("/mnt/ext1/system/profiles/emilio", link) == 0);
    assert(profile_active(exp_path, name, sizeof(name)) == 4);
    assert(strcmp(name, "Emilio") == 0);

    /* Two names that differ only by case: the exact one is the one meant. */
    unlink(link);
    assert(symlink("/mnt/ext1/system/profiles/elsa", link) == 0);
    assert(profile_active(exp_path, name, sizeof(name)) == 5);
    unlink(link);
    assert(symlink("/mnt/ext1/system/profiles/ELSA", link) == 0);
    assert(profile_active(exp_path, name, sizeof(name)) == 2); /* none exact: first */

    /* A directory the table does not know is nobody, not the default. */
    unlink(link);
    assert(symlink("/mnt/ext1/system/profiles/Nobody", link) == 0);
    name[0] = 'x';
    assert(profile_active(exp_path, name, sizeof(name)) == PROFILE_UNKNOWN);
    assert(name[0] == '\0');

    /* The link is fine and the database cannot say who that is. */
    unlink(link);
    assert(symlink("/mnt/ext1/system/profiles/Elsa", link) == 0);
    assert(profile_active("/tmp/bs_test_prof_nonexistent.db", name, sizeof(name)) ==
           PROFILE_UNKNOWN);
    sqlite3 *bare;
    assert(sqlite3_open(exp_path, &bare) == SQLITE_OK);
    ex(bare, "DROP TABLE profiles;");
    sqlite3_close(bare);
    assert(profile_active(exp_path, name, sizeof(name)) == PROFILE_UNKNOWN);

    /* Something that is there but is not a link cannot be followed. */
    unlink(link);
    assert(mkdir(link, 0755) == 0);
    assert(profile_active(exp_path, name, sizeof(name)) == PROFILE_UNKNOWN);
    rmdir(link);

    /* No link at all: profiles are off, one user, the firmware's own id. */
    exp = make_two_profile_explorer(exp_path);
    sqlite3_close(exp);
    assert(profile_active(exp_path, name, sizeof(name)) == PROFILE_DEFAULT_ID);
    assert(strcmp(name, "default") == 0);
    assert(profile_active("/tmp/bs_test_prof_nonexistent.db", name, sizeof(name)) ==
           PROFILE_DEFAULT_ID);
    assert(strcmp(name, "default") == 0);

    /* On the device the link is the hidden one. */
    assert(strstr(PROFILES_CURRENT_LINK, "/profiles/.current") != NULL);

    unsetenv("POCKETBOOK_STATISTICS_PROFILE_LINK");
    assert(strcmp(profile_link_path(), PROFILES_CURRENT_LINK) == 0);
    snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
    assert(system(cmd) == 0);
    unlink(exp_path);
}

static long q1_path(const char *path, const char *sql)
{
    sqlite3 *db;
    assert(sqlite3_open(path, &db) == SQLITE_OK);
    long v = q1(db, sql);
    sqlite3_close(db);
    return v;
}

static void ex_path(const char *path, const char *sql)
{
    sqlite3 *db;
    assert(sqlite3_open(path, &db) == SQLITE_OK);
    ex(db, sql);
    sqlite3_close(db);
}

/* ---- migration from a database without profiles ------------------------- */

/* statistics.db exactly as 2.1.1 wrote it: no profile in any key. */
static void make_old_stats(const char *path, int with_late_columns)
{
    unlink(path);
    char bak[256];
    snprintf(bak, sizeof(bak), "%s.pre-profiles", path);
    unlink(bak);
    sqlite3 *db;
    assert(sqlite3_open(path, &db) == SQLITE_OK);
    ex(db, with_late_columns
               ? "CREATE TABLE sessions (book_id INTEGER NOT NULL,"
                 " start_time INTEGER NOT NULL, end_time INTEGER NOT NULL,"
                 " active_seconds INTEGER NOT NULL DEFAULT 0, pages_start INTEGER,"
                 " pages_end INTEGER, recovered INTEGER NOT NULL DEFAULT 0,"
                 " sleep_end INTEGER NOT NULL DEFAULT 0,"
                 " pages_read INTEGER NOT NULL DEFAULT 0,"
                 " PRIMARY KEY (book_id, start_time));"
               /* the first versions: neither of the two later columns */
               : "CREATE TABLE sessions (book_id INTEGER NOT NULL,"
                 " start_time INTEGER NOT NULL, end_time INTEGER NOT NULL,"
                 " active_seconds INTEGER NOT NULL DEFAULT 0, pages_start INTEGER,"
                 " pages_end INTEGER, recovered INTEGER NOT NULL DEFAULT 0,"
                 " PRIMARY KEY (book_id, start_time));");
    ex(db, "CREATE TABLE books (book_id INTEGER PRIMARY KEY, title TEXT,"
           " author TEXT, cover TEXT, cpage INTEGER, npage INTEGER,"
           " completed INTEGER, last_seen INTEGER);"
           "CREATE TABLE meta (key TEXT PRIMARY KEY, value INTEGER);");
    sqlite3_close(db);
}

static void fill_old_stats(const char *path, int with_late_columns)
{
    sqlite3 *db;
    assert(sqlite3_open(path, &db) == SQLITE_OK);
    const long t0 = today_noon() - 5 * 86400;
    char sql[512];
    /* Book 7 twice, book 8 once, book 9 once. */
    const long starts[] = {t0, t0 + 3000, t0 + 6000, t0 + 9000};
    const int books[] = {7, 7, 8, 9};
    for (int i = 0; i < 4; i++) {
        if (with_late_columns)
            snprintf(sql, sizeof(sql),
                     "INSERT INTO sessions VALUES (%d,%ld,%ld,600,1,11,0,5,10)",
                     books[i], starts[i], starts[i] + 600);
        else
            snprintf(sql, sizeof(sql),
                     "INSERT INTO sessions VALUES (%d,%ld,%ld,600,1,11,0)",
                     books[i], starts[i], starts[i] + 600);
        ex(db, sql);
    }
    ex(db, "INSERT INTO books VALUES (7,'Gemeinsam','A','c7',10,300,0,1),"
           " (8,'Nur Clara','B','c8',5,200,1,1), (9,'Unbekannt','C','c9',1,100,0,1);"
           "INSERT INTO meta VALUES ('tracking_since', 1000),"
           " ('manual_offset_seconds', 7200), ('manual_offset_books', 5);");
    sqlite3_close(db);
}

static void test_migrate_profiles(void)
{
    const char *db_path = "/tmp/bs_test_mig.db";
    const char *exp_path = "/tmp/bs_test_mig_explorer.db";
    char bak[256];
    snprintf(bak, sizeof(bak), "%s.pre-profiles", db_path);

    /* The library: book 7 was read by profiles 1 and 2, profile 2 more
     * recently; book 8 only by 3; book 9 is not in it at all. */
    sqlite3 *exp = make_two_profile_explorer(exp_path);
    ex(exp, "DELETE FROM books_settings;"
            "INSERT INTO books_settings VALUES (7,1,'p',0,0,300,1000,0);"
            "INSERT INTO books_settings VALUES (7,2,'p',0,0,300,5000,0);"
            "INSERT INTO books_settings VALUES (8,3,'p',0,0,300,2000,0);");
    sqlite3_close(exp);

    for (int late = 0; late <= 1; late++) {
        make_old_stats(db_path, late);
        fill_old_stats(db_path, late);

        tracker t;
        assert(tracker_init(&t, db_path, exp_path) == 0);

        /* Every old session has an owner: the book's newest reader, else 1. */
        assert(q1(t.stats, "SELECT COUNT(*) FROM sessions") == 4);
        assert(q1(t.stats, "SELECT COUNT(*) FROM sessions WHERE profile_id=2 AND book_id=7") == 2);
        assert(q1(t.stats, "SELECT COUNT(*) FROM sessions WHERE profile_id=3 AND book_id=8") == 1);
        assert(q1(t.stats, "SELECT COUNT(*) FROM sessions WHERE profile_id=1 AND book_id=9") == 1);
        assert(q1(t.stats, "SELECT COUNT(*) FROM sessions WHERE profile_id=0") == 0);
        /* Nothing else about a session changed. */
        assert(q1(t.stats, "SELECT SUM(active_seconds) FROM sessions") == 2400);
        assert(q1(t.stats, "SELECT SUM(pages_read) FROM sessions") == (late ? 40 : 0) ||
               late == 0);
        /* The books follow, one row per (profile, book). */
        assert(q1(t.stats, "SELECT COUNT(*) FROM books") == 3);
        assert(q1(t.stats, "SELECT completed FROM books WHERE profile_id=3 AND book_id=8") == 1);
        /* The hand-set totals went to the profile with most of the reading. */
        assert(q1(t.stats, "SELECT value FROM meta WHERE key='manual_offset_seconds.p2'") == 7200);
        assert(q1(t.stats, "SELECT value FROM meta WHERE key='manual_offset_books.p2'") == 5);
        assert(q1(t.stats, "SELECT COUNT(*) FROM meta WHERE key LIKE 'manual_offset_%' AND key NOT LIKE '%.p%'") == 0);
        assert(q1(t.stats, "SELECT value FROM meta WHERE key='tracking_since'") == 1000);
        /* The old tables are gone, and the aggregates see the new ones. */
        assert(q1(t.stats, "SELECT COUNT(*) FROM sqlite_master WHERE name LIKE '%\\_old' ESCAPE '\\'") == 0);
        overall_stats o;
        assert(stats_overall(t.stats, 2, &o) == 0);
        assert(o.total_hours > 1199 / 3600.0 && o.total_hours < 1201 / 3600.0);
        assert(stats_overall(t.stats, 4, &o) == 0 && o.total_hours == 0);

        /* A copy of the old file was kept, and it is the old shape. */
        sqlite3 *b;
        assert(sqlite3_open(bak, &b) == SQLITE_OK);
        assert(q1(b, "SELECT COUNT(*) FROM sessions") == 4);
        assert(q1(b, "SELECT COUNT(*) FROM pragma_table_info('sessions') WHERE name='profile_id'") == 0);
        sqlite3_close(b);

        /* Doing it again changes nothing, and does not touch the copy. */
        tracker_close(&t);
        long before = q1_path(db_path, "SELECT COUNT(*) FROM sessions");
        ex_path(db_path, "UPDATE sessions SET active_seconds = 1 WHERE book_id = 9");
        assert(tracker_init(&t, db_path, exp_path) == 0);
        assert(q1(t.stats, "SELECT COUNT(*) FROM sessions") == before);
        assert(q1(t.stats, "SELECT active_seconds FROM sessions WHERE book_id = 9") == 1);
        assert(sqlite3_open(bak, &b) == SQLITE_OK);
        assert(q1(b, "SELECT active_seconds FROM sessions WHERE book_id = 9") == 600);
        sqlite3_close(b);
        tracker_close(&t);
    }

    /* No library to ask (the app was started without one): all of it is
     * profile 1's, which is what a reader with a single user has. */
    make_old_stats(db_path, 1);
    fill_old_stats(db_path, 1);
    tracker t;
    assert(tracker_init(&t, db_path, "") == 0);
    assert(q1(t.stats, "SELECT COUNT(*) FROM sessions WHERE profile_id=1") == 4);
    assert(q1(t.stats, "SELECT value FROM meta WHERE key='manual_offset_seconds.p1'") == 7200);
    tracker_close(&t);

    unlink(db_path);
    unlink(bak);
    unlink(exp_path);
}

/* A session says when it began, and the library says when each profile opened
 * the book: where the two are the same second, that profile read it. This is
 * what happens to a book opened before profiles existed (it stays with profile
 * 1) and then read again by someone else: the book's newest reader must not
 * get the old session. Sessions that match no profile follow the newest. */
static void test_migrate_profiles_by_opentime(void)
{
    const char *db_path = "/tmp/bs_test_mig_open.db";
    const char *exp_path = "/tmp/bs_test_mig_open_explorer.db";
    char bak[256], sql[512];
    snprintf(bak, sizeof(bak), "%s.pre-profiles", db_path);
    const long t0 = today_noon() - 5 * 86400;

    /* fill_old_stats: book 7 at t0 and t0+3000, book 8 at t0+6000, book 9 at
     * t0+9000. Book 7 was opened by profile 1 at t0, then by profile 2 at
     * t0+3000 (newest); profile 3 has a row for it that was never opened. Book 8 was opened by profile 1 at t0+6000, and later
     * by profile 3 (newest). Book 9 is in no library row. */
    sqlite3 *exp = make_two_profile_explorer(exp_path);
    ex(exp, "DELETE FROM books_settings;");
    snprintf(sql, sizeof(sql),
             "INSERT INTO books_settings VALUES (7,1,'p',0,0,300,%ld,0);"
             "INSERT INTO books_settings VALUES (7,2,'p',0,0,300,%ld,0);"
             "INSERT INTO books_settings VALUES (8,1,'p',0,0,300,%ld,0);"
             "INSERT INTO books_settings VALUES (8,3,'p',0,0,300,%ld,0);"
             /* the same second in two profiles: the lower one */
             "INSERT INTO books_settings VALUES (8,2,'p',0,0,300,%ld,0);"
             /* a row a new profile gets: never opened */
             "INSERT INTO books_settings VALUES (7,3,'p',0,0,300,0,0);",
             t0, t0 + 3000, t0 + 6000, t0 + 90000, t0 + 6000);
    ex(exp, sql);
    sqlite3_close(exp);

    make_old_stats(db_path, 1);
    fill_old_stats(db_path, 1);
    /* One more of book 7 that matches nobody: it goes with the newest reader. */
    snprintf(sql, sizeof(sql),
             "INSERT INTO sessions VALUES (7,%ld,%ld,600,1,11,0,5,10)",
             t0 + 4000, t0 + 4600);
    ex_path(db_path, sql);
    /* And one of book 8 before all of its opens but the newest: near, not equal. */
    snprintf(sql, sizeof(sql),
             "INSERT INTO sessions VALUES (8,%ld,%ld,600,1,11,0,5,10)",
             t0 + 5000, t0 + 5600);
    ex_path(db_path, sql);

    tracker t;
    assert(tracker_init(&t, db_path, exp_path) == 0);
    assert(q1(t.stats, "SELECT COUNT(*) FROM sessions") == 6);
    snprintf(sql, sizeof(sql),
             "SELECT profile_id FROM sessions WHERE book_id=8 AND start_time=%ld",
             t0 + 5000);
    assert(q1(t.stats, sql) == 3);                       /* newest, not nearest */
    snprintf(sql, sizeof(sql),
             "SELECT profile_id FROM sessions WHERE book_id=7 AND start_time=%ld", t0);
    assert(q1(t.stats, sql) == 1);                       /* before profiles */
    snprintf(sql, sizeof(sql),
             "SELECT profile_id FROM sessions WHERE book_id=7 AND start_time=%ld",
             t0 + 3000);
    assert(q1(t.stats, sql) == 2);
    snprintf(sql, sizeof(sql),
             "SELECT profile_id FROM sessions WHERE book_id=8 AND start_time=%ld",
             t0 + 6000);
    assert(q1(t.stats, sql) == 1);                       /* not the newest, 3 */
    snprintf(sql, sizeof(sql),
             "SELECT profile_id FROM sessions WHERE book_id=7 AND start_time=%ld",
             t0 + 4000);
    assert(q1(t.stats, sql) == 2);                       /* no match: newest */
    assert(q1(t.stats, "SELECT profile_id FROM sessions WHERE book_id=9") == 1);
    tracker_close(&t);

    unlink(db_path);
    unlink(bak);
    unlink(exp_path);
}

/* The copy of the old file is the first one made and stays so: a second
 * attempt (after a failure, say) must not replace it with a later state. */
static void test_migrate_profiles_keeps_first_backup(void)
{
    const char *db_path = "/tmp/bs_test_mig_keep.db";
    char bak[256];
    make_old_stats(db_path, 1);
    snprintf(bak, sizeof(bak), "%s.pre-profiles", db_path);
    /* A copy from an earlier attempt: old shape, one session. */
    make_old_stats(bak, 1);
    ex_path(bak, "INSERT INTO sessions VALUES (1,100,200,10,1,2,0,0,0)");
    fill_old_stats(db_path, 1); /* four sessions */

    tracker t;
    assert(tracker_init(&t, db_path, "") == 0);
    assert(q1(t.stats, "SELECT COUNT(*) FROM sessions") == 4);
    tracker_close(&t);
    assert(q1_path(bak, "SELECT COUNT(*) FROM sessions") == 1);

    unlink(db_path);
    unlink(bak);
}

/* A migration that cannot finish leaves the file as it was found, and says so
 * by failing; a later start, once whatever was in the way is gone, does it. */
static void test_migrate_profiles_rolls_back(void)
{
    const char *db_path = "/tmp/bs_test_mig_fail.db";
    make_old_stats(db_path, 1);
    fill_old_stats(db_path, 1);
    /* Something already called sessions_old: the rename cannot happen. */
    ex_path(db_path, "CREATE TABLE sessions_old (x INTEGER)");

    tracker t;
    assert(tracker_init(&t, db_path, "") != 0);
    tracker_close(&t);

    sqlite3 *db;
    assert(sqlite3_open(db_path, &db) == SQLITE_OK);
    assert(q1(db, "SELECT COUNT(*) FROM sessions") == 4);
    assert(q1(db, "SELECT COUNT(*) FROM pragma_table_info('sessions') WHERE name='profile_id'") == 0);
    assert(q1(db, "SELECT COUNT(*) FROM meta WHERE key='manual_offset_seconds'") == 1);
    sqlite3_close(db);

    ex_path(db_path, "DROP TABLE sessions_old");
    assert(tracker_init(&t, db_path, "") == 0);
    assert(q1(t.stats, "SELECT COUNT(*) FROM sessions WHERE profile_id=1") == 4);
    tracker_close(&t);

    char bak[256];
    snprintf(bak, sizeof(bak), "%s.pre-profiles", db_path);
    unlink(db_path);
    unlink(bak);
}

/* The daemon and the app both open the file, and both arrive at the migration.
 * Whichever is second waits and finds it done. */
static void test_migrate_profiles_two_processes(void)
{
    const char *db_path = "/tmp/bs_test_mig_race.db";
    make_old_stats(db_path, 1);
    sqlite3 *db;
    assert(sqlite3_open(db_path, &db) == SQLITE_OK);
    ex(db, "BEGIN");
    for (int i = 0; i < 400; i++) {
        char sql[200];
        snprintf(sql, sizeof(sql),
                 "INSERT INTO sessions VALUES (%d,%d,%d,60,1,2,0,0,1)", 7 + i % 5,
                 1000 + i * 100, 1060 + i * 100);
        ex(db, sql);
    }
    ex(db, "COMMIT");
    sqlite3_close(db);

    pid_t kids[3];
    for (int i = 0; i < 3; i++) {
        kids[i] = start_child("--init", db_path);
    }
    for (int i = 0; i < 3; i++) {
        int status = 0;
        assert(waitpid(kids[i], &status, 0) == kids[i]);
        assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }
    assert(sqlite3_open(db_path, &db) == SQLITE_OK);
    assert(q1(db, "SELECT COUNT(*) FROM sessions") == 400);
    assert(q1(db, "SELECT COUNT(*) FROM sessions WHERE profile_id=1") == 400);
    sqlite3_close(db);

    char bak[256];
    snprintf(bak, sizeof(bak), "%s.pre-profiles", db_path);
    unlink(db_path);
    unlink(bak);
}

/* A firmware from before profiles has no profileid column at all: the reading
 * is still tracked, for the one user there is. */
static void test_firmware_without_profiles(void)
{
    const char *exp_path = "/tmp/bs_test_noprof_explorer.db";
    const char *db_path = "/tmp/bs_test_noprof.db";
    unlink(exp_path);
    unlink(db_path);
    sqlite3 *exp;
    assert(sqlite3_open(exp_path, &exp) == SQLITE_OK);
    ex(exp, "CREATE TABLE books_impl (id INTEGER PRIMARY KEY, title TEXT, author TEXT);"
            "CREATE TABLE files (book_id INTEGER, storageid INTEGER, fast_hash BLOB);"
            "CREATE TABLE books_fast_hashes (fast_hash BLOB PRIMARY KEY, book_id INTEGER);"
            "CREATE TABLE books_settings (bookid INTEGER, position TEXT,"
            " position_ts INTEGER, cpage INTEGER, npage INTEGER,"
            " opentime INTEGER, completed INTEGER);"
            "INSERT INTO books_impl VALUES (3,'Altbuch','Autorin');"
            "INSERT INTO books_fast_hashes VALUES (x'aabb',3);"
            "INSERT INTO books_settings VALUES (3,'p',2000,5,200,1900,0);");

    pb_state s;
    assert(tracker_read_state(exp_path, &s) == 0);
    assert(s.bookid == 3 && s.profileid == 1);
    assert(tracker_read_state_for(exp_path, 1, &s) == 0 && s.bookid == 3);
    assert(tracker_read_state_for(exp_path, 2, &s) == 1); /* nobody else */

    tracker t;
    assert(tracker_init(&t, db_path, exp_path) == 0);
    assert(tracker_recover(&t) >= 0);
    s.profileid = 1;
    tracker_close(&t);

    sqlite3_close(exp);
    unlink(exp_path);
    unlink(db_path);
}

static long seconds_on(sqlite3 *db, int days_ago)
{
    char sql[256];
    snprintf(sql, sizeof(sql),
             "SELECT IFNULL(SUM(active_seconds),0) FROM sessions"
             " WHERE date(end_time,'unixepoch','localtime')"
             " = date('now','localtime','-%d days')", days_ago);
    return q1(db, sql);
}

/* Local midnight that many days ago. mktime() does the arithmetic, so a clock
 * change in between does not move it. */
static long midnight_ago(int days)
{
    time_t now = time(NULL);
    struct tm lt;
    localtime_r(&now, &lt);
    lt.tm_mday -= days;
    lt.tm_hour = lt.tm_min = lt.tm_sec = 0;
    lt.tm_isdst = -1;
    return (long)mktime(&lt);
}

/* One look at the library through a fresh tracker, as catchUp() does it. */
static void look(const char *db_path)
{
    tracker t;
    pb_state s;
    assert(tracker_init(&t, db_path, EXP_DB) == 0);
    set_since(t.stats, "0");
    assert(tracker_read_state(EXP_DB, &s) == 0);
    tracker_observe(&t, &s);
    tracker_close(&t);
}

/* A book left open for days: the evening that crosses midnight must not carry
 * the evenings before it along. */
static void test_open_for_days(sqlite3 *exp)
{
    const char *db_path = "/tmp/bs_test_days.db";
    unlink(db_path);
    set_other_open(exp, 0);
    const long d3 = midnight_ago(3), d1 = midnight_ago(1);
    const long open = d3 + 20 * 3600;

    set_state(exp, open, open, 10);
    look(db_path);
    set_state(exp, open, open + 3600, 40);
    look(db_path);
    /* Two days later, 23:50 to 00:10: four pages buy twenty minutes. */
    set_state(exp, open, d1 + 600, 44);
    look(db_path);

    sqlite3 *db;
    assert(sqlite3_open(db_path, &db) == SQLITE_OK);
    assert(seconds_on(db, 3) == 3600);
    assert(seconds_on(db, 2) == 600);
    assert(seconds_on(db, 1) == 600);
    assert(q1(db, "SELECT SUM(pages_read) FROM sessions") == 34);
    /* Seen again, it is worth nothing more; read on, it continues today's row. */
    sqlite3_close(db);
    look(db_path);
    set_state(exp, open, d1 + 900, 45);
    look(db_path);
    assert(sqlite3_open(db_path, &db) == SQLITE_OK);
    assert(seconds_on(db, 3) == 3600);
    assert(seconds_on(db, 2) == 600);
    assert(seconds_on(db, 1) == 900);
    sqlite3_close(db);
    unlink(db_path);
}

/* A session first seen after midnight is one row starting the evening before.
 * Recovery must not add the part after midnight a second time. */
static void test_recover_leaves_measured_alone(sqlite3 *exp)
{
    const char *db_path = "/tmp/bs_test_rec_twice.db";
    unlink(db_path);
    set_other_open(exp, 0);
    const long m = midnight_ago(1);
    set_state(exp, m - 600, m - 600, 10);
    look(db_path);
    set_state(exp, m - 300, m + 2400, 13); /* three pages: 900 s, all after midnight */
    look(db_path);

    set_other_open(exp, m + 7200);
    tracker t;
    assert(tracker_init(&t, db_path, EXP_DB) == 0);
    assert(q1(t.stats, "SELECT SUM(active_seconds) FROM sessions") == 900);
    tracker_recover(&t);
    assert(q1(t.stats, "SELECT SUM(active_seconds) FROM sessions") == 900);
    assert(q1(t.stats, "SELECT COUNT(*) FROM sessions WHERE recovered=1") == 0);
    tracker_close(&t);
    set_other_open(exp, 0);
    unlink(db_path);
}

/* The firmware saves a book's position as it is closed. If another book is open
 * by the next look, that save is still owed to the first one. `fresh` is
 * catchUp(), which remembers nothing; otherwise it is the daemon. */
static void test_switch_books(sqlite3 *exp, int fresh)
{
    const char *db_path = "/tmp/bs_test_switch.db";
    unlink(db_path);
    set_other_open(exp, 0);
    const long t0 = midnight_ago(1) + 12 * 3600;
    tracker t;
    pb_state s;
    assert(tracker_init(&t, db_path, EXP_DB) == 0);
    set_state(exp, t0, t0, 10);
    assert(tracker_read_state(EXP_DB, &s) == 0);
    assert(tracker_observe(&t, &s) == 1);

    set_state(exp, t0, t0 + 2400, 40);
    set_other_open(exp, t0 + 2410);
    if (fresh) {
        tracker_close(&t);
        assert(tracker_init(&t, db_path, EXP_DB) == 0);
    }
    assert(tracker_read_state(EXP_DB, &s) == 0);
    assert(s.bookid == 8);
    assert(tracker_observe(&t, &s) == 1);
    assert(q1(t.stats, "SELECT SUM(active_seconds) FROM sessions WHERE book_id=7") == 2400);
    assert(q1(t.stats, "SELECT SUM(pages_read) FROM sessions WHERE book_id=7") == 30);
    assert(q1(t.stats, "SELECT COUNT(*) FROM sessions WHERE book_id=8") == 1);

    /* Once: neither the next poll nor a second tracker pays it again. */
    tracker_observe(&t, &s);
    tracker_close(&t);
    look(db_path);
    assert(tracker_init(&t, db_path, EXP_DB) == 0);
    assert(q1(t.stats, "SELECT SUM(active_seconds) FROM sessions WHERE book_id=7") == 2400);

    /* And the book switched to is measured as ever. */
    ex(exp, "UPDATE books_settings SET position_ts=position_ts+600, cpage=6 WHERE bookid=8");
    assert(tracker_read_state(EXP_DB, &s) == 0);
    assert(tracker_observe(&t, &s) == 2);
    assert(q1(t.stats, "SELECT SUM(active_seconds) FROM sessions WHERE book_id=8") == 601);
    tracker_close(&t);
    set_other_open(exp, 0);
    unlink(db_path);
}

/* Read with nothing running, then left for another book: at its start the daemon
 * estimates that session, capped, and looking back at it afterwards must not add
 * the part the cap cut off. */
static void test_switch_after_recovery(sqlite3 *exp)
{
    const char *db_path = "/tmp/bs_test_switch_rec.db";
    unlink(db_path);
    set_other_open(exp, 0);
    const long m = midnight_ago(1);
    set_state(exp, m - 40000, m - 40000, 10);
    look(db_path);
    /* 22:00 to 00:30, a hundred pages. */
    set_state(exp, m - 7200, m + 1800, 110);
    set_other_open(exp, m + 1900);

    tracker t;
    pb_state s;
    assert(tracker_init(&t, db_path, EXP_DB) == 0);
    tracker_recover(&t);
    assert(q1(t.stats, "SELECT SUM(active_seconds) FROM sessions WHERE book_id=7")
           == RECOVERED_CAP_SECONDS);
    assert(tracker_read_state(EXP_DB, &s) == 0);
    tracker_observe(&t, &s);
    assert(q1(t.stats, "SELECT SUM(active_seconds) FROM sessions WHERE book_id=7")
           == RECOVERED_CAP_SECONDS);
    tracker_close(&t);
    set_other_open(exp, 0);
    unlink(db_path);
}

/* A session read with nothing running is estimated at daemon start. Reopening the
 * book later must not pay for the same stretch as the end of the session before. */
static void test_reopen_after_recovery(sqlite3 *exp)
{
    const char *db_path = "/tmp/bs_test_reopen_rec.db";
    unlink(db_path);
    set_other_open(exp, 0);
    const long t0 = midnight_ago(1) + 6 * 3600;
    set_state(exp, t0, t0, 10);
    look(db_path);
    set_state(exp, t0, t0 + 1200, 20);
    look(db_path); /* measured: 1200 s */
    set_state(exp, t0 + 20000, t0 + 21800, 30); /* half an hour nobody watched */
    set_other_open(exp, t0 + 21900);

    tracker t;
    assert(tracker_init(&t, db_path, EXP_DB) == 0);
    tracker_recover(&t);
    tracker_close(&t);
    set_other_open(exp, 0);
    set_state(exp, t0 + 40000, t0 + 21800, 30); /* reopened where it was left */
    look(db_path);

    assert(tracker_init(&t, db_path, EXP_DB) == 0);
    assert(q1(t.stats, "SELECT SUM(active_seconds) FROM sessions") == 1200 + 1800);
    tracker_close(&t);
    unlink(db_path);
}

/* The same between two users: the save belongs to the profile that left. */
static void test_switch_profiles(void)
{
    const char *exp_path = "/tmp/bs_test_switch_prof_explorer.db";
    const char *db_path = "/tmp/bs_test_switch_prof.db";
    unlink(db_path);
    sqlite3 *exp = make_two_profile_explorer(exp_path);
    const long t0 = midnight_ago(1) + 12 * 3600;
    char sql[512];
    ex(exp, "DELETE FROM books_settings;");
    snprintf(sql, sizeof(sql),
             "INSERT INTO books_settings VALUES (7,1,'p',%ld,10,300,%ld,0);", t0, t0);
    ex(exp, sql);
    tracker t;
    pb_state s;
    assert(tracker_init(&t, db_path, exp_path) == 0);
    assert(tracker_read_state(exp_path, &s) == 0);
    assert(tracker_observe(&t, &s) == 1);

    /* Profile 1 reads on for 20 minutes; then profile 2 opens the same book. */
    snprintf(sql, sizeof(sql),
             "UPDATE books_settings SET position_ts=%ld, cpage=20;"
             "INSERT INTO books_settings VALUES (7,2,'p',%ld,100,300,%ld,0);",
             t0 + 1200, t0 + 1300, t0 + 1300);
    ex(exp, sql);
    assert(tracker_read_state(exp_path, &s) == 0);
    assert(s.profileid == 2);
    assert(tracker_observe(&t, &s) == 1);
    assert(q1(t.stats, "SELECT SUM(active_seconds) FROM sessions WHERE profile_id=1") == 1200);
    assert(q1(t.stats, "SELECT SUM(active_seconds) FROM sessions WHERE profile_id=2") == 0);
    tracker_close(&t);
    sqlite3_close(exp);
    unlink(exp_path);
    unlink(db_path);
}

/* Early versions wrote rows that end before they start. Holding a row to the
 * wall clock it spans must not make its time negative. */
static void test_rows_that_end_early(void)
{
    const char *db_path = "/tmp/bs_test_negative.db";
    unlink(db_path);
    tracker t;
    assert(tracker_init(&t, db_path, EXP_DB) == 0);
    ex(t.stats, "INSERT INTO sessions (profile_id,book_id,start_time,end_time,active_seconds)"
                " VALUES (1,7,90000,10000,0),"     /* as they were written */
                "        (1,7,95000,10000,-85000),"/* as the clamp left them */
                "        (1,7,1000,2000,5000),"    /* billed twice: still clamped */
                "        (1,7,3000,3599,600)");    /* the second a midnight split keeps */
    tracker_close(&t);
    assert(tracker_init(&t, db_path, EXP_DB) == 0);
    assert(q1(t.stats, "SELECT active_seconds FROM sessions WHERE start_time=90000") == 0);
    assert(q1(t.stats, "SELECT active_seconds FROM sessions WHERE start_time=95000") == 0);
    assert(q1(t.stats, "SELECT active_seconds FROM sessions WHERE start_time=1000") == 1000);
    assert(q1(t.stats, "SELECT active_seconds FROM sessions WHERE start_time=3000") == 600);
    tracker_close(&t);
    unlink(db_path);
}

/* A library that is busy during the one-time migration must not be read as a
 * library that knows no owners: every session would go to profile 1 for good. */
static void test_migrate_profiles_library_busy(void)
{
    const char *exp_path = "/tmp/bs_test_mig_busy_explorer.db";
    const char *db_path = "/tmp/bs_test_mig_busy.db";
    char bak[256];
    snprintf(bak, sizeof(bak), "%s.pre-profiles", db_path);
    unlink(bak);
    sqlite3 *exp = make_two_profile_explorer(exp_path);
    ex(exp, "DELETE FROM books_settings;"
            "INSERT INTO books_settings VALUES (7,2,'p',2000,5,300,1000,0);");
    make_old_stats(db_path, 1);
    ex_path(db_path, "INSERT INTO sessions VALUES (7,1000,2000,600,1,5,0,0,4)");

    ex(exp, "BEGIN EXCLUSIVE");
    tracker t;
    assert(tracker_init(&t, db_path, exp_path) != 0);
    ex(exp, "COMMIT");
    assert(tracker_init(&t, db_path, exp_path) == 0);
    assert(q1(t.stats, "SELECT profile_id FROM sessions WHERE book_id=7") == 2);
    tracker_close(&t);
    sqlite3_close(exp);
    unlink(exp_path);
    unlink(db_path);
    unlink(bak);
}

static int open_descriptors(void)
{
    int n = 0;
    for (int fd = 0; fd < 256; fd++)
        n += lseek(fd, 0, SEEK_CUR) != -1;
    return n;
}

/* catchUp() runs once a minute and walks away from a tracker that failed to
 * start, so the failure has to close what it opened. */
static void test_failed_init_closes(void)
{
    const char *db_path = "/tmp/bs_test_leak.db";
    make_old_stats(db_path, 1);
    ex_path(db_path, "CREATE TABLE sessions_old (x INTEGER)");
    const int before = open_descriptors();
    for (int i = 0; i < 3; i++) {
        tracker t;
        assert(tracker_init(&t, db_path, "") != 0);
        assert(t.stats == NULL);
    }
    assert(open_descriptors() == before);
    char bak[256];
    snprintf(bak, sizeof(bak), "%s.pre-profiles", db_path);
    unlink(db_path);
    unlink(bak);
}

/* A daemon that stops removes its own pidfile, not one a second daemon has
 * written since: without it, a third would be started beside the second. */
static void test_daemon_leaves_a_foreign_pidfile(void)
{
    setenv("POCKETBOOK_STATISTICS_PIDFILE", TEST_PIDFILE, 1);
    setenv("POCKETBOOK_STATISTICS_DB", "/tmp/bs_test_pid.db", 1);
    setenv("POCKETBOOK_STATISTICS_EXPLORER_DB", EXP_DB, 1);
    for (int foreign = 0; foreign < 2; foreign++) {
        unlink(TEST_PIDFILE);
        const pid_t child = start_child("--daemon", "");
        /* Past daemon_note_start() the signal handlers are in place. */
        int up = 0;
        for (int i = 0; i < 200 && !up; i++) {
            usleep(50 * 1000);
            sqlite3 *db = NULL;
            if (sqlite3_open_v2("/tmp/bs_test_pid.db", &db, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK)
                up = q1_or(db, "SELECT value FROM meta WHERE key='" META_DAEMON_STARTED "'", 0) > 0;
            sqlite3_close(db);
        }
        assert(up);
        if (foreign)
            write_pidfile_text("4242\n");
        kill(child, SIGTERM);
        int status = 0;
        assert(waitpid(child, &status, 0) == child);
        assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
        assert((access(TEST_PIDFILE, F_OK) == 0) == foreign);
        unlink("/tmp/bs_test_pid.db");
    }
    unlink(TEST_PIDFILE);
    unsetenv("POCKETBOOK_STATISTICS_PIDFILE");
    unsetenv("POCKETBOOK_STATISTICS_DB");
    unsetenv("POCKETBOOK_STATISTICS_EXPLORER_DB");
}

/* A session dated ahead of today — the clock was wrong once — is not a gap. */
static void test_streak_ignores_the_future(void)
{
    const char *db_path = "/tmp/bs_test_future.db";
    unlink(db_path);
    tracker t;
    assert(tracker_init(&t, db_path, EXP_DB) == 0);
    set_since(t.stats, "0");
    char sql[256];
    for (int ago = -30; ago <= 2; ago += ago < 0 ? 30 : 1) {
        const long day = midnight_ago(ago);
        snprintf(sql, sizeof(sql),
                 "INSERT INTO sessions (profile_id,book_id,start_time,end_time,active_seconds)"
                 " VALUES (1,7,%ld,%ld,600)", day, day + 600);
        ex(t.stats, sql);
    }
    assert(stats_streak_days(t.stats, 1) == 3);
    tracker_close(&t);
    unlink(db_path);
}

int main(int argc, char **argv)
{
    self_path = argv[0];
    if (argc == 3)
        return child_main(argv[1], argv[2]);

    /* Fixed zone: the day-boundary logic is local-time based. */
    setenv("TZ", "Europe/Berlin", 1);
    tzset();
    avoid_midnight();

    sqlite3 *exp = make_explorer();
    unlink(ST_DB);

    tracker t;
    assert(tracker_init(&t, ST_DB, EXP_DB) == 0);

    /* read_state returns the book incl. metadata + cover hash */
    pb_state s;
    assert(tracker_read_state(EXP_DB, &s) == 0);
    assert(s.bookid == 7 && s.opentime == 1000 && s.cpage == 10);
    assert(strcmp(s.title, "Testbuch") == 0);
    assert(strcmp(s.cover, "aabb") == 0);

    /* The cover key must outlive the file: a finished book is usually deleted,
     * and the key is all that can still find a thumbnail for it. */
    ex(exp, "DELETE FROM files WHERE book_id = 7");
    pb_state deleted;
    assert(tracker_read_state(EXP_DB, &deleted) == 0);
    assert(strcmp(deleted.cover, "aabb") == 0);
    ex(exp, "INSERT INTO files VALUES (7,1,x'aabb')");

    /* New session observed: active = pos-open (0 here), pages_start = cpage */
    assert(tracker_observe(&t, &s) == 1);
    assert(q1(t.stats, "SELECT COUNT(*) FROM sessions") == 1);
    assert(q1(t.stats, "SELECT active_seconds FROM sessions") == 0);
    assert(q1(t.stats, "SELECT pages_start FROM sessions") == 10);

    /* Page turn after 60s: active += 60 */
    set_state(exp, 1000, 1060, 12);
    assert(tracker_read_state(EXP_DB, &s) == 0);
    assert(tracker_observe(&t, &s) == 2);
    assert(q1(t.stats, "SELECT active_seconds FROM sessions") == 60);
    assert(q1(t.stats, "SELECT pages_end FROM sessions") == 12);

    /* 1h standby, then a single page turn: one page is all the evidence there
     * is, so the gap is worth one page and no more. */
    set_state(exp, 1000, 1060 + 3600, 13);
    assert(tracker_read_state(EXP_DB, &s) == 0);
    tracker_observe(&t, &s);
    assert(q1(t.stats, "SELECT active_seconds FROM sessions") == 60 + SECONDS_PER_PAGE_CAP);
    assert(q1(t.stats, "SELECT end_time FROM sessions") == 4660);

    /* No new position_ts -> nothing happens */
    assert(tracker_observe(&t, &s) == 0);
    assert(q1(t.stats, "SELECT active_seconds FROM sessions") == 60 + SECONDS_PER_PAGE_CAP);

    /* New open = new session; pages_start = pages_end of the old one */
    set_state(exp, 9000, 9005, 14);
    assert(tracker_read_state(EXP_DB, &s) == 0);
    assert(tracker_observe(&t, &s) == 1);
    assert(q1(t.stats, "SELECT COUNT(*) FROM sessions") == 2);
    assert(q1(t.stats, "SELECT pages_start FROM sessions WHERE start_time=9000") == 13);
    assert(q1(t.stats, "SELECT active_seconds FROM sessions WHERE start_time=9000") == 5);

    /* Reopened where it was left: the firmware stamps opentime now but keeps
     * the older position_ts, so the open — not that stale timestamp — starts
     * the clock. Otherwise the row ends before it begins and the next page
     * turn is measured from hours ago, landing as a capped ten minutes. */
    tracker_close(&t);
    assert(tracker_init(&t, ST_DB, EXP_DB) == 0);
    set_state(exp, 30000, 25000, 50);       /* position_ts 5000 s before open */
    assert(tracker_read_state(EXP_DB, &s) == 0);
    assert(tracker_observe(&t, &s) == 1);
    assert(q1(t.stats, "SELECT end_time FROM sessions WHERE start_time=30000") == 30000);
    assert(q1(t.stats, "SELECT active_seconds FROM sessions WHERE start_time=30000") == 0);
    set_state(exp, 30000, 30090, 52);       /* first page turn, 90 s in */
    assert(tracker_read_state(EXP_DB, &s) == 0);
    assert(tracker_observe(&t, &s) == 2);
    assert(q1(t.stats, "SELECT active_seconds FROM sessions WHERE start_time=30000") == 90);

    /* Recovery: session created without a daemon, backfilled + dedupe. Book 8
     * is opened afterwards, so book 7's session is over and is a candidate —
     * the one still open is the daemon's to measure, not to reconstruct. */
    tracker_close(&t);
    set_state(exp, 20000, 20000 + 1200, 40);
    set_other_open(exp, 60000);
    assert(tracker_init(&t, ST_DB, EXP_DB) == 0);
    assert(tracker_recover(&t) >= 1);
    assert(q1(t.stats, "SELECT COUNT(*) FROM sessions") == 4);
    assert(q1(t.stats, "SELECT active_seconds FROM sessions WHERE start_time=20000") == 1200);
    assert(q1(t.stats, "SELECT recovered FROM sessions WHERE start_time=20000") == 1);
    /* Recovered = estimate: no pages_start, so it cannot skew pages/minute */
    assert(q1(t.stats, "SELECT pages_start IS NULL FROM sessions WHERE start_time=20000") == 1);
    tracker_recover(&t); /* idempotent */
    assert(q1(t.stats, "SELECT COUNT(*) FROM sessions") == 4);

    /* Recovery cap against huge spans. Ten hours from 50000 crosses local
     * midnight, so the capped estimate is split across the two days it covers:
     * the cap bounds the reconstruction, not each row it lands in. */
    set_state(exp, 50000, 50000 + 10 * 3600, 60);
    tracker_recover(&t);
    assert(q1(t.stats, "SELECT SUM(active_seconds) FROM sessions"
                       " WHERE recovered=1 AND start_time>=50000") ==
           RECOVERED_CAP_SECONDS);
    assert(q1(t.stats, "SELECT COUNT(DISTINCT date(end_time,'unixepoch','localtime'))"
                       " FROM sessions WHERE recovered=1 AND start_time>=50000") == 2);
    /* The tail row starts at that midnight, which the live-session scenario
     * further down reuses; drop it so the two do not share a primary key. */
    ex(t.stats, "DELETE FROM sessions WHERE recovered=1 AND start_time>50000");

    /* Rows written by older versions get retrofitted on open */
    ex(t.stats, "UPDATE sessions SET active_seconds=6*3600, pages_start=5"
                " WHERE start_time=50000");
    tracker_close(&t);
    assert(tracker_init(&t, ST_DB, EXP_DB) == 0);
    assert(q1(t.stats, "SELECT active_seconds FROM sessions WHERE start_time=50000") ==
           RECOVERED_CAP_SECONDS);
    assert(q1(t.stats, "SELECT pages_start IS NULL FROM sessions WHERE start_time=50000") == 1);

    /* The session that is open right now is the daemon's to measure: the shim
     * starts it seconds after a book is opened, and stamping that session as a
     * reconstruction dropped the whole evening from every average. */
    set_other_open(exp, 0);
    set_state(exp, 70000, 70000 + 600, 70);
    const int before_live = (int)q1(t.stats, "SELECT COUNT(*) FROM sessions");
    tracker_recover(&t);
    assert(q1(t.stats, "SELECT COUNT(*) FROM sessions") == before_live);
    assert(tracker_read_state(EXP_DB, &s) == 0);
    assert(tracker_observe(&t, &s) == 1);
    assert(q1(t.stats, "SELECT recovered FROM sessions WHERE start_time=70000") == 0);
    assert(q1(t.stats, "SELECT active_seconds FROM sessions WHERE start_time=70000") == 600);

    /* Session across local midnight is split so both days get their time */
    set_state(exp, 82500, 82500, 20); /* 1970-01-01 23:55 CET */
    assert(tracker_read_state(EXP_DB, &s) == 0);
    assert(tracker_observe(&t, &s) == 1);
    set_state(exp, 82500, 82900, 22); /* 1970-01-02 00:01:40 CET */
    assert(tracker_read_state(EXP_DB, &s) == 0);
    assert(tracker_observe(&t, &s) == 2);
    assert(q1(t.stats, "SELECT active_seconds FROM sessions WHERE start_time=82500") == 300);
    assert(q1(t.stats, "SELECT active_seconds FROM sessions WHERE start_time=82800") == 100);
    assert(q1(t.stats, "SELECT date(end_time,'unixepoch','localtime')='1970-01-01'"
                       " FROM sessions WHERE start_time=82500") == 1);
    assert(q1(t.stats, "SELECT date(end_time,'unixepoch','localtime')='1970-01-02'"
                       " FROM sessions WHERE start_time=82800") == 1);
    /* the new row continues the page count instead of restarting it */
    assert(q1(t.stats, "SELECT pages_start FROM sessions WHERE start_time=82800") == 22);

    /* stats_overall computes without crashing and plausibly. Marker at 0 is
     * the pre-marker database: nothing gets filtered out. */
    overall_stats o;
    set_since(t.stats, "0");
    assert(stats_overall(t.stats, 1, &o) == 0);
    assert(o.total_hours > 0);

    /* Everything before tracking started is reconstructed from the firmware's
     * last-open timestamps, not measured, so no view may count it. */
    ex(t.stats, "DELETE FROM sessions");
    set_since(t.stats, "strftime('%s','now','-1 days')");
    ex(t.stats, "INSERT INTO sessions (profile_id,book_id,start_time,end_time,active_seconds,recovered)"
                " VALUES (1,7, strftime('%s','now','-5 days'),"
                "            strftime('%s','now','-5 days'), 3600, 1),"
                "        (1,7, strftime('%s','now'), strftime('%s','now'), 1800, 0)");
    assert(stats_overall(t.stats, 1, &o) == 0);
    assert(o.total_hours > 0.49 && o.total_hours < 0.51); /* only the 1800 s row */
    assert(stats_tracking_since(t.stats) > 0);

    /* A tracker that has just been created must resume the session it finds
     * rather than start beside it. Every caller builds one sooner or later —
     * the daemon after a restart, and catchUp on every refresh — and until it
     * did, the stretch since the last observation was dropped rather than
     * capped. Real timestamps, so today's noon anchors it clear of midnight. */
    tracker_close(&t);
    assert(tracker_init(&t, ST_DB, EXP_DB) == 0);
    ex(t.stats, "DELETE FROM sessions");
    char sql[256];
    const long t0 = today_noon();
    set_state(exp, t0, t0 + 30, 177);
    assert(tracker_read_state(EXP_DB, &s) == 0);
    assert(tracker_observe(&t, &s) == 1);
    snprintf(sql, sizeof(sql),
             "SELECT active_seconds FROM sessions WHERE start_time=%ld", t0);
    assert(q1(t.stats, sql) == 30);

    /* 18 minutes and 30 pages with nothing watching, then the app is opened:
     * catchUp observes once, from a tracker that knows nothing yet. */
    tracker_close(&t);
    set_state(exp, t0, t0 + 30 + 1080, 207);
    assert(tracker_init(&t, ST_DB, EXP_DB) == 0);
    assert(tracker_read_state(EXP_DB, &s) == 0);
    assert(tracker_observe(&t, &s) == 2);
    assert(q1(t.stats, sql) == 30 + 1080);
    assert(q1(t.stats, "SELECT COUNT(*) FROM sessions") == 1);
    assert(q1(t.stats, "SELECT pages_end FROM sessions") == 207);

    /* The same eighteen minutes with one page turned is not reading: the
     * pages are the evidence, and one page is worth one page. */
    tracker_close(&t);
    assert(tracker_init(&t, ST_DB, EXP_DB) == 0);
    ex(t.stats, "DELETE FROM sessions");
    set_state(exp, t0, t0 + 30, 177);
    assert(tracker_read_state(EXP_DB, &s) == 0);
    assert(tracker_observe(&t, &s) == 1);
    tracker_close(&t);
    set_state(exp, t0, t0 + 30 + 1080, 178);
    assert(tracker_init(&t, ST_DB, EXP_DB) == 0);
    assert(tracker_read_state(EXP_DB, &s) == 0);
    assert(tracker_observe(&t, &s) == 2);
    assert(q1(t.stats, sql) == 30 + SECONDS_PER_PAGE_CAP);
    ex(t.stats, "DELETE FROM sessions");
    tracker_close(&t);

    /* A session first seen after it has already crossed midnight must be split
     * as well. Reading from 23:30 to 00:03 with nothing watching (the daemon is
     * not scheduled while a book is on screen), then the app is opened: the
     * whole 33 minutes used to land on the new day, which showed 33 minutes
     * read "today" at three minutes past midnight. */
    const long mid = today_midnight();
    assert(tracker_init(&t, ST_DB, EXP_DB) == 0);
    ex(t.stats, "DELETE FROM sessions");
    /* An earlier session of the same book, so the 30 pages turned since then
     * are the evidence the credit is measured against. */
    snprintf(sql, sizeof(sql),
             "INSERT INTO sessions (profile_id,book_id,start_time,end_time,active_seconds,"
             " pages_start,pages_end,recovered) VALUES (1,7,%ld,%ld,600,15,20,0)",
             mid - 90000, mid - 89400);
    ex(t.stats, sql);
    set_state(exp, mid - 1800, mid + 180, 50); /* 23:30 -> 00:03, 30 pages */
    assert(tracker_read_state(EXP_DB, &s) == 0);
    assert(tracker_observe(&t, &s) == 1);
    snprintf(sql, sizeof(sql),
             "SELECT active_seconds FROM sessions WHERE start_time=%ld", mid - 1800);
    assert(q1(t.stats, sql) == 1800);
    snprintf(sql, sizeof(sql),
             "SELECT active_seconds FROM sessions WHERE start_time=%ld", mid);
    assert(q1(t.stats, sql) == 180);
    assert(q1(t.stats, "SELECT COUNT(*) FROM sessions") == 3);
    /* the two new rows land on two different days */
    snprintf(sql, sizeof(sql),
             "SELECT COUNT(DISTINCT date(end_time,'unixepoch','localtime'))"
             " FROM sessions WHERE start_time>=%ld", mid - 1800);
    assert(q1(t.stats, sql) == 2);
    /* and the row left open is the one the next observation extends */
    set_state(exp, mid - 1800, mid + 300, 52);
    assert(tracker_read_state(EXP_DB, &s) == 0);
    assert(tracker_observe(&t, &s) == 2);
    snprintf(sql, sizeof(sql),
             "SELECT active_seconds FROM sessions WHERE start_time=%ld", mid);
    assert(q1(t.stats, sql) == 300);

    /* Rows already written that way are cut once, on open: the evening they
     * belong to is not corrected by any later observation. The marker is
     * cleared here because an earlier tracker_init in this test already
     * stamped it. */
    ex(t.stats, "DELETE FROM sessions");
    snprintf(sql, sizeof(sql),
             "INSERT INTO sessions (profile_id,book_id,start_time,end_time,active_seconds,"
             " pages_start,pages_end,recovered) VALUES (1,7,%ld,%ld,1980,20,50,0)",
             mid - 1800, mid + 180);
    ex(t.stats, sql);
    ex(t.stats, "DELETE FROM meta WHERE key='midnight_split_1_6_3'");
    tracker_close(&t);
    assert(tracker_init(&t, ST_DB, EXP_DB) == 0);
    snprintf(sql, sizeof(sql),
             "SELECT active_seconds FROM sessions WHERE start_time=%ld", mid - 1800);
    assert(q1(t.stats, sql) == 1800);
    snprintf(sql, sizeof(sql),
             "SELECT end_time FROM sessions WHERE start_time=%ld", mid - 1800);
    assert(q1(t.stats, sql) == mid - 1);
    snprintf(sql, sizeof(sql),
             "SELECT active_seconds FROM sessions WHERE start_time=%ld", mid);
    assert(q1(t.stats, sql) == 180);
    snprintf(sql, sizeof(sql),
             "SELECT pages_start FROM sessions WHERE start_time=%ld", mid);
    assert(q1(t.stats, sql) == 50); /* the pages all belong to the first row */
    assert(q1(t.stats, "SELECT SUM(active_seconds) FROM sessions") == 1980);
    /* and it is a one-shot: a second open leaves the two rows alone */
    tracker_close(&t);
    assert(tracker_init(&t, ST_DB, EXP_DB) == 0);
    assert(q1(t.stats, "SELECT COUNT(*) FROM sessions") == 2);
    assert(q1(t.stats, "SELECT SUM(active_seconds) FROM sessions") == 1980);

    ex(t.stats, "DELETE FROM sessions");
    tracker_close(&t);
    snprintf(sql, sizeof(sql),
             "SELECT active_seconds FROM sessions WHERE start_time=%ld", t0);

    /* Two trackers on one session, which is the normal case on the device: the
     * daemon's lives across polls, the app builds a fresh one on every refresh,
     * and a second daemon gets spawned whenever the pidfile check misses one.
     * Each must credit a stretch only as far as the row has not been paid for
     * already — measuring from its own last-seen position billed the same
     * minutes twice, and three sessions in one evening came out at exactly
     * twice the wall clock they spanned. */
    tracker daemon, refresh;
    assert(tracker_init(&daemon, ST_DB, EXP_DB) == 0);
    assert(tracker_init(&refresh, ST_DB, EXP_DB) == 0);
    set_state(exp, t0, t0 + 30, 177);
    assert(tracker_read_state(EXP_DB, &s) == 0);
    assert(tracker_observe(&daemon, &s) == 1);

    set_state(exp, t0, t0 + 630, 187);   /* 10 pages over the next 10 minutes */
    assert(tracker_read_state(EXP_DB, &s) == 0);
    assert(tracker_observe(&refresh, &s) == 2);
    assert(q1(daemon.stats, sql) == 630);
    assert(tracker_observe(&daemon, &s) == 0); /* same stretch, already paid */
    assert(q1(daemon.stats, sql) == 630);

    /* And the overtaken tracker keeps measuring from where the row now stands,
     * not from the position it still remembered. */
    set_state(exp, t0, t0 + 1230, 197);
    assert(tracker_read_state(EXP_DB, &s) == 0);
    assert(tracker_observe(&daemon, &s) == 2);
    assert(q1(daemon.stats, sql) == 1230);
    snprintf(sql, sizeof(sql),
             "SELECT active_seconds <= end_time - start_time FROM sessions"
             " WHERE start_time=%ld", t0);
    assert(q1(daemon.stats, sql) == 1);
    tracker_close(&refresh);
    tracker_close(&daemon);

    /* Sleep is not read. A window between two firmware position saves is wall
     * clock and holds both the reading and the hours the reader lay closed;
     * whatever the daemon measured as suspend has to come off it before the
     * pages get to vouch for the rest. Drawn from a real evening: 75 minutes
     * between two saves, thirteen pages, the cover shut for an hour of it —
     * billed as 65 minutes of reading before this.
     *
     * The marks are relative to now on purpose. The guard being tested is that
     * suspend recorded *after* a save is not deducted from the window ending at
     * it, and that only means anything while the save is recent — which on the
     * device it always is, because the daemon polls within a poll interval of
     * one. A couple of seconds pass while the test runs, so the assertions
     * carry that much slack. */
    unlink(ST_DB);
    tracker sleepy;
    assert(tracker_init(&sleepy, ST_DB, EXP_DB) == 0);
    const long now = (long)time(NULL);
    const long base = now - 4500;
    set_state(exp, base, base, 100);
    assert(tracker_read_state(EXP_DB, &s) == 0);
    assert(tracker_observe(&sleepy, &s) == 1);

    /* What the poll loop would have accumulated across a closed cover. The
     * daemon derives this from the two clocks; the test states it outright,
     * because a host has no device to suspend. */
    ex(sleepy.stats, "INSERT OR REPLACE INTO meta (key,value)"
                     " VALUES ('sleep_total', 3600)");
    /* Saved 20 minutes ago, 13 pages on: of the hour of standby, only the
     * 40 minutes that can have fallen inside the window are deducted. */
    set_state(exp, base, now - 1200, 113);
    assert(tracker_read_state(EXP_DB, &s) == 0);
    assert(tracker_observe(&sleepy, &s) == 2);
    /* How much of the standby the tracker could rule out depends on the clock
     * it read while observing: `asleep` loses everything that lies after
     * position_ts, and that stretch grows by a second every time the test
     * crosses a second boundary. So the window is 900 s plus however long this
     * test itself has been running, which is what `elapsed` measures. Asserting
     * a bare 900 made the test fail whenever the machine was slow enough to
     * tick over, which is exactly what happened on CI. */
    const long elapsed = (long)time(NULL) - now;
    /* Split-invariant: a run started within 75 minutes of local midnight puts
     * the session in two rows, and the split moves seconds without making any. */
    snprintf(sql, sizeof(sql),
             "SELECT SUM(active_seconds) FROM sessions WHERE book_id=7");
    long got = q1(sleepy.stats, sql);
    /* 3300 window - 2400 asleep */
    assert(got >= 897 && got <= 900 + elapsed);

    /* The same standby is never deducted twice: the row carries the total it
     * was billed against, and this window is measured from there. */
    set_state(exp, base, now, 118);
    assert(tracker_read_state(EXP_DB, &s) == 0);
    assert(tracker_observe(&sleepy, &s) == 2);
    got = q1(sleepy.stats, sql);
    /* + a clean 1200 s window, and the same slack as above */
    assert(got >= 2097 && got <= 2100 + elapsed);
    tracker_close(&sleepy);

    /* A footnote link is not reading. Books that gather their notes at the
     * back are read by tapping into them and tapping back; the firmware then
     * saves a position hundreds of pages from the last one, and that distance
     * used to vouch for the whole window and go into the pace as pages read —
     * over 7000 of them in one day on a real device (issue #2). */
    unlink(ST_DB);
    tracker jumper;
    assert(tracker_init(&jumper, ST_DB, EXP_DB) == 0);
    set_state(exp, t0, t0 + 30, 100);
    assert(tracker_read_state(EXP_DB, &s) == 0);
    assert(tracker_observe(&jumper, &s) == 1);
    snprintf(sql, sizeof(sql),
             "SELECT active_seconds FROM sessions WHERE start_time=%ld", t0);

    /* Twenty minutes on, 25 pages: ordinary reading, credited whole. */
    set_state(exp, t0, t0 + 1230, 125);
    assert(tracker_read_state(EXP_DB, &s) == 0);
    assert(tracker_observe(&jumper, &s) == 2);
    assert(q1(jumper.stats, sql) == 1230);
    assert(q1(jumper.stats, "SELECT pages_read FROM sessions") == 25);

    /* Then a note at the back of the book, 800 pages away, saved twenty
     * minutes later: neither the pages nor the window are reading. */
    set_state(exp, t0, t0 + 2430, 925);
    assert(tracker_read_state(EXP_DB, &s) == 0);
    assert(tracker_observe(&jumper, &s) == 2);
    assert(q1(jumper.stats, sql) == 1230);
    assert(q1(jumper.stats, "SELECT pages_read FROM sessions") == 25);
    /* The position itself still follows the reader — the way back would
     * otherwise be measured from a page nobody is on. */
    assert(q1(jumper.stats, "SELECT pages_end FROM sessions") == 925);

    /* Back to where the reading was (a move backwards, worth nothing) and on
     * from there, which is credited as it always was. */
    set_state(exp, t0, t0 + 2460, 126);
    assert(tracker_read_state(EXP_DB, &s) == 0);
    assert(tracker_observe(&jumper, &s) == 2);
    set_state(exp, t0, t0 + 3060, 136);
    assert(tracker_read_state(EXP_DB, &s) == 0);
    assert(tracker_observe(&jumper, &s) == 2);
    assert(q1(jumper.stats, sql) == 1830);
    assert(q1(jumper.stats, "SELECT pages_read FROM sessions") == 35);

    /* A handful of pages between two saves seconds apart is not a jump: the
     * rate rule only applies to a move big enough to be one. */
    set_state(exp, t0, t0 + 3065, 139);
    assert(tracker_read_state(EXP_DB, &s) == 0);
    assert(tracker_observe(&jumper, &s) == 2);
    assert(q1(jumper.stats, "SELECT pages_read FROM sessions") == 38);

    /* And the pace is built on that column, so it stays a reading speed. */
    set_since(jumper.stats, "0");
    assert(stats_overall(jumper.stats, 1, &o) == 0);
    assert(o.pages_per_min > 1.0 && o.pages_per_min < 1.5);

    /* Pages are credited only where seconds are. A session first seen with no
     * elapsed span — reopened where it was left, so the firmware's position_ts
     * is still the previous session's — buys no time, and pages with no
     * minutes beside them are what makes a pace lie. */
    set_state(exp, t0 + 4000, t0 + 3900, 141);
    assert(tracker_read_state(EXP_DB, &s) == 0);
    assert(tracker_observe(&jumper, &s) == 1);
    snprintf(sql, sizeof(sql),
             "SELECT active_seconds FROM sessions WHERE start_time=%ld",
             t0 + 4000);
    assert(q1(jumper.stats, sql) == 0);
    snprintf(sql, sizeof(sql),
             "SELECT pages_read FROM sessions WHERE start_time=%ld", t0 + 4000);
    assert(q1(jumper.stats, sql) == 0);

    /* Databases written before pages_read existed keep their pace: the column
     * is seeded once from the two positions. Only once — a window that was all
     * jump must not be handed its distance back on the next open. */
    ex(jumper.stats, "DELETE FROM sessions");
    ex(jumper.stats, "INSERT INTO sessions (profile_id,book_id,start_time,end_time,"
                     " active_seconds,pages_start,pages_end,recovered,pages_read)"
                     " VALUES (1,7,100,700,600,10,40,0,0)");
    ex(jumper.stats, "DELETE FROM meta WHERE key='pages_read_1_6_5'");
    tracker_close(&jumper);
    assert(tracker_init(&jumper, ST_DB, EXP_DB) == 0);
    assert(q1(jumper.stats, "SELECT pages_read FROM sessions") == 30);
    ex(jumper.stats, "UPDATE sessions SET pages_read = 0");
    tracker_close(&jumper);
    assert(tracker_init(&jumper, ST_DB, EXP_DB) == 0);
    assert(q1(jumper.stats, "SELECT pages_read FROM sessions") == 0);
    tracker_close(&jumper);

    test_reopen_after_poweroff(exp);
    test_reopen_while_repaginating(exp);
    test_reopen_across_midnight(exp);
    test_open_for_days(exp);
    test_recover_leaves_measured_alone(exp);
    test_switch_books(exp, 0);
    test_switch_books(exp, 1);
    test_switch_after_recovery(exp);
    test_reopen_after_recovery(exp);
    test_switch_profiles();
    test_rows_that_end_early();
    test_year_days();
    test_stats_book();
    test_legacy_schema();
    test_profiles_apart();
    test_profiles_recover();
    test_profiles_lookups();
    test_profiles_same_second();
    test_profile_aggregates();
    test_migrate_profiles();
    test_migrate_profiles_by_opentime();
    test_migrate_profiles_keeps_first_backup();
    test_migrate_profiles_rolls_back();
    test_migrate_profiles_two_processes();
    test_migrate_profiles_library_busy();
    test_failed_init_closes();
    test_firmware_without_profiles();
    test_profile_keys();
    test_profile_active();
    test_log_rotation();
    test_paths();
    test_daemon_alive();
    test_daemon_marks();
    test_daemon_leaves_a_foreign_pidfile();
    test_streak();
    test_streak_ignores_the_future();
    test_manual_totals();
    test_version_compare();

    printf("all tracker tests ok\n");
    return 0;
}
