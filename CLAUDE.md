# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

PocketBook Statistics is a reading-statistics app for stock PocketBook e-readers: a C tracker, a Qt 6 / QML interface and a background daemon in one ARM binary.

## Where the knowledge lives

This file holds the rules. Read the matching document before working in its area:

- `docs/DECISIONS.md`: why each rule exists, what was measured, what was tried and failed. Read its section before relaxing a rule; record the story of a new rule there.
- `docs/DEVICE-DATA.md`: what the firmware databases contain and what they do not. Read before designing a query or a metric.
- `docs/STATS-PLAN.md`: planned metrics, and the ones deliberately not built.
- `docs/EMULATOR.md`: running the stock firmware in QEMU on a Mac. Not tried with this app yet.
- `docs/CHANGELOG.md`: a change users notice gets an entry under `Unreleased`: what and why.
- `BUILDING.md`: build, CI and adding a translation, for humans. `instruction.md`: the user guide; update it when visible behaviour changes. `README.md` is only the short overview.

## Commands

```bash
make test       # C core tests + QML sanity check + translation check; needs only cc, sqlite3, python3, node
make qmlcheck   # tools/check_qml.py alone
make i18ncheck  # tools/check_i18n.mjs alone
make qt-test    # Qt and QML tests; needs cmake and any host Qt 6
make sdk        # once: fetches the PocketBook SDK into third_party/
make qt         # cross-compiles in Docker -> build-qt/PocketBookStatistics.app
make qt-verta   # the same app for the hard-float Verta -> build-verta/
make deploy     # copies the build to a USB-mounted reader (DEVICE="/Volumes/NO NAME")
sh tools/device_check.sh   # prints logs and recent sessions from a mounted reader
```

A single Qt suite or test function (after `make qt-test` has built `build-host/`):

```bash
ctest --test-dir build-host -R shim --output-on-failure   # book_cover installer shim stats_bridge updater qml
QT_QPA_PLATFORM=offscreen ./build-host/tst_shim <testFunction>
```

`test/test_tracker.c` has no test selection: to isolate a scenario, temporarily comment out the other `test_*()` calls at the end of `main()`. The long inline block before them always runs. `sql error: ... sessions_old` in a passing run is expected; it is the migration rollback test.

There is no linter for C or C++ beyond `-Wall -Wextra`. CI runs both test sets, then `qmllint` and the ARM build. It is the only place where the C++ is compiled for the device unless Docker is running locally.

## Architecture

```
firmware library explorer-3.db (read-only)
  -> src/tracker.c      derives reading sessions
  -> statistics.db      our own database: sessions, books, meta
  -> src/stats_db.c     aggregates
  -> StatsBridge        QVariantMaps for QML
  -> qt/qml/*.qml       screens
```

- **One binary, two modes.** `main.cpp` handles `--daemon` before any Qt call and runs the plain C poll loop (`src/daemon.c`, every 30 s). Otherwise it starts the UI and spawns the daemon if none is alive.
- **Two writers, one tracker.** The daemon and the app both write sessions: `StatsBridge::catchUp()` builds a fresh `tracker` before each of `overall()`, `currentBook()`, `month()` and `year()`. Anything new that reads `statistics.db` for a screen must call it too.
- **`src/` is plain C** with no Qt or InkView headers, because `make test` builds it on the host.
- **`qt/src/inkview_bridge.cpp` is the only file that includes `inkview.h`**; its macros collide with Qt. Tests replace it with `test/qt/inkview_stub.cpp`.
- **QML sees** the objects `stats`, `updater` and `shim`, and the values `deviceLang`, `screenW`, `screenH` and `panelH`, all set in `main.cpp`. A new one is also needed in `test/qml/main.cpp`.
- **Screens.** `main.qml` holds a bottom bar (Overview, Calendar) and a header button (About). About opens the streak screen, which a `Loader` builds on demand to keep launch fast. Nothing binds live to the database: tabs pull data in `refresh()`.
- **The shim** (`shim.cpp`, `qt/qml/shim/open-book.sh`) is how the daemon starts after a reboot. The firmware runs the script instead of the reader when a book opens; it starts the daemon if needed and hands the book to the real reader.
- **The updater** downloads a GitHub release only when the user asks, stages it beside the installed binary, and a generated shell script swaps the files after the app exits.
- Qt comes from the reader. SQLite and miniz are bundled in `qt/third_party`, while the C tests use the host's SQLite, so a passing test does not prove that an SQLite feature exists on the device.

## Invariants

### Measuring time

- Reading time comes from the firmware's `position_ts`, never from counting polls: the CPU sleeps while a book is on screen. `position_ts` is a state save, not a page turn, and can be over an hour apart.
- A window is credited by `credited()` (bounded by pages turned) and rejected by `page_jump()` (navigation, not reading). A move backwards earns nothing. Limits are constants in `src/tracker.h`.
- Pace uses `pages_read` only. `pages_start` and `pages_end` are positions and also move with footnote links.
- `recovered = 1` rows are estimates: they count in totals and days, never in pace.
- No row credits time across local midnight. Write through `insert_session_split()` or `credit_window()`, since daily figures group by `date(end_time)`.
- What has been credited is what the row says, not what a process remembers. `tracker_observe()` re-reads the row each time and `update_session()` only moves `end_time` forward; this prevents double counting between the two writers.
- Only the daemon can classify device sleep (`note_sleep()`), because only its clock marks are one poll apart.
- The poll path allocates nothing and does not write to flash on every tick.

### Data

- `explorer-3.db` is opened read-only, always. Its schema varies by firmware: queries in `tracker.c` have fallbacks for a missing `profileid` or `books_fast_hashes`.
- Every query over `sessions` or `books` filters by `profile_id`. A session belongs to the profile of the `books_settings` row it was measured from, not to whoever is signed in. `profile_active()` only decides what screens show, is never cached, and an unknown profile shows nothing.
- Every aggregate over `sessions` appends `AND_TRACKED`: days before `tracking_since` are unknown, not empty. Finish dates from the firmware are the exception.
- "Finished" comes from the firmware's `completed` / `completed_ts`. The firmware keeps duplicate book rows, so finished books are merged by title (`sameBook()`).
- Hand-set totals are per-profile offsets in `meta`, applied only in `overall()`. Never write them into sessions.
- `tracker_init()` runs on every screen refresh, so migrations must be idempotent or guarded by a one-shot key in `meta`. Changing a primary key follows `migrate_profiles()`: SQLite backup first, then one `BEGIN IMMEDIATE` transaction with the check repeated inside it.
- Covers must outlive the book file, so they are copied into our cache while the book exists. The key is the hash from `books_fast_hashes`, not from `files`, which lists only what is on disk.

### On the device

- `QT_QPA_PLATFORM=pocketbook2` is set unconditionally, after `InitInkview`. Do not make it depend on the environment or on the plugin directory.
- InkView functions are looked up with `resolve<Fn>()` and must tolerate being absent. A linked symbol missing from the firmware kills the process silently.
- InkView is not thread-safe. Update steps block the GUI thread and call `publish()` first so the screen repaints.
- A live pid is not proof of our daemon: `daemon_alive()` and the shim script both check `/proc/<pid>/cmdline`. Keep the two in step.
- Files the firmware reads (`open-book.sh`, `extensions.cfg`, `view.json`) are written with `QSaveFile`, never truncated in place: a full disk would leave half of one.
- In `open-book.sh` every step before the final `exec` must be allowed to fail, or books stop opening.
- Installed copies of the script and the `extensions.cfg` entries change only through `Shim::refresh()`. Check that a shim fix actually reaches a reader that already has it.
- `extensions.cfg` is per profile, the script is shared: `Shim::remove()` must leave the script in place.
- `app.log` is the only diagnostic on a reader (`pb_log()` in C, `updateLog()` in Qt). It is capped at 64 KB, so log failures and state changes, not routine work.

## Conventions

- Qt code reaches `/mnt/ext1` through `devicePath()`, so that `POCKETBOOK_STATISTICS_ROOT` can redirect tests. C paths have their own overrides (`POCKETBOOK_STATISTICS_DB`, `_EXPLORER_DB`, `_PIDFILE`, `_PROC`, `_LOG`, `_PROFILE_LINK`).
- A new source file goes into both `CMakeLists.txt` and `test/CMakeLists.txt`; a new file in `src/` also into the `test` target of the `Makefile`. A new QML file or resource goes into `qt/qml/pocketbook-statistics.qrc`.
- The app ships as two builds of one source: soft-float (`PocketBookStatistics.zip`) and hard-float (`PocketBookStatistics-Verta.zip`). Neither starts on the other's reader; the updater picks by `__ARM_PCS_VFP`. A build change goes into both.
- QML errors that `qmllint` accepts can stop the app from opening at all: duplicate ids or functions, or a property named like a built-in one (`y`, `state`, `data`). Run `make qmlcheck` after every QML edit.
- Text goes through `Tr.t("key")` or `Tr.plural()`. A new key goes into the catalogs in `qt/qml/i18n/`; known gaps are recorded with `node tools/check_i18n.mjs --update-baseline`, not by hand. The launcher label in `installer.cpp` is the one string outside the catalogs.
- Sizes and colours come from the firmware theme: `Global.dp()`, `GlobalValues`, `FontStyles`, `StyledText`. `defaultBorderColor` is black here, so never use it as a fill.
- Screens do not scroll, so check that content fits. Tests run QML against stubs of the firmware controls and catch layout overflow, but appearance can be verified only on a reader.
- Code comments are in English and explain why.

## Releases

- `VERSION` is the single source of the version, and a release tag `vX.Y.Z` must match it or CI fails.
- To test a pull request on a reader, put `[device]` in the commit message or change `VERSION`. CI then publishes a `vX.Y.Z-prN` pre-release, provided `VERSION` is above the last release. Only readers with a hand-placed `system/pocketbook-statistics/prerelease` file are offered it.
- For a final release, move the `Unreleased` changelog entries under the new version, then tag.
