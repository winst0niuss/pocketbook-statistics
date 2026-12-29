/* The open-book shim: the only way anything of ours runs after a reboot, and
 * the only change this app makes that can stop a book from opening. Every
 * assertion here is about the two writes it makes to the user partition —
 * the script, and our name at the front of the application list. */
#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QTest>

#include "fixtures.h"
#include "shim.h"

namespace {

const QString kScript = QStringLiteral("/mnt/ext1/system/bin/pbstatistics-open.app");
const QString kUserExt = QStringLiteral("/mnt/ext1/system/config/extensions.cfg");
const QString kBackup =
    QStringLiteral("/mnt/ext1/system/config/extensions.cfg.pbstatistics-backup");
const QString kSysExt = QStringLiteral("/ebrmain/config/extensions.cfg");
const QString kMarker =
    QStringLiteral("/mnt/ext1/system/pocketbook-statistics/shim-default");

/* Entries look like  epub:@EPUB_file:1:reader.app,other.app:ICON_EPUB */
QString entryFor(const QByteArray &cfg, const QString &ext)
{
    for (const QString &line : QString::fromUtf8(cfg).split(QLatin1Char('\n')))
        if (line.startsWith(ext + QLatin1Char(':')))
            return line;
    return QString();
}

QStringList appsFor(const QByteArray &cfg, const QString &ext)
{
    const QStringList fields = entryFor(cfg, ext).split(QLatin1Char(':'));
    if (fields.size() < 5)
        return {};
    return fields.at(3).split(QLatin1Char(','), Qt::SkipEmptyParts);
}

} // namespace

class TestShim : public QObject {
    Q_OBJECT

private slots:
    void init()
    {
        device_ = new Device;
        /* What the firmware ships — four reading formats and one that is not
         * — and what the user partition usually holds: a single entry. */
        device_->write(kSysExt,
                       "epub:@EPUB_file:1:reader.app:ICON_EPUB\n"
                       "fb2:@FB2_file:1:reader.app:ICON_FB2\n"
                       "pdf:@PDF_file:1:pdfviewer.app,reader.app:ICON_PDF\n"
                       "djvu:@DJVU_file:1:pdfviewer.app:ICON_DJVU\n"
                       "mp3:@Music_file:1:pbaudio.app:ICON_MUSIC\n");
        device_->write(kUserExt, "epub:@EPUB_file:1:reader.app:ICON_EPUB\n");
        shim_ = new Shim;
    }
    void cleanup()
    {
        delete shim_;
        delete device_;
        shim_ = nullptr;
        device_ = nullptr;
    }

    void installsForEveryReadingFormat();
    void keepsTheReadersThatWereThere();
    void installingTwiceNamesUsOnce();
    void installedNeedsEveryFormat();
    void removeGivesTheDeviceBack();
    void removeDropsAnEntryThatWasOnlyOurs();
    void refreshReplacesAStaleScript();
    void refreshLeavesAnUpToDateScriptAlone();
    void refreshDoesNothingWhenTheShimIsNotInstalled();
    void refreshTopsUpAFormatTheOldBuildMissed();
    void refreshLeavesASwitchedOffShimOff();
    void enableByDefaultInstallsOnceAndOnlyOnce();
    void aFormatNobodyClaimsGetsAnEntryOfItsOwn();
    void aFailedWriteLeavesTheDeviceAsItWas();
    void aFailedInstallKeepsTheScriptOtherProfilesName();
    void aFullDiskLeavesTheOldScript();
    void aFullDiskLeavesTheOldEntries();

private:
    Device *device_ = nullptr;
    Shim *shim_ = nullptr;
};

void TestShim::installsForEveryReadingFormat()
{
    QVERIFY(!shim_->installed());
    QVERIFY(shim_->install());
    QVERIFY(shim_->installed());

    /* The script is the resource, verbatim, and executable — the firmware runs
     * it in place of the reader. */
    QFile shipped(QStringLiteral(":/shim/open-book.sh"));
    QVERIFY(shipped.open(QIODevice::ReadOnly));
    QCOMPARE(device_->read(kScript), shipped.readAll());
    QVERIFY(QFileInfo(device_->at(kScript)).permission(QFile::ExeOwner));

    const QByteArray cfg = device_->read(kUserExt);
    for (const QString &ext : {QStringLiteral("epub"), QStringLiteral("fb2"),
                               QStringLiteral("pdf")}) {
        const QStringList apps = appsFor(cfg, ext);
        QVERIFY2(!apps.isEmpty(), qPrintable(ext));
        /* First, or the firmware hands the book to the reader directly and
         * nothing starts the daemon. */
        QCOMPARE(apps.first(), QStringLiteral("pbstatistics-open.app"));
    }
    /* Not only the three: every reading format the device's table names is
     * intercepted too, or a day spent in a djvu goes unmeasured. */
    QCOMPARE(appsFor(cfg, QStringLiteral("djvu")).value(0),
             QStringLiteral("pbstatistics-open.app"));
    /* What is not reading stays untouched — every entry here is a format that
     * stops opening if the shim is broken, and the music player is no business
     * of ours. So does a reading format no table names: fabricating an entry
     * would put our script in front of an empty list, with nothing to hand the
     * file on to. */
    QVERIFY(entryFor(cfg, QStringLiteral("mp3")).isEmpty());
    QVERIFY(entryFor(cfg, QStringLiteral("chm")).isEmpty());
    /* Backed up before the first write. */
    QCOMPARE(device_->read(kBackup),
             QByteArrayLiteral("epub:@EPUB_file:1:reader.app:ICON_EPUB\n"));
}

/* Overwriting the application list is how KOReader once made the firmware's own
 * viewers disappear. "Open with" has to keep offering them. */
void TestShim::keepsTheReadersThatWereThere()
{
    QVERIFY(shim_->install());
    const QByteArray cfg = device_->read(kUserExt);

    QCOMPARE(appsFor(cfg, QStringLiteral("epub")),
             QStringList({QStringLiteral("pbstatistics-open.app"),
                          QStringLiteral("reader.app")}));
    /* pdf had no user entry: the firmware's own is where the readers come
     * from, and its icon and internal name come with them. */
    QCOMPARE(appsFor(cfg, QStringLiteral("pdf")),
             QStringList({QStringLiteral("pbstatistics-open.app"),
                          QStringLiteral("pdfviewer.app"),
                          QStringLiteral("reader.app")}));
    QVERIFY(entryFor(cfg, QStringLiteral("pdf")).endsWith(QStringLiteral(":ICON_PDF")));
}

void TestShim::installingTwiceNamesUsOnce()
{
    QVERIFY(shim_->install());
    QVERIFY(shim_->install());

    const QStringList apps = appsFor(device_->read(kUserExt), QStringLiteral("epub"));
    QCOMPARE(apps.count(QStringLiteral("pbstatistics-open.app")), 1);
    QCOMPARE(apps.size(), 2);
}

/* A device set up by hand — or by a build that intercepted fewer formats —
 * must read as "off", so pressing the button finishes the job instead of
 * looking done already. */
void TestShim::installedNeedsEveryFormat()
{
    QVERIFY(shim_->install());
    QVERIFY(shim_->installed());

    QByteArray cfg = device_->read(kUserExt);
    cfg.replace("pbstatistics-open.app,", ""); /* strip us from every entry */
    device_->write(kUserExt, cfg);
    QVERIFY(!shim_->installed());

    /* And the script alone is not enough either way round. */
    device_->write(kUserExt,
                   "epub:@EPUB_file:1:pbstatistics-open.app,reader.app:ICON_EPUB\n");
    QVERIFY(!shim_->installed());

    QVERIFY(shim_->install());
    QVERIFY(QFile::remove(device_->at(kScript)));
    QVERIFY(!shim_->installed());
}

void TestShim::removeGivesTheDeviceBack()
{
    QVERIFY(shim_->install());
    QVERIFY(shim_->remove());

    /* The script is shared by every profile, and each one has its own entries:
     * switching this profile off must not pull it from under the others. */
    QVERIFY(QFile::exists(device_->at(kScript)));
    const QByteArray cfg = device_->read(kUserExt);
    QVERIFY(!cfg.contains("pbstatistics-open.app"));
    /* The reader that was there before is still there... */
    QCOMPARE(appsFor(cfg, QStringLiteral("epub")),
             QStringList({QStringLiteral("reader.app")}));
    /* ...including in the entries that were copied out of the firmware's own
     * table when the user partition had none. */
    QCOMPARE(appsFor(cfg, QStringLiteral("fb2")),
             QStringList({QStringLiteral("reader.app")}));
}

/* An entry that names nothing but us is one we fabricated for a format the
 * firmware has no reader for. Left behind, it would point at a script that is
 * no longer there — so it goes with us. */
void TestShim::removeDropsAnEntryThatWasOnlyOurs()
{
    device_->write(kUserExt,
                   "epub:@EPUB_file:1:pbstatistics-open.app:ICON_EPUB\n"
                   "fb2:@FB2_file:1:pbstatistics-open.app,reader.app:ICON_FB2\n");

    QVERIFY(shim_->remove());

    const QByteArray cfg = device_->read(kUserExt);
    QVERIFY2(entryFor(cfg, QStringLiteral("epub")).isEmpty(),
             cfg.constData());
    QCOMPARE(appsFor(cfg, QStringLiteral("fb2")),
             QStringList({QStringLiteral("reader.app")}));
}

/* An app update ships a new script and nothing else ever rewrites it: two
 * releases of fixes to this file never left the repository that way. */
void TestShim::refreshReplacesAStaleScript()
{
    QVERIFY(shim_->install());
    device_->write(kScript, QByteArrayLiteral("#!/bin/sh\n# an older release\n"));

    shim_->refresh();

    QFile shipped(QStringLiteral(":/shim/open-book.sh"));
    QVERIFY(shipped.open(QIODevice::ReadOnly));
    QCOMPARE(device_->read(kScript), shipped.readAll());
    QVERIFY(QFileInfo(device_->at(kScript)).permission(QFile::ExeOwner));
}

void TestShim::refreshLeavesAnUpToDateScriptAlone()
{
    QVERIFY(shim_->install());
    QFile f(device_->at(kScript));
    QVERIFY(f.open(QIODevice::ReadWrite));
    const QDateTime old = QDateTime::currentDateTime().addSecs(-3600);
    QVERIFY(f.setFileTime(old, QFileDevice::FileModificationTime));
    f.close();

    shim_->refresh();

    QCOMPARE(QFileInfo(device_->at(kScript)).lastModified().toSecsSinceEpoch(),
             old.toSecsSinceEpoch());
}

/* refresh() runs at every startup, including on the many devices that never
 * turned the shim on. It must not install one. */
void TestShim::refreshDoesNothingWhenTheShimIsNotInstalled()
{
    const QByteArray before = device_->read(kUserExt);

    shim_->refresh();

    QVERIFY(!QFile::exists(device_->at(kScript)));
    QCOMPARE(device_->read(kUserExt), before);
}

/* A build that reads more formats than the one which installed the shim. The
 * entries it never wrote are the difference between a book that starts the
 * daemon and one that does not — and installed(), which is all-or-nothing,
 * would put the About switch at "off" for a change the user never made. */
void TestShim::refreshTopsUpAFormatTheOldBuildMissed()
{
    QVERIFY(shim_->install());
    QByteArray cfg = device_->read(kUserExt);
    cfg.replace("djvu:@DJVU_file:1:pbstatistics-open.app,",
                "djvu:@DJVU_file:1:");
    device_->write(kUserExt, cfg);
    QVERIFY(!shim_->installed());

    shim_->refresh();

    QVERIFY(shim_->installed());
    QCOMPARE(appsFor(device_->read(kUserExt), QStringLiteral("djvu")),
             QStringList({QStringLiteral("pbstatistics-open.app"),
                          QStringLiteral("pdfviewer.app")}));
}

/* The other side of that: a shim the user has just switched off must stay off.
 * remove() leaves the shared script where it is, so this is the ordinary
 * switched-off device — the script still there, no entry naming us — where
 * writing the entries back would overrule the one thing the user did ask for. */
void TestShim::refreshLeavesASwitchedOffShimOff()
{
    QVERIFY(shim_->install());
    QByteArray cfg = device_->read(kUserExt);
    cfg.replace("pbstatistics-open.app,", "");
    device_->write(kUserExt, cfg);

    shim_->refresh();

    QVERIFY2(!device_->read(kUserExt).contains("pbstatistics-open.app"),
             device_->read(kUserExt).constData());
}

/* Nothing of ours starts at boot, so a device where the shim was never
 * installed measures only what happens while the app is open — and someone who
 * installs a reading tracker and sees an empty evening has no way of guessing
 * there was a switch. It goes in on the first run, and the decision is taken
 * once ever: turning it off again holds. */
void TestShim::enableByDefaultInstallsOnceAndOnlyOnce()
{
    QVERIFY(!shim_->installed());

    shim_->enableByDefault();

    QVERIFY(shim_->installed());
    QVERIFY(QFileInfo::exists(device_->at(kMarker)));

    QVERIFY(shim_->remove());
    shim_->enableByDefault();

    QVERIFY(!shim_->installed());
    /* Off for this profile; the script stays for the others. */
    QVERIFY(QFile::exists(device_->at(kScript)));
}

/* A format neither the user partition nor the firmware names: the entry is
 * fabricated, because without one the shim would never be asked to open it. */
void TestShim::aFormatNobodyClaimsGetsAnEntryOfItsOwn()
{
    device_->write(kSysExt, "epub:@EPUB_file:1:reader.app:ICON_EPUB\n");
    device_->write(kUserExt, QByteArray());

    QVERIFY(shim_->install());

    const QByteArray cfg = device_->read(kUserExt);
    QCOMPARE(entryFor(cfg, QStringLiteral("pdf")),
             QStringLiteral("pdf:@PDF_file:1:pbstatistics-open.app:ICON_PDF"));
    QVERIFY(shim_->installed());
}

/* Every path above the handover is failure-tolerant, because a shim that does
 * not reach its last line is a book that will not open. A script written but
 * an extensions.cfg that could not be is the worst of both, so it rolls back. */
void TestShim::aFailedWriteLeavesTheDeviceAsItWas()
{
    const QByteArray before = device_->read(kUserExt);
    QFile cfg(device_->at(kUserExt));
    QVERIFY(cfg.setPermissions(QFile::ReadOwner));

    const bool ok = shim_->install();

    QVERIFY(cfg.setPermissions(QFile::ReadOwner | QFile::WriteOwner));
    if (!ok) {
        QVERIFY2(!QFile::exists(device_->at(kScript)),
                 "the script must not outlive the entries that name it");
        QCOMPARE(device_->read(kUserExt), before);
    } else {
        /* Running as root, where a read-only file is still writable. */
        QVERIFY(shim_->installed());
    }
}

/* The script is shared: another profile's entries may name it already, and
 * taking it away on this one's failure would stop that user's books opening. */
void TestShim::aFailedInstallKeepsTheScriptOtherProfilesName()
{
    QVERIFY(shim_->install());
    const QByteArray script = device_->read(kScript);
    /* Another profile signs in: its own extensions.cfg, and it is read-only. */
    device_->write(kUserExt, "epub:@EPUB_file:1:reader.app:ICON_EPUB\n");
    QFile cfg(device_->at(kUserExt));
    QVERIFY(cfg.setPermissions(QFile::ReadOwner));

    const bool ok = shim_->install();

    QVERIFY(cfg.setPermissions(QFile::ReadOwner | QFile::WriteOwner));
    if (ok)
        QSKIP("running as root, where a read-only file is still writable");
    QCOMPARE(device_->read(kScript), script);
}

/* A script cut short never reaches its handover line, so a refresh that cannot
 * finish has to leave the one that works. */
void TestShim::aFullDiskLeavesTheOldScript()
{
    QVERIFY(shim_->install());
    const QByteArray old = "#!/bin/sh\nexec /ebrmain/bin/reader.app \"$@\"\n";
    device_->write(kScript, old);

    withFilesCappedAt(1024, [this] { shim_->refresh(); });
    QCOMPARE(device_->read(kScript), old);

    withFilesCappedAt(1024, [this] { QVERIFY(!shim_->install()); });
    QCOMPARE(device_->read(kScript), old);

    /* With room again the next start brings it up to date, still executable. */
    shim_->refresh();
    QVERIFY(device_->read(kScript) != old);
    QVERIFY(QFileInfo(device_->at(kScript)).permission(QFile::ExeOwner));
}

/* The same for the table: half an extensions.cfg is formats with no reader. */
void TestShim::aFullDiskLeavesTheOldEntries()
{
    QVERIFY(shim_->install());
    const QByteArray before = device_->read(kUserExt);

    withFilesCappedAt(20, [this] { QVERIFY(!shim_->remove()); });
    QCOMPARE(device_->read(kUserExt), before);

    /* Past Qt's 16 KB write buffer a short write is reported another way. */
    const QByteArray large = before + "#" + QByteArray(30000, 'x') + "\n";
    device_->write(kUserExt, large);
    withFilesCappedAt(20000, [this] { QVERIFY(!shim_->remove()); });
    QCOMPARE(device_->read(kUserExt), large);
}

QTEST_GUILESS_MAIN(TestShim)
#include "tst_shim.moc"
