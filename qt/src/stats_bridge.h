#pragma once

#include <QObject>
#include <QString>
#include <QVariantMap>

struct sqlite3;

/* Bridge between QML and the existing C modules (tracker/stats_db). */
class StatsBridge : public QObject {
    Q_OBJECT

public:
    explicit StatsBridge(QObject *parent = nullptr);
    ~StatsBridge() override;

    /* Who the screens are showing: {known, id, name}. The reader keeps every
     * user's reading in one database and one `current` link says which of them
     * is signed in; this is that, resolved on every call, because the process
     * can outlive a change of user. When it cannot be told, `known` is false
     * and every aggregate below comes back empty — nobody else's figures stand
     * in for it. */
    Q_INVOKABLE QVariantMap profile();
    Q_INVOKABLE QVariantMap overall();
    Q_INVOKABLE QVariantMap currentBook();
    Q_INVOKABLE QVariantMap month(int year, int mon);
    /* A whole year as one map, for the streak screen: `days` holds one entry
     * per day from 1 January (0 not read, 1 read), beside the two streaks and
     * the day tracking started. */
    Q_INVOKABLE QVariantMap year(int y);
    /* The two all-time figures on the Overview can be set by hand, for reading
     * this app never saw — before it was installed, or on another reader. The
     * argument is what the card should show; the difference from the measured
     * figure is what gets stored, so later reading still adds to it. A negative
     * value clears the adjustment and the card goes back to the measurement.
     *
     * Nothing else moves: the offsets live in `meta`, never in a session row,
     * and are added in where these two cards are built and nowhere else. */
    Q_INVOKABLE void setTotalHours(double hours);
    Q_INVOKABLE void setBooksFinished(int books);

    /* Hands a book back to the firmware's reader. `path` is the `filePath` of
     * a currentBook() map — a file that was on disk when the map was built.
     * False means it is not there any more, or the firmware has no OpenBook;
     * either way nothing happened and the screen stays. */
    Q_INVOKABLE bool openBook(const QString &path);

private:
    /* Reads the firmware's current state and folds it into our DB before a
     * screen aggregates it, so a tab never shows what the daemon last happened
     * to poll. */
    void catchUp();
    /* The active profile's id, PROFILE_UNKNOWN when it cannot be told. */
    int activeProfile(QString *name = nullptr) const;

    sqlite3 *db_ = nullptr;
};
