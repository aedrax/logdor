// LogViewer plugin loaded from its real library: format selection across
// file switches, and follow-mode growth through coreSourceExtended.

#include "../../app/src/logviewerwidget.h"
#include "../../app/src/plugininterface.h"

#include <logdor/FileSource.h>
#include <logdor/LineIndexer.h>

#include <QAbstractItemModel>
#include <QComboBox>
#include <QHeaderView>
#include <QPluginLoader>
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

Opened openContent(const QString& path, const QByteArray& content)
{
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly) || f.write(content) != content.size())
        return {};
    f.close();
    auto source = FileSource::open(path);
    auto future = buildLineIndex(source);
    future.waitForFinished();
    return { source, future.result().index };
}

} // namespace

class tst_LogViewer : public QObject {
    Q_OBJECT

private slots:
    void initTestCase()
    {
        QVERIFY(m_dir.isValid());
        QPluginLoader loader(QStringLiteral(LOGVIEWER_PLUGIN_PATH));
        QVERIFY2(loader.load(), qPrintable(loader.errorString()));
        m_plugin = qobject_cast<PluginInterface*>(loader.instance());
        QVERIFY(m_plugin);
        m_viewer = m_plugin->widget()->findChild<LogViewerWidget*>();
        m_combo = m_plugin->widget()->findChild<QComboBox*>();
        QVERIFY(m_viewer);
        QVERIFY(m_combo);
        m_model = m_viewer->model();
    }

    void pickedCsvFollowsTheNewFilesSchema()
    {
        const Opened a = openContent(m_dir.filePath("a.csv"),
                                     "a,b,c\n1,2,3\n4,5,6\n");
        const Opened b = openContent(m_dir.filePath("b.csv"),
                                     "w,x,y,z\n1,2,3,4\n5,6,7,8\n");
        m_plugin->setCoreSource(a.source, a.index);
        m_plugin->setFilter(FilterOptions());

        // Pick "CSV" explicitly; the sorted combo puts it after built-ins.
        const int csv = m_combo->findText(QStringLiteral("CSV"));
        QVERIFY(csv > 0);
        m_combo->setCurrentIndex(csv);
        emit m_combo->activated(csv);
        QCOMPARE(m_model->columnCount(), 4); // No. + 3 fields

        // The new file's CSV parser is a fresh instance with its own header.
        m_plugin->setCoreSource(b.source, b.index);
        QCOMPARE(m_combo->currentText(), QStringLiteral("CSV"));
        QCOMPARE(m_model->columnCount(), 5); // No. + 4 fields

        m_combo->setCurrentIndex(0);
        emit m_combo->activated(0);
    }

    void sortSurvivesFollowGrowth()
    {
        QByteArray content;
        for (int i = 0; i < 300; ++i)
            content += "line " + QByteArray::number(i) + "\n";
        const QString path = m_dir.filePath("grow.log");
        const Opened o = openContent(path, content);
        m_plugin->setCoreSource(o.source, o.index);
        m_plugin->setFilter(FilterOptions());
        QTRY_COMPARE_WITH_TIMEOUT(m_model->rowCount(), 300, 5000);

        // No. column, clicked twice: descending.
        auto* header = m_viewer->findChild<QTableView*>()->horizontalHeader();
        emit header->sectionClicked(0);
        emit header->sectionClicked(0);
        QTRY_COMPARE_WITH_TIMEOUT(
            m_model->data(m_model->index(0, 0)).toString(),
            QStringLiteral("300"), 5000);

        {
            QFile f(path);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Append));
            f.write("line 300\nline 301\n");
        }
        auto grown = FileSource::open(path);
        auto future = extendLineIndex(grown, o.index);
        future.waitForFinished();
        m_plugin->coreSourceExtended(grown, future.result().index, 300);

        // Still descending, now over the grown file.
        QTRY_COMPARE_WITH_TIMEOUT(m_model->rowCount(), 302, 5000);
        QTRY_COMPARE_WITH_TIMEOUT(
            m_model->data(m_model->index(0, 0)).toString(),
            QStringLiteral("302"), 5000);
    }

private:
    QTemporaryDir m_dir;
    PluginInterface* m_plugin = nullptr;
    LogViewerWidget* m_viewer = nullptr;
    QComboBox* m_combo = nullptr;
    QAbstractItemModel* m_model = nullptr;
};

QTEST_MAIN(tst_LogViewer)
#include "tst_logviewer.moc"
