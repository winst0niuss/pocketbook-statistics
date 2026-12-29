# Changelog

What each release changed, and why. Newest first. Pre-release builds (`-rc`,
`-pr`) are not listed on their own: what they fixed is listed under the release
they led to, together with what was tried there and dropped. The reasoning
behind the rules the code keeps is in [DECISIONS.md](DECISIONS.md).

## Unreleased

- **A separate build for the PocketBook Verta** (PB635 and Verta Color, issue
  #13): `PocketBookStatistics-Verta.zip`. Why: its firmware is hard-float and
  cannot start the build for the other readers — the tile is there, a tap goes
  back to the home screen. The code is the same; the update check picks the file
  for the reader it runs on. Experimental until somebody has run it on a Verta.

## 2.2.0 — 2026-12-29

**Each profile has its own statistics, and reading time is counted correctly**
(PR #12, PR #14).

- **Several users on one reader: every profile has its own statistics.** A
  PocketBook with profiles keeps all of them in one library database, and until
  now the app mixed them: the book being measured was the newest open of
  *anyone*, and every total was a sum over everybody. Now each session is
  recorded for the profile whose reading it is, and each screen shows the
  profile that is signed in. Why: on a shared reader one person's evening showed
  up in another's streak, and the "books finished" count was everybody's.
  - Sessions and the app's own book list carry `profile_id` in their key; every
    query that looks up the previous session of a book, and every aggregate,
    filters by it. The daemon records all profiles while it runs, whoever is
    signed in.
  - The signed-in profile is read from the hidden link
    `system/profiles/.current` and matched to the firmware's `profiles` table.
    If it cannot be told, the screens are empty rather than showing somebody
    else's figures. A reader with profiles switched off has no link and counts as
    one user (profile 1).
  - **ⓘ shows the profile** ("Profile: <name>"), so it is visible whose figures
    these are. The line is translated in English and Spanish; the other
    catalogs fall back to English until somebody translates it.
  - The hand-set totals (hours, books finished) are kept per profile.
  - **The shim is switched on and off per profile**, and turning it off no
    longer deletes the script that the other profiles' entries point at. Only
    the first profile to open the app gets it switched on automatically; the
    others turn it on in ⓘ.
  - `app.log` gets one line when the detected profile changes, with the path
    read and the profile it named.
  - **An existing `statistics.db` is migrated on the first start**, nothing is
    lost. Why: every installation has history, and a file without `profile_id`
    would have broken every query. Each old session goes to the profile whose
    open of that book in the reader's library is the second the session began
    (so a book read before profiles existed, then by someone else, keeps its
    first session with profile 1); a session no profile matches, and each book,
    goes to the profile that opened the book most recently (profile 1 for a
    single-user reader, a book the library no longer knows, or when no library
    can be read); the hand-set totals go to the profile that holds most of the
    migrated reading. It runs in one transaction, so a failure leaves the file
    as it was and the next start tries again, and a copy of the old file is kept
    next to it as `statistics.db.pre-profiles`. The daemon and the app can start
    together: the second one waits and finds it done.
  - **A firmware without profiles keeps working.** A library with no
    `profileid` column (from before profiles) is read as a reader with one user,
    profile 1, in the tracker and in the finished-books count. Before, it would
    have stopped tracking.
  - Tested: the C suite has new scenarios (two profiles reading the same book,
    stale saves, the same second, every aggregate, link detection, migration of
    a 2.1.1 file and of an older one, a migration that fails half way, three
    processes starting at once, a library without profiles), and each profile
    filter and each step of the migration was removed in turn to check that a
    test fails; the Qt suites cover the bridge, the shim and the fixtures with a
    profiles table.

- **Reading that was lost or counted on the wrong day.** Found by a review of the
  whole code, each reproduced by a test before it was fixed.
  - The last stretch of a book is kept when another book is opened right after
    it. Why: the firmware saves the position as a book is closed, but the app
    looked only at the newest open, so up to 75 minutes were never counted.
  - A book left open for days keeps each evening on its own day. Why: an
    evening that crossed midnight moved all the earlier ones to its own date.
  - A session measured across midnight is no longer estimated a second time when
    the daemon starts. Why: the part after midnight was counted twice.
  - Reopening a book no longer counts an estimated session again. Why: the
    estimate made at daemon start was not looked at, so an evening read while
    nothing was running could be counted twice.
  - Rows of early versions that end before they start count as zero. Why: they
    were turned into negative time and took hours off their day.
  - A session dated in the future (the clock was wrong once) no longer resets the
    streak to zero.
- **"Books finished" no longer merges different books.** "Dune" and "Dune
  Messiah" counted as one. Now a longer title is the same book only if what it
  adds is a subtitle ("Dune: Roman"), holds no volume number, and the authors
  agree. The count can go up after the update.
- **A full disk or a failed write can no longer stop books from opening.** The
  open-book script, `extensions.cfg` and the launcher's `view.json` are replaced
  whole or not at all. Why: they were rewritten in place, and a script cut short
  never hands the book to the reader. A failed switch-on also no longer deletes
  the script the other profiles use.
- **Migration to profiles waits for a busy library.** Why: a library locked at
  that moment was read as "no owners", and everybody's history would have gone to
  profile 1 for good.
- **Processes.** The update stops the old daemon only after checking that the pid
  is ours; a daemon that stops leaves another daemon's pidfile alone; a failed
  start of the tracker closes its database, which used to leak one connection a
  minute.

- **Diagnostics.** The daemon also moves its life marks when it wakes from a
  suspend, not only on the ten-minute heartbeat. Why: on a reader that sleeps
  between pages almost no run reached a heartbeat, so `previous run lived at
  least 0 s, 0 polls` said nothing about how long the daemon had lived.
- **Docs.** PB629 on firmware U629.6.11.2020 (Qt 6.10.3) runs the app
  unchanged; the supported-devices list says so, and that a tile missing after
  a firmware update comes back after a reboot.

- **Docs.** The README is now a short overview; the full guide moved to
  `instruction.md`. Why: the README had grown into a manual, and most readers
  only need to know what the app does and how to install it.
- **Docs.** `CLAUDE.md` reduced to rules; the stories behind them moved to
  `docs/DECISIONS.md`, and this changelog was started.

## 2.1.1 — 2026-09-09

**The app starts on a PocketBook Verse Pro (PB634)** (issue #10, PR #11).

- **Fix: the platform plugin is named on every launch.** That reader starts the
  app with `QT_QPA_PLATFORM=pocketbook` already set, a plugin its Qt 6 cannot
  load. The app set its own name only when the variable was empty, so it died
  inside the `QGuiApplication` constructor: the icon was there, tapping it went
  back to the home screen, and nothing was written anywhere. Now `pocketbook2`
  is set unconditionally, after `InitInkview`, and a `-platform` argument is
  removed from the command line.
- **Fix: `iv_get_default_font` and `currentLang` are resolved at runtime.** Why:
  a firmware missing either would have killed the app on the first call with no
  trace; now it loses a font name, not the app.
- **Diagnostics for readers nobody here owns.** The first log lines — version,
  runtime Qt, model, firmware, screen — are written before any Qt call. Qt's own
  messages go into `app.log` during startup. A death by signal writes
  `killed by signal N during <stage>`, for the app and the daemon. A launch that
  had to override an inherited platform name says so in every build. Why: stderr
  goes nowhere on the device, which is why the failure above stayed silent for
  three builds.
- The locale warning Qt prints on every launch no longer reaches the log.

Tried and dropped: choosing the plugin from what the plugin directory lists
(2.1.1-pr4). That listing is not an inventory of what Qt can load, and it would
have broken the PB629 too.

## 2.1.0 — 2026-09-07

- **Fix: the session the reader was switched off in is counted** (PR #6). Why:
  twenty minutes of reading, then power off and on inside the book, showed as a
  day with no reading. The firmware saves the position before the next open, and
  the stretch was dropped.
- **Fix: a stale pid no longer passes for a running daemon.** Why: the pidfile
  survives a reboot, the pid got reused by a firmware process, and the daemon was
  never started — the day was measured only while the app was open.
- **Fix: a reopened book keeps its last saved page as the starting point.** Why:
  a repaginated EPUB reported page 4 instead of 177, the next save read as a
  207-page jump, and the evening showed 0 minutes.
- **Fix: screens no longer show zeros when the stats database cannot be
  opened.** Why: zeros read as "you have not read anything".
- **Tracking starts for every format the reader opens** (PR #9), not only EPUB,
  FB2 and PDF. Why: a DJVU, MOBI or CBZ opened without the daemon behind it, and
  the day went unmeasured.
- **Autostart is on by default, and stays on after updates.** Why: without it
  the day was measured only while the app was open, and nobody could guess there
  was a switch; widening the format list also made the switch read "off" after
  an update.
- The daemon records its runs in the database, and the next start logs how the
  previous one ended. Why: it is killed with SIGKILL often enough that a line on
  the way out cannot be relied on.
- The streak legend is centred under the grid; three Russian strings reworded.
- **Build.** A pull request publishes a device build only when asked for
  (`[device]` in the commit message, or a `VERSION` change), as `-prN` (PR #7).
  Why: every push used to become a "release candidate" nobody meant to try.
  Nothing is published over a failing test.
- **Tests.** The 29 catalogs are checked (`check_i18n.mjs`), and the Qt half and
  the screens are tested on the host (`make qt-test`, PR #8). A flaky sleep test
  fixed (PR #5). The README asks for issue reports (PR #4).

## 2.0.1 — 2026-09-04

- **The all-time totals can be corrected by hand** (issue #1, PR #2): press and
  hold *books finished* or *total hours*. Why: reading done before the app was
  installed, or on another device, had nowhere to go. The correction is stored as
  a difference from the measurement, so new reading still adds to it, and speed,
  calendar and streak stay measured.
- The panel saves on OK; X and the backdrop leave the figure as it was. Why: a
  panel opened out of curiosity must not change the number.
- A clearer info screen: version next to the name, the update button on its own
  line, a heading for the autostart switch.
- The README rewritten in plain language, with fresh screenshots (PR #3).

## 2.0.0 — 2026-09-04

First release of this repository; the history before it was not kept.

- Overview: the current book, today's minutes and pace, all-time books and
  hours. Calendar of covers by day. Reading streak and the year as a grid.
- Measurement rules: time is credited only as far as turned pages make it
  plausible; footnote and bookmark jumps are navigation; device sleep is
  subtracted; sessions never cross midnight; reconstructed time is an estimate
  kept out of averages; nothing before the first run is shown as history.
- Covers extracted from EPUB, FB2 and CBZ and kept after the book is deleted.
- 29 interface languages. Network only for the update check, only to
  `api.github.com`.

## Before 2.0.0

Reconstructed from notes that survived the squashed history; incomplete and
undated.

- **1.6.5** — pace is built on a new `pages_read` column instead of the distance
  between positions. Why: footnote jumps were counted as pages read — a real
  device reported over 7000 pages in a day.
- **1.6.3** — a session written in one piece is also split at midnight, and old
  rows were split once. Why: reading 23:30–00:03 put all 33 minutes on the new
  day.
- **1.6.2** — a fresh tracker resumes the open session instead of dropping the
  stretch since the last observation (18 minutes showed as 1). Two trackers no
  longer bill the same stretch twice (fixed in rc4). Tried and dropped in rc2:
  counting poll intervals as reading — a 45-minute evening came out as 9.
- **1.6.0** — the "share of the shelf read" ring removed from the Overview. Why:
  it mixed an all-time count with the current shelf and once reported 100 %.
- **1.4.0** — release candidates ship as `-rc` pre-releases to one reader
  carrying a `prerelease` marker. That release took eleven candidates.
- **0.11.1** — the ReadTrack migration removed.
- **0.11.0** — renamed from ReadTrack to PocketBook Statistics, with a one-shot
  migration of the binary, data directory and launcher entry.
- **0.7** — covers keyed by the bare file hash from `books_fast_hashes`, so a
  deleted book keeps its cover.
