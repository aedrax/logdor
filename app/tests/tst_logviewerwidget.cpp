#include "../src/logviewerwidget.h"

#include <logdor/FormatRegistry.h>
#include <logdor/LineIndexer.h>
#include <logdor/LogcatParser.h>

#include <QElapsedTimer>
#include <QHeaderView>
#include <QJsonArray>
#include <QSignalSpy>
#include <QTableView>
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

bool waitForScan(LogViewerWidget& widget, int timeoutMs = 5000)
{
    QSignalSpy spy(&widget, &LogViewerWidget::filterApplied);
    return spy.wait(timeoutMs);
}

// Append to the file, reopen, extend the index, and deliver the growth to
// the widget the way PluginManager::extendCoreSource would.
Opened growFile(const QString& path, const Opened& old,
                const QByteArray& bytes, LogViewerWidget& widget)
{
    {
        QFile f(path);
        if (!f.open(QIODevice::WriteOnly | QIODevice::Append)
            || f.write(bytes) != bytes.size())
            return {};
    }
    auto source = FileSource::open(path);
    auto future = extendLineIndex(source, old.index);
    future.waitForFinished();
    const qint64 firstNewLine
        = old.index->lineCount() == 0 || old.index->lastLineTerminated()
        ? old.index->lineCount()
        : old.index->lineCount() - 1;
    Opened grown { source, future.result().index };
    widget.extendCoreSource(grown.source, grown.index, firstNewLine);
    return grown;
}

// The logcat parser, counting parseLine calls.
class CountingLogcat : public FormatParser {
public:
    mutable std::atomic<int> parseCalls { 0 };
    std::shared_ptr<const FormatParser> inner = parserById(u"logcat");

    QString id() const override { return QStringLiteral("counting-logcat"); }
    QString displayName() const override { return inner->displayName(); }
    QList<FieldSchema> schema() const override { return inner->schema(); }
    bool colorsBySeverity() const override { return true; }
    void parseLine(QByteArrayView raw, ParsedRow& out) const override
    {
        ++parseCalls;
        inner->parseLine(raw, out);
    }
    bool matchesStructure(QByteArrayView raw) const override
    {
        return inner->matchesStructure(raw);
    }
};

// Logcat chrome as a column predicate: level from the severity vector.
LogViewerWidget::ColumnPredicate levelIs(Severity wanted)
{
    return [wanted](qint64 line, const ColumnSnapshot& columns) {
        return Severity((*columns.severity)[size_t(line)]) == wanted;
    };
}

} // namespace

class tst_LogViewerWidget : public QObject {
    Q_OBJECT

private slots:
    void lineConstraintNarrowsAndLifts()
    {
        QTemporaryDir dir;
        QByteArray content;
        for (int i = 0; i < 20; ++i)
            content += "line " + QByteArray::number(i) + "\n";
        auto o = openContent(dir, "c.log", content);

        LogViewerWidget widget;
        widget.setParser(parserById(u"plaintext"));
        widget.setCoreSource(o.source, o.index);
        QCOMPARE(widget.model()->rowCount(), 20);

        // Constrain to three lines.
        {
            QSignalSpy spy(&widget, &LogViewerWidget::filterApplied);
            widget.setLineConstraint(
                std::make_shared<std::vector<qint32>>(std::vector<qint32> { 2, 5, 9 }));
            QVERIFY(spy.wait(5000));
        }
        QCOMPARE(widget.model()->rowCount(), 3);
        QCOMPARE(widget.model()->sourceLineForRow(0), qint64(2));
        QCOMPARE(widget.model()->sourceLineForRow(2), qint64(9));

        // Constraint composes with the text filter (AND).
        {
            QSignalSpy spy(&widget, &LogViewerWidget::filterApplied);
            widget.applyFilter(FilterOptions(QStringLiteral("line 5")));
            QVERIFY(spy.wait(5000));
        }
        QCOMPARE(widget.model()->rowCount(), 1);
        QCOMPARE(widget.model()->sourceLineForRow(0), qint64(5));

        // Empty payload lifts it (filter still applies).
        {
            QSignalSpy spy(&widget, &LogViewerWidget::filterApplied);
            widget.setLineConstraint(
                std::make_shared<std::vector<qint32>>());
            QVERIFY(spy.wait(5000));
        }
        QCOMPARE(widget.model()->rowCount(), 1); // "line 5" text filter alone

        {
            QSignalSpy spy(&widget, &LogViewerWidget::filterApplied);
            widget.applyFilter(FilterOptions());
            QVERIFY(spy.wait(5000));
        }
        QCOMPARE(widget.model()->rowCount(), 20);
    }

    void extendPassthroughAppendsInPlace()
    {
        QTemporaryDir dir;
        auto o = openContent(dir, "grow.log", "a\nb\nc\n");
        LogViewerWidget widget;
        widget.setParser(parserById(u"plaintext"));
        widget.setCoreSource(o.source, o.index);
        QCOMPARE(widget.model()->rowCount(), 3);

        QSignalSpy inserted(widget.model(), &QAbstractItemModel::rowsInserted);
        QSignalSpy reset(widget.model(), &QAbstractItemModel::modelReset);
        growFile(dir.filePath("grow.log"), o, "d\ne\n", widget);
        QCOMPARE(widget.model()->rowCount(), 5); // synchronous in passthrough
        QCOMPARE(inserted.count(), 1);           // pure append, no reset
        QCOMPARE(reset.count(), 0);
        QCOMPARE(widget.model()->sourceLineForRow(4), qint64(4));
    }

    void extendTextFilterSplicesTail()
    {
        QTemporaryDir dir;
        auto o = openContent(dir, "filt.log", "match one\nskip\nmatch two\n");
        LogViewerWidget widget;
        widget.setParser(parserById(u"plaintext"));
        widget.setCoreSource(o.source, o.index);
        widget.applyFilter(FilterOptions(QStringLiteral("match")));
        QVERIFY(waitForScan(widget));
        QCOMPARE(widget.model()->rowCount(), 2);

        growFile(dir.filePath("filt.log"), o, "skip too\nmatch three\n",
                 widget);
        QTRY_COMPARE_WITH_TIMEOUT(widget.model()->rowCount(), 3, 5000);
        QCOMPARE(widget.model()->sourceLineForRow(2), qint64(4));
    }

    void extendReevaluatesUnterminatedLine()
    {
        QTemporaryDir dir;
        auto o = openContent(dir, "unterm.log", "one\ntw");
        LogViewerWidget widget;
        widget.setParser(parserById(u"plaintext"));
        widget.setCoreSource(o.source, o.index);
        widget.applyFilter(FilterOptions(QStringLiteral("two")));
        QVERIFY(waitForScan(widget));
        QCOMPARE(widget.model()->rowCount(), 0); // "tw" does not match yet

        growFile(dir.filePath("unterm.log"), o, "o\nother\n", widget);
        QTRY_COMPARE_WITH_TIMEOUT(widget.model()->rowCount(), 1, 5000);
        QCOMPARE(widget.model()->sourceLineForRow(0), qint64(1)); // now "two"
    }

    void extendQueryModeSplicesColumns()
    {
        QTemporaryDir dir;
        const QByteArray head
            = "01-01 10:00:00.000 100 1 E Tag: boom\n"
              "01-01 10:00:01.000 100 1 I Tag: fine\n"
              "01-01 10:00:02.000 100 1 E Tag: boom again\n";
        auto o = openContent(dir, "q.log", head);
        LogViewerWidget widget;
        widget.setParser(parserById(u"logcat"));
        widget.setCoreSource(o.source, o.index);
        widget.applyFilter(FilterOptions(QStringLiteral("level:error"), 0, 0,
                                         Qt::CaseInsensitive, false,
                                         /*queryMode=*/true));
        QVERIFY(waitForScan(widget));
        QCOMPARE(widget.model()->rowCount(), 2);

        growFile(dir.filePath("q.log"), o,
                 "01-01 10:00:03.000 100 1 I Tag: quiet\n"
                 "01-01 10:00:04.000 100 1 E Tag: boom three\n",
                 widget);
        QTRY_COMPARE_WITH_TIMEOUT(widget.model()->rowCount(), 3, 5000);
        QCOMPARE(widget.model()->sourceLineForRow(2), qint64(4));
    }

    void queryOnNewColumnDuringTailExtract()
    {
        QTemporaryDir dir;
        auto o = openContent(dir, "t.log",
                             "01-01 10:00:00.000 100 1 E Tag: boom\n"
                             "01-01 10:00:01.000 100 1 I Tag: fine\n");
        LogViewerWidget widget;
        widget.setParser(parserById(u"logcat"));
        widget.setCoreSource(o.source, o.index);
        widget.applyFilter(FilterOptions(QStringLiteral("level:error"), 0, 0,
                                         Qt::CaseInsensitive, false,
                                         /*queryMode=*/true));
        QVERIFY(waitForScan(widget));

        // Growth starts a tail extract; a query on a column that is not
        // cached yet cancels it and must run as a plain full extract.
        growFile(dir.filePath("t.log"), o,
                 "01-01 10:00:02.000 100 1 W Tag: boom later\n", widget);
        QSignalSpy applied(&widget, &LogViewerWidget::filterApplied);
        widget.applyFilter(FilterOptions(QStringLiteral("message:later"), 0, 0,
                                         Qt::CaseInsensitive, false,
                                         /*queryMode=*/true));
        QTRY_VERIFY_WITH_TIMEOUT(!applied.isEmpty(), 5000);
        QTest::qWait(100); // let any stale tail work land
        QCOMPARE(widget.model()->rowCount(), 1);
        QCOMPARE(widget.model()->sourceLineForRow(0), qint64(2));
    }

    void textFilterDuringTailExtract()
    {
        QTemporaryDir dir;
        auto o = openContent(dir, "u.log",
                             "01-01 10:00:00.000 100 1 E Tag: boom\n"
                             "01-01 10:00:01.000 100 1 I Tag: fine\n");
        LogViewerWidget widget;
        widget.setParser(parserById(u"logcat"));
        widget.setCoreSource(o.source, o.index);
        widget.applyFilter(FilterOptions(QStringLiteral("level:error"), 0, 0,
                                         Qt::CaseInsensitive, false,
                                         /*queryMode=*/true));
        QVERIFY(waitForScan(widget));

        growFile(dir.filePath("u.log"), o,
                 "01-01 10:00:02.000 100 1 E Tag: boom later\n", widget);
        // A text filter needs no columns; the pending tail extract must not
        // later splice the old query's rows over its result.
        QSignalSpy applied(&widget, &LogViewerWidget::filterApplied);
        widget.applyFilter(FilterOptions(QStringLiteral("fine"), 0, 0,
                                         Qt::CaseInsensitive, false,
                                         /*queryMode=*/false));
        QTRY_VERIFY_WITH_TIMEOUT(!applied.isEmpty(), 5000);
        QTest::qWait(100);
        QCOMPARE(widget.model()->rowCount(), 1);
        QCOMPARE(widget.model()->sourceLineForRow(0), qint64(1));
    }

    void growthDuringFullScanKeepsNewFilter_data()
    {
        QTest::addColumn<QString>("first");
        QTest::addColumn<QString>("second");
        QTest::addColumn<bool>("queryMode");
        QTest::newRow("text") << "boom" << "fine" << false;
        QTest::newRow("query") << "level:error" << "level:info" << true;
    }

    void growthDuringFullScanKeepsNewFilter()
    {
        QFETCH(QString, first);
        QFETCH(QString, second);
        QFETCH(bool, queryMode);
        QTemporaryDir dir;
        auto o = openContent(dir, "g.log",
                             "01-01 10:00:00.000 100 1 E Tag: boom\n"
                             "01-01 10:00:01.000 100 1 I Tag: fine\n"
                             "01-01 10:00:02.000 100 1 E Tag: boom\n");
        LogViewerWidget widget;
        widget.setParser(parserById(u"logcat"));
        widget.setCoreSource(o.source, o.index);
        const auto options = [&](const QString& q) {
            return FilterOptions(q, 0, 0, Qt::CaseInsensitive, false, queryMode);
        };
        widget.applyFilter(options(first));
        QVERIFY(waitForScan(widget));
        QCOMPARE(widget.model()->rowCount(), 2);

        // The new filter's full scan is still in flight when growth lands.
        widget.applyFilter(options(second));
        const auto grown = growFile(dir.filePath("g.log"), o,
                 "01-01 10:00:03.000 100 1 I Tag: fine again\n", widget);
        // A second growth before the scan lands merges with the first.
        growFile(dir.filePath("g.log"), grown,
                 "01-01 10:00:04.000 100 1 E Tag: boom\n"
                 "01-01 10:00:05.000 100 1 I Tag: fine thrice\n", widget);
        QTest::qWait(300);
        QTRY_COMPARE_WITH_TIMEOUT(widget.model()->rowCount(), 3, 5000);
        QCOMPARE(widget.model()->sourceLineForRow(0), qint64(1));
        QCOMPARE(widget.model()->sourceLineForRow(1), qint64(3));
        QCOMPARE(widget.model()->sourceLineForRow(2), qint64(5));
    }

    void columnPredicateNeverReparses()
    {
        QTemporaryDir dir;
        QByteArray content;
        for (int i = 0; i < 200; ++i)
            content += "01-01 10:00:00.000 100 1 " + QByteArray(i % 4 ? "I" : "E")
                + " Tag" + QByteArray::number(i % 3) + ": line\n";
        auto o = openContent(dir, "p.log", content);
        auto parser = std::make_shared<CountingLogcat>();
        LogViewerWidget widget; // never shown: only scans parse
        widget.setParser(parser);
        widget.setCoreSource(o.source, o.index);
        widget.applyFilter(FilterOptions());
        QVERIFY(waitForScan(widget));

        widget.setColumnPredicate({}, true, levelIs(Severity::Error));
        QVERIFY(waitForScan(widget));
        QCOMPARE(widget.model()->rowCount(), 50);
        QTest::qWait(100); // let any other extract (histogram) settle
        const int levelsExtracted = parser->parseCalls;

        // Changing the chrome reads the cached severity: no parse at all.
        widget.setColumnPredicate({}, true, levelIs(Severity::Info));
        QVERIFY(waitForScan(widget));
        QCOMPARE(widget.model()->rowCount(), 150);
        QCOMPARE(int(parser->parseCalls), levelsExtracted);

        const auto tagIs = [](const char* tag) {
            return [tag](qint64 line, const ColumnSnapshot& columns) {
                return columns.columns.value(LogcatParser::Tag)->stringAt(line)
                    == QByteArrayView(tag);
            };
        };
        // A newly needed column is extracted once...
        widget.setColumnPredicate({ LogcatParser::Tag }, false, tagIs("Tag1"));
        QVERIFY(waitForScan(widget));
        QCOMPARE(widget.model()->rowCount(), 67);
        const int tagsExtracted = parser->parseCalls;
        // ...and reused after that.
        widget.setColumnPredicate({ LogcatParser::Tag }, false, tagIs("Tag2"));
        QVERIFY(waitForScan(widget));
        QCOMPARE(widget.model()->rowCount(), 66);
        QCOMPARE(int(parser->parseCalls), tagsExtracted);
    }

    void columnPredicateCoversFollowGrowth()
    {
        QTemporaryDir dir;
        auto o = openContent(dir, "f.log",
                             "01-01 10:00:00.000 100 1 E Tag: boom\n"
                             "01-01 10:00:01.000 100 1 I Tag: fine\n");
        LogViewerWidget widget;
        widget.setParser(parserById(u"logcat"));
        widget.setCoreSource(o.source, o.index);
        widget.setColumnPredicate({}, true, levelIs(Severity::Error));
        widget.applyFilter(FilterOptions()); // text mode, no query
        QVERIFY(waitForScan(widget));
        QCOMPARE(widget.model()->rowCount(), 1);

        // New lines need their severity extracted before the tail scan
        // reads it; a short severity vector would be read past its end.
        growFile(dir.filePath("f.log"), o,
                 "01-01 10:00:02.000 100 1 E Tag: boom again\n"
                 "01-01 10:00:03.000 100 1 I Tag: fine again\n", widget);
        QTRY_COMPARE_WITH_TIMEOUT(widget.model()->rowCount(), 2, 5000);
        QCOMPARE(widget.model()->sourceLineForRow(1), qint64(2));
    }

    void selectionFromOutsideIsNormalized()
    {
        QTemporaryDir dir;
        auto o = openContent(dir, "s.log", "a\nb\nc\nd\ne\n");
        LogViewerWidget widget;
        widget.setParser(parserById(u"plaintext"));
        widget.setCoreSource(o.source, o.index);
        widget.applyFilter(FilterOptions());
        QVERIFY(waitForScan(widget));

        // A plugin may send lines unsorted or repeated; one contiguous run
        // must stay one run (one note, not several).
        widget.selectSourceLines({ 3, 1, 2, 2 });
        const QJsonArray saved
            = widget.saveViewState().value(QLatin1String("selection")).toArray();
        QCOMPARE(saved, QJsonArray({ 1, 2, 3 }));
    }

    void viewStateRoundTrip()
    {
        QTemporaryDir dir;
        QByteArray content;
        for (int i = 0; i < 50; ++i)
            content += "line " + QByteArray::number(i) + "\n";
        auto o = openContent(dir, "r.log", content);

        LogViewerWidget widget;
        widget.setParser(parserById(u"plaintext"));
        widget.setCoreSource(o.source, o.index);
        {
            QSignalSpy spy(&widget, &LogViewerWidget::filterApplied);
            widget.applyFilter(FilterOptions());
            QVERIFY(spy.wait(5000));
        }

        // Select two lines and sort by No. descending.
        widget.selectSourceLines({ 7, 8 });
        auto* header = widget.tableView()->horizontalHeader();
        emit header->sectionClicked(0); // ascending (natural, synchronous)
        emit header->sectionClicked(0); // descending
        QTRY_VERIFY(widget.model()->hasRowOrder());
        QCOMPARE(widget.model()->sourceLineForRow(0), qint64(49));

        const QJsonObject state = widget.saveViewState();
        QVERIFY(state.contains(QLatin1String("selection")));
        QCOMPARE(state.value(QLatin1String("sortColumn")).toInt(), 0);

        // Close the file: everything view-related is wiped.
        widget.setCoreSource(nullptr, nullptr);
        QCOMPARE(widget.model()->rowCount(), 0);

        // Reopen and restore; the pending state applies when the scan lands.
        widget.setCoreSource(o.source, o.index);
        widget.restoreViewState(state);
        {
            QSignalSpy spy(&widget, &LogViewerWidget::filterApplied);
            widget.applyFilter(FilterOptions());
            QVERIFY(spy.wait(5000));
        }
        QTRY_VERIFY(widget.model()->hasRowOrder()); // sort restored
        QCOMPARE(widget.model()->sourceLineForRow(0), qint64(49));

        QList<int> selected;
        const auto rows = widget.tableView()->selectionModel()->selectedRows();
        for (const QModelIndex& index : rows)
            selected.append(int(widget.model()->sourceLineForRow(index.row())));
        std::sort(selected.begin(), selected.end());
        QCOMPARE(selected, QList<int>({ 7, 8 }));
    }

    void largeSelectionRestoreIsFast()
    {
        // Switching back to a file whose saved selection covers many
        // non-adjacent lines must not stall the GUI thread.
        constexpr int lineCount = 40000;
        QTemporaryDir dir;
        QByteArray content;
        for (int i = 0; i < lineCount; ++i)
            content += "line " + QByteArray::number(i) + "\n";
        auto o = openContent(dir, "big.log", content);

        QJsonArray lines;
        for (int i = 0; i < lineCount; i += 2)
            lines.append(i);
        QJsonObject state;
        state.insert(QStringLiteral("selection"), lines);

        LogViewerWidget widget;
        widget.setParser(parserById(u"plaintext"));
        widget.setCoreSource(o.source, o.index);
        widget.restoreViewState(state);

        QElapsedTimer timer;
        timer.start();
        {
            QSignalSpy spy(&widget, &LogViewerWidget::filterApplied);
            widget.applyFilter(FilterOptions());
            QVERIFY(spy.wait(60000));
        }
        const qint64 ms = timer.elapsed();
        QCOMPARE(widget.tableView()->selectionModel()->selectedRows().size(),
                 lineCount / 2);
        QVERIFY2(ms < 2000, qPrintable(QStringLiteral("restore took %1 ms").arg(ms)));
    }

    void staleRestoreClearedByNewFile()
    {
        QTemporaryDir dir;
        auto a = openContent(dir, "a.log", QByteArray("x\ny\nz\n"));
        auto b = openContent(dir, "b.log", QByteArray("1\n2\n3\n4\n"));

        LogViewerWidget widget;
        widget.setParser(parserById(u"plaintext"));
        widget.setCoreSource(a.source, a.index);

        QJsonObject state;
        state.insert(QStringLiteral("sortColumn"), 0);
        state.insert(QStringLiteral("sortOrder"), int(Qt::DescendingOrder));
        widget.restoreViewState(state);

        // The switch must drop the pending restore before b's first scan.
        widget.setCoreSource(b.source, b.index);
        {
            QSignalSpy spy(&widget, &LogViewerWidget::filterApplied);
            widget.applyFilter(FilterOptions());
            QVERIFY(spy.wait(5000));
        }
        QVERIFY(!widget.model()->hasRowOrder());
        QCOMPARE(widget.model()->sourceLineForRow(0), qint64(0));
    }

    void constraintClearedOnNewFile()
    {
        QTemporaryDir dir;
        auto a = openContent(dir, "a.log", QByteArray("x\ny\nz\n"));
        auto b = openContent(dir, "b.log", QByteArray("1\n2\n3\n4\n"));

        LogViewerWidget widget;
        widget.setParser(parserById(u"plaintext"));
        widget.setCoreSource(a.source, a.index);
        {
            QSignalSpy spy(&widget, &LogViewerWidget::filterApplied);
            widget.setLineConstraint(
                std::make_shared<std::vector<qint32>>(std::vector<qint32> { 0 }));
            QVERIFY(spy.wait(5000));
        }
        QCOMPARE(widget.model()->rowCount(), 1);

        widget.setCoreSource(b.source, b.index);
        QCOMPARE(widget.model()->rowCount(), 4); // constraint gone
    }
};

QTEST_MAIN(tst_LogViewerWidget)
#include "tst_logviewerwidget.moc"
