#ifndef STATS_DB_H
#define STATS_DB_H

#include <stddef.h>
#include <stdint.h>
#include <sqlite3.h>

typedef struct {
    double total_hours;
    double pages_per_min;      /* nur aus Sessions mit bekannten Seiten */
    int today_secs;            /* measured today, local time */
    int streak_days;           /* days in a row with reading, up to today */
} overall_stats;

/* Sessions before this moment were reconstructed from the firmware's
 * last-open timestamps, not measured, so every history view filters them out.
 * Falls back to 0 (no filtering) on a database that predates the marker. */
#define TRACKED_SINCE_SQL \
    "(SELECT COALESCE((SELECT value FROM meta WHERE key='tracking_since'), 0))"
#define AND_TRACKED " AND end_time >= " TRACKED_SINCE_SQL

/* Every figure below belongs to one profile — books_settings.profileid, as the
 * tracker stores it in sessions.profile_id. The reader keeps all of its users in
 * one database and the sessions of the others must not move these. */
int stats_overall(sqlite3 *db, int profile, overall_stats *o);
/* Epoch second the marker holds, 0 if there is none. */
int64_t stats_tracking_since(sqlite3 *db);
/* Days in a row with reading, counted back from today (see the definition for
 * what counts as a day). Also carried in overall_stats. */
int stats_streak_days(sqlite3 *db, int profile);
/* Marks days[0 .. count-1] — 1 January onwards — with 1 where that local day
 * holds at least a minute of tracked reading. `count` is 365 or 366; anything
 * the year does not have is left alone. Returns the number of days marked. */
int stats_year_days(sqlite3 *db, int profile, int year, unsigned char *days,
                    int count);
/* Hand-set adjustments to the two all-time figures on the Overview, in `meta`
 * and never in the session rows: the pace, the averages, the calendar and the
 * streak are measurements and must not move with them. Reading done before the
 * app was installed, or on another device, is what they are for. A key that
 * was never written reads as 0, which is the un-adjusted case. */
#define META_OFFSET_SECONDS "manual_offset_seconds"
#define META_OFFSET_BOOKS "manual_offset_books"
/* The offsets are one person's, like every figure they adjust, so they are kept
 * under a key of that profile: stats_profile_key(buf, n, META_OFFSET_SECONDS, 2).
 * What the daemon marks and the sleep total hold is the reader's and stays
 * under a single key. */
void stats_profile_key(char *buf, size_t size, const char *base, int profile);
/* What the daemon leaves behind while it is alive, so the next start can say
 * how the previous run ended. It is killed with SIGKILL often enough that a
 * log line on the way out cannot be relied on. */
#define META_DAEMON_STARTED "daemon_started"
#define META_DAEMON_POLLS "daemon_polls"
#define META_DAEMON_LAST_POLL "daemon_last_poll"
int64_t stats_meta_int(sqlite3 *db, const char *key);
/* 0 on success. */
int stats_meta_set_int(sqlite3 *db, const char *key, int64_t value);

/* Total time + speed for a book (speed <= 0 if unknown). */
void stats_book(sqlite3 *db, int profile, int64_t bookid, int64_t *secs,
                double *pages_per_min);

/* Epoch second of the first measured session for a book, 0 if none. */

#endif
