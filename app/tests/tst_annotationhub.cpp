#include "../src/annotationdialog.h"
#include "../src/annotationhub.h"

#include <logdor/LineIndexer.h>

#include <QAbstractButton>
#include <QButtonGroup>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

using namespace logdor;

namespace {

struct Opened {
    std::shared_ptr<FileSource> source;
    std::shared_ptr<const LineIndex> index;
};

Opened openContent(const QTemporaryDir& dir, const QString& name,
                   const QByteArray& content)
{
    const QString path = dir.filePath(name);
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly) || f.write(content) != content.size())
        return {};
    f.close();
    auto source = FileSource::open(path);
    auto future = buildLineIndex(source);
    future.waitForFinished();
    return { source, future.result().index };
}

/// An annotation on @p line with a valid anchor, as a loaded sidecar has.
Annotation anchoredAt(const Opened& o, qint64 line, const QString& note)
{
    Annotation a;
    a.id = QUuid::createUuid();
    a.startLine = line;
    a.endLine = line;
    a.note = note;
    a.createdAt = a.modifiedAt = QDateTime::currentDateTimeUtc();
    const LineAnchor anchor = makeAnchor(*o.source, *o.index, line);
    a.anchorHash = anchor.anchorHash;
    a.snippet = anchor.snippet;
    return a;
}

} // namespace

class tst_AnnotationHub : public QObject {
    Q_OBJECT

private slots:
    void addStampsEverything()
    {
        QTemporaryDir dir;
        auto o = openContent(dir, "a.log", "alpha\nbravo\ncharlie\n");
        AnnotationHub hub;
        hub.setAuthor(QStringLiteral("paul"));
        hub.beginFile(o.source, o.index, {});

        QSignalSpy changed(&hub, &AnnotationHub::annotationsChanged);
        const QUuid id = hub.addAnnotation(1, 2, QStringLiteral("note"),
                                           QStringLiteral("#ffcc00"),
                                           QStringLiteral("triage"));
        QVERIFY(!id.isNull());
        QCOMPARE(changed.count(), 1);

        const Annotation* a = hub.set().find(id);
        QVERIFY(a);
        QCOMPARE(a->author, QStringLiteral("paul"));
        QCOMPARE(a->snippet, QStringLiteral("bravo"));
        QVERIFY(!a->anchorHash.isEmpty());
        QVERIFY(a->createdAt.isValid());
        QCOMPARE(a->createdAt, a->modifiedAt);
        QVERIFY(hub.isDirty());

        // Out-of-range adds fail.
        QVERIFY(hub.addAnnotation(99, 99, "x").isNull());
        QVERIFY(hub.addAnnotation(-1, 0, "x").isNull());
    }

    void updateRestampsModified()
    {
        QTemporaryDir dir;
        auto o = openContent(dir, "a.log", "alpha\nbravo\n");
        AnnotationHub hub;
        hub.beginFile(o.source, o.index, {});
        const QUuid id = hub.addAnnotation(0, 0, QStringLiteral("v1"));
        const QDateTime created = hub.set().find(id)->modifiedAt;

        Annotation edited = *hub.set().find(id);
        edited.note = QStringLiteral("v2");
        QTest::qWait(2); // ensure the clock moves
        QVERIFY(hub.updateAnnotation(edited));
        QCOMPARE(hub.set().find(id)->note, QStringLiteral("v2"));
        QVERIFY(hub.set().find(id)->modifiedAt >= created);

        Annotation unknown = edited;
        unknown.id = QUuid::createUuid();
        QVERIFY(!hub.updateAnnotation(unknown));
        QVERIFY(hub.removeAnnotation(id));
        QVERIFY(!hub.removeAnnotation(id));
    }

    void mergeFromEmitsOnceAndReanchors()
    {
        QTemporaryDir dir;
        auto o = openContent(dir, "a.log", "alpha\nbravo\ncharlie\n");
        AnnotationHub hub;
        hub.beginFile(o.source, o.index, {});
        hub.addAnnotation(0, 0, QStringLiteral("mine"));

        // Colleague's set with a valid anchor for line 2.
        AnnotationSet theirs;
        Annotation imported;
        imported.id = QUuid::createUuid();
        imported.startLine = 2;
        imported.endLine = 2;
        imported.note = QStringLiteral("theirs");
        imported.createdAt = imported.modifiedAt = QDateTime::currentDateTimeUtc();
        const LineAnchor anchor = makeAnchor(*o.source, *o.index, 2);
        imported.anchorHash = anchor.anchorHash;
        imported.snippet = anchor.snippet;
        theirs.upsert(imported);

        QSignalSpy changed(&hub, &AnnotationHub::annotationsChanged);
        QSignalSpy reanchored(&hub, &AnnotationHub::reanchorFinished);
        hub.mergeFrom(theirs);
        QCOMPARE(changed.count(), 1);
        QCOMPARE(hub.set().size(), 2);
        QVERIFY(reanchored.wait(5000));
        QCOMPARE(reanchored.first()[0].toInt() + reanchored.first()[1].toInt(), 2);
        QCOMPARE(reanchored.first()[2].toInt(), 0); // nothing orphaned
    }

    void lineTextAndClear()
    {
        QTemporaryDir dir;
        auto o = openContent(dir, "a.log", "alpha\nbravo\n");
        AnnotationHub hub;
        hub.beginFile(o.source, o.index, {});
        QCOMPARE(hub.lineText(1), QStringLiteral("bravo"));
        QCOMPARE(hub.lineText(5), QString());
        QVERIFY(hub.hasFile());
        QVERIFY(hub.identity().isValid());

        hub.clear();
        QVERIFY(!hub.hasFile());
        QVERIFY(hub.set().isEmpty());
        QCOMPARE(hub.lineText(0), QString());
    }

    // beginFile() starts an async reanchor; its result is only applied via
    // the event loop, so edits made right after it land mid-scan.
    void editDuringReanchorIsKept()
    {
        QTemporaryDir dir;
        auto o = openContent(dir, "a.log", "alpha\nbravo\ncharlie\n");
        AnnotationSet loaded;
        const Annotation a = anchoredAt(o, 1, QStringLiteral("v1"));
        loaded.upsert(a);
        loaded.clearDirty();

        AnnotationHub hub;
        QSignalSpy reanchored(&hub, &AnnotationHub::reanchorFinished);
        hub.beginFile(o.source, o.index, loaded);
        Annotation edited = *hub.set().find(a.id);
        edited.note = QStringLiteral("v2");
        QVERIFY(hub.updateAnnotation(edited));

        QVERIFY(reanchored.wait(5000));
        QTest::qWait(50); // no stale result may land afterwards either
        QVERIFY(hub.set().find(a.id));
        QCOMPARE(hub.set().find(a.id)->note, QStringLiteral("v2"));
        QVERIFY(hub.isDirty());
    }

    void removeDuringReanchorStaysRemoved()
    {
        QTemporaryDir dir;
        auto o = openContent(dir, "a.log", "alpha\nbravo\ncharlie\n");
        AnnotationSet loaded;
        const Annotation keep = anchoredAt(o, 0, QStringLiteral("keep"));
        const Annotation drop = anchoredAt(o, 2, QStringLiteral("drop"));
        loaded.upsert(keep);
        loaded.upsert(drop);
        loaded.clearDirty();

        AnnotationHub hub;
        QSignalSpy reanchored(&hub, &AnnotationHub::reanchorFinished);
        hub.beginFile(o.source, o.index, loaded);
        QVERIFY(hub.removeAnnotation(drop.id));

        QVERIFY(reanchored.wait(5000));
        QTest::qWait(50);
        QCOMPARE(hub.set().size(), 1);
        QVERIFY(hub.set().find(keep.id));
        QVERIFY(!hub.set().find(drop.id));
    }

    void removeLastDuringReanchorStaysEmpty()
    {
        QTemporaryDir dir;
        auto o = openContent(dir, "a.log", "alpha\nbravo\n");
        AnnotationSet loaded;
        const Annotation only = anchoredAt(o, 1, QStringLiteral("only"));
        loaded.upsert(only);
        loaded.clearDirty();

        AnnotationHub hub;
        hub.beginFile(o.source, o.index, loaded);
        QVERIFY(hub.removeAnnotation(only.id));
        QTest::qWait(200); // the cancelled scan must not resurrect it
        QVERIFY(hub.set().isEmpty());
    }

    void extendFileRefreshesIdentityOfSmallFile()
    {
        QTemporaryDir dir;
        auto o = openContent(dir, "a.log", "alpha\nbravo\n");
        AnnotationHub hub;
        hub.beginFile(o.source, o.index, {});
        QVERIFY(!hub.addAnnotation(0, 0, QStringLiteral("note")).isNull());
        hub.clearDirty();
        const FileIdentity before = hub.identity();

        QFile f(dir.filePath("a.log"));
        QVERIFY(f.open(QIODevice::Append));
        f.write("charlie\n");
        f.close();
        auto grown = FileSource::open(dir.filePath("a.log"));
        auto future = buildLineIndex(grown);
        future.waitForFinished();
        // MainWindow re-saves under the new key when this reports a change.
        QVERIFY(hub.extendFile(grown, future.result().index));
        QVERIFY(hub.isDirty());

        const FileIdentity expected = computeFileIdentity(*grown);
        QCOMPARE(hub.identity().size, expected.size);
        QCOMPARE(hub.identity().prefixLength, expected.prefixLength);
        QCOMPARE(hub.identity().prefixSha256, expected.prefixSha256);
        QVERIFY(hub.identity().prefixSha256 != before.prefixSha256);
    }

    void dialogKeepsCustomColor()
    {
        AnnotationDialog dialog;
        QCOMPARE(dialog.color(), QString()); // "no color" by default

        dialog.setColor(QStringLiteral("#ffcc00")); // not a preset
        QCOMPARE(dialog.color(), QStringLiteral("#ffcc00"));

        auto* group = dialog.findChild<QButtonGroup*>();
        QVERIFY(group);
        group->button(1)->click();
        QCOMPARE(dialog.color(), AnnotationDialog::presetColors().at(1));

        dialog.setColor(QStringLiteral("#ffcc00"));
        group->button(0)->click(); // explicit "no color"
        QCOMPARE(dialog.color(), QString());

        dialog.setColor(AnnotationDialog::presetColors().at(2));
        QCOMPARE(dialog.color(), AnnotationDialog::presetColors().at(2));
    }
};

QTEST_MAIN(tst_AnnotationHub)
#include "tst_annotationhub.moc"
