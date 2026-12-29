#!/bin/sh
# For a tester whose reader does not open the app at all. When the loader
# refuses a binary nothing of ours has run yet, so app.log stays empty and the
# reader shows nothing. This starts the app with its errors going to a file, and
# once more with the setting KOReader needs on firmware 6.11.1480 and later.
#
# Copy it to applications/ beside PocketBookStatistics.app and tap it.
ROOT=/mnt/ext1
APP="$ROOT/applications/PocketBookStatistics.app"
OUT="$ROOT/statistics-check.txt"

{
    echo "== system"
    uname -srm
    ls -l /lib/ld-linux* /ebrmain/plugins/platforms /ebrmain/qml/com/pocketbook
    echo "== plain start"
    "$APP"
    rc=$?
    echo "exit code $rc"
    if [ "$rc" -ne 0 ]; then
        echo "== start with execstack=2"
        GLIBC_TUNABLES=glibc.rtld.execstack=2 "$APP"
        echo "exit code $?"
    fi
} > "$OUT" 2>&1
sync
