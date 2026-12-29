# Verta support: where it stands (2026-12-29)

Working note for the branch `feat/verta-build` (PR #15, issue #13). Delete it
before merging; what is worth keeping is already in `docs/DECISIONS.md`.

## Waiting for

A tester's answer in [issue #13](https://github.com/winst0niuss/pocketbook-statistics/issues/13):
the instructions were posted there on 2026-12-29, with the pre-release
[v2.3.0-pr1](https://github.com/winst0niuss/pocketbook-statistics/releases/tag/v2.3.0-pr1).
**Start by reading that issue.** Do not merge before the app has run on a Verta.

## Done

- `make qt-verta`, the second zip in CI, the updater picking its own zip, docs.
- `make test`, the Qt tests and CI pass on the commit of the pre-release.
- In an emulated hard-float system (Debian 13, Qt 6.8.2, a stand-in for
  `libinkview.so`) the daemon runs and the Overview screen fits 1072x1448.
- The QML layout tests passed once at 1072x1448 with sizes scaled up from the
  PB629. That was a temporary copy: the tests in the repository still run at
  758x1024 only.

## Not known until it runs on a Verta

- Whether the firmware's glibc is new enough: the binary needs `GLIBC_2.34`.
- Whether `libinkview.so` loads without the executable-stack setting.
- Whether the firmware's `pocketbook2` Qt plugin and its controls work with us,
  and how the screens really look.
- Whether opening a book through our script hands it to the right reader.

## What to do with the answer

- **It opens:** check `app.log` for `scene up`, `daemon: started` and
  `handover:` lines, and the photos for layout. Then remove "experimental" from
  `README.md`, `instruction.md` and `docs/CHANGELOG.md`, delete this file, merge
  and release 2.3.0 (`VERSION` already says so).
- **It does not open:** read `statistics-check.txt`, written by
  `tools/verta/StatisticsCheck.app`.
  - `GLIBC_2.xx not found`: build against an older Debian.
  - The plain start fails and the one with `execstack=2` works: a launcher
    script is needed. Mind the updater, and the daemon check that looks for the
    app's name in `/proc/<pid>/cmdline`.
  - Both start and then exit: the reason is in `app.log`.
- For another test build put `[device]` in the commit message.
- After the release delete the pre-release `v2.3.0-pr1` and its tag.
