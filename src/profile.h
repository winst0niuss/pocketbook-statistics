#ifndef PROFILE_H
#define PROFILE_H

#include <stddef.h>

/* The firmware keeps every user's reading in the one explorer-3.db, one
 * books_settings row per (book, profile), and points `current` at the profile
 * that is active: /mnt/ext1/system/profiles/.current -> .../profiles/<name>, with
 * <name> as it stands in the `profiles` table of that same database. The link is
 * hidden (a leading dot) on the device. */
#define PROFILES_CURRENT_LINK "/mnt/ext1/system/profiles/.current"

/* No profile could be told: the link is there but unreadable or names nobody
 * the database knows, or the database cannot be read. Callers show nothing
 * rather than someone else's figures. */
#define PROFILE_UNKNOWN (-1)
/* The firmware's own id for the single user of a reader that has profiles
 * switched off, where there is no `current` link at all. */
#define PROFILE_DEFAULT_ID 1

#ifdef __cplusplus
extern "C" {
#endif

/* Where the link is. Fixed on the device, overridable by
 * POCKETBOOK_STATISTICS_PROFILE_LINK — the same seam the other paths have, and
 * what lets the host tests point it at a temporary directory. */
const char *profile_link_path(void);

/* The profile that is active right now: its id, or PROFILE_UNKNOWN. The name,
 * when `name` is given, is the one the profiles table holds ("" when unknown).
 *
 * Read on every call, never cached: the daemon outlives a change of user, and
 * so may the app's own process. Only the interface asks; what the tracker
 * records is attributed by the profile of the row it measures, which needs
 * none of this. */
int profile_active(const char *explorer_path, char *name, size_t name_size);

#ifdef __cplusplus
}
#endif

#endif
