#include "logviewerwidget.h"

#include "annotationdialog.h"
#include "annotationhub.h"
#include "histogramstrip.h"
#include "timesettings.h"

#include <QFileDialog>
#include <QFontMetrics>
#include <QHeaderView>
#include <QJsonArray>
#include <QItemSelectionModel>
#include <QLabel>
#include <QMenu>
#include <QScrollBar>
#include <QTableView>
#include <QVBoxLayout>

#include <algorithm>

using namespace logdor;

namespace {

// m_lastSelection is kept sorted and unique: the note menu builds its runs
// from it, and lines from plugins or saved state carry no such promise.
QList<int> normalizedSelection(QList<int> lines)
{
    std::sort(lines.begin(), lines.end());
    lines.erase(std::unique(lines.begin(), lines.end()), lines.end());
    return lines;
}

} // namespace

LogViewerWidget::LogViewerWidget(QWidget* parent)
    : QWidget(parent)
    , m_view(new QTableView(this))
    , m_statusStrip(new QLabel(this))
    , m_model(new LogTableModel(this))
{
    m_histogramStrip = new HistogramStrip(this);
    m_histogramStrip->hide();

    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    layout->addWidget(m_histogramStrip);
    layout->addWidget(m_view);
    layout->addWidget(m_statusStrip);

    m_statusStrip->setStyleSheet(
        "QLabel { background-color: #FFB6C1; color: black; padding: 3px; }");
    m_statusStrip->hide();

    m_view->setModel(m_model);
    m_view->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_view->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_view->setSortingEnabled(false); // sorting is driven manually (off-thread)
    m_view->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_view->setShowGrid(false);
    m_view->setAlternatingRowColors(true);
    m_view->verticalHeader()->setVisible(false);
    const QFontMetrics fm(m_view->font());
    m_view->verticalHeader()->setDefaultSectionSize(fm.height() + 4);
    m_view->verticalHeader()->setSectionResizeMode(QHeaderView::Fixed);
    m_view->horizontalHeader()->setSectionsClickable(true);
    m_view->horizontalHeader()->setSortIndicatorShown(true);
    m_view->horizontalHeader()->setSortIndicator(-1, Qt::AscendingOrder);

    m_view->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_view, &QWidget::customContextMenuRequested,
            this, &LogViewerWidget::onContextMenuRequested);
    connect(m_view->selectionModel(), &QItemSelectionModel::selectionChanged,
            this, &LogViewerWidget::onSelectionChanged);
    connect(m_view->horizontalHeader(), &QHeaderView::sectionClicked,
            this, &LogViewerWidget::onHeaderClicked);
    connect(&m_scanWatcher, &QFutureWatcherBase::finished,
            this, &LogViewerWidget::onScanFinished);
    connect(&m_extractWatcher, &QFutureWatcherBase::finished,
            this, &LogViewerWidget::onExtractFinished);
    connect(&m_sortWatcher, &QFutureWatcherBase::finished,
            this, &LogViewerWidget::onSortFinished);
    connect(&m_histogramWatcher, &QFutureWatcherBase::finished, this, [this]() {
        if (m_histogramWatcher.future().isCanceled())
            return;
        m_histogramStrip->setHistogram(m_histogramWatcher.result());
    });
    connect(m_histogramStrip, &HistogramStrip::timeRangeSelected,
            this, &LogViewerWidget::timeRangeRequested);
    connect(m_histogramStrip, &HistogramStrip::timeClicked, this,
            [this](qint64 utcMs) {
                // Jump to the first visible row at or past the clicked time.
                const int column = histogramTimeColumn();
                const auto data = column >= 0 ? m_columnCache.column(column)
                                              : nullptr;
                if (!data || m_model->hasRowOrder()
                    || (m_index && data->lineCount() != m_index->lineCount()))
                    return;
                const auto& rows = m_model->rowSet();
                for (qint64 row = 0; row < rows.size(); ++row) {
                    qint64 ms = 0;
                    if (data->intAt(rows.sourceLine(row), &ms) && ms >= utcMs) {
                        const QModelIndex target = m_model->index(int(row), 0);
                        m_view->scrollTo(target,
                                         QAbstractItemView::PositionAtCenter);
                        m_view->selectRow(int(row));
                        return;
                    }
                }
            });

    // Extracted timestamp epochs depend on the assumed zone: rebuild them
    // and re-apply the filter (the scan landing re-sorts if sorted).
    connect(&TimeSettings::instance(), &TimeSettings::assumedZoneChanged,
            this, [this]() {
                if (!m_source || !m_index)
                    return;
                m_timeContext
                    = TimeSettings::instance().contextForFile(m_source->filePath());
                m_extractWatcher.cancel();
                m_sortWatcher.cancel();
                m_columnCache.clear();
                applyFilter(m_lastOptions);
            });
}

LogViewerWidget::~LogViewerWidget()
{
    m_scanWatcher.cancel();
    m_extractWatcher.cancel();
    m_sortWatcher.cancel();
}

void LogViewerWidget::setCoreSource(std::shared_ptr<FileSource> source,
                                    std::shared_ptr<const LineIndex> index)
{
    // Cancel before swapping so late results can't resurrect the old file.
    m_scanWatcher.cancel();
    m_extractWatcher.cancel();
    m_sortWatcher.cancel();
    m_source = std::move(source);
    m_index = std::move(index);
    m_timeContext = TimeSettings::instance().contextForFile(
        m_source ? m_source->filePath() : QString());
    m_columnCache.clear();
    m_lineConstraint.reset(); // constraints don't survive a file switch
    m_activeQuery.reset();
    m_scanAfterExtract = false;
    m_sortAfterExtract = false;
    m_tailScanSplice = -1;
    m_tailExtractSplice = -1;
    m_fullScanPending = false;
    m_deferredSource.reset();
    m_deferredIndex.reset();
    m_deferredFirstNewLine = -1;
    m_pinnedForExtend = false;
    m_sortColumn = -1;
    clearSortIndicator();
    m_statusStrip->hide();
    m_lastSelection.clear();
    m_pendingRestore.reset(); // a stale restore must never hit the new file
    m_pendingScrollLine = -1;
    m_syncing = true;
    m_model->setSource(m_source, m_index, m_parser);
    m_syncing = false;
    m_histogramAfterExtract = false;
    m_histogramWatcher.cancel();
    m_histogramStrip->clearHistogram();
    m_histogramStrip->clearBrush();
    if (m_source && m_index && !m_lastOptions.query.isEmpty())
        applyFilter(m_lastOptions);
    else
        refreshHistogram();
}

void LogViewerWidget::extendCoreSource(std::shared_ptr<FileSource> source,
                                       std::shared_ptr<const LineIndex> index,
                                       qint64 firstNewLine)
{
    if (!m_source || !m_index || !m_parser || !source || !index) {
        setCoreSource(std::move(source), std::move(index));
        return;
    }
    firstNewLine = std::max<qint64>(0, firstNewLine);

    // A new filter's full pass (its extract, then its scan) is running over
    // the previous snapshot. Let it finish and apply this growth after it
    // lands: restarting it on every tick could starve it on a big, busy file,
    // and a tail scan now would append to the previous filter's rows.
    const bool fullPassRunning = m_fullScanPending
        || (m_scanAfterExtract && !m_extractWatcher.future().isCanceled());
    if (fullPassRunning && m_tailScanSplice < 0 && m_tailExtractSplice < 0
        && m_sortColumn < 0 && !m_pendingRestore) {
        m_deferredFirstNewLine = m_deferredIndex
            ? std::min(m_deferredFirstNewLine, firstNewLine)
            : firstNewLine;
        m_deferredSource = std::move(source);
        m_deferredIndex = std::move(index);
        return;
    }

    // If an earlier extension's tail work never landed, the visible rows lag
    // more than one splice behind - a fresh full filter is the simple truth.
    const bool interrupted = m_tailScanSplice >= 0 || m_tailExtractSplice >= 0
        || fullPassRunning;
    m_scanWatcher.cancel();
    m_extractWatcher.cancel();
    m_tailScanSplice = -1;
    m_tailExtractSplice = -1;

    auto* scrollBar = m_view->verticalScrollBar();
    m_pinnedForExtend = scrollBar->value() >= scrollBar->maximum();

    m_source = std::move(source);
    m_index = std::move(index);

    if (interrupted || m_sortColumn >= 0 || m_pendingRestore) {
        // Sorted views re-sort over a full rescan; the follow UI pauses
        // follow while a sort is active, so this is the rare path.
        m_syncing = true;
        m_model->setSource(m_source, m_index, m_parser);
        m_syncing = false;
        applyFilter(m_lastOptions);
        return;
    }

    const bool passthrough = m_lastOptions.query.trimmed().isEmpty()
        && !m_extraPredicate && !m_columnPredicate && !m_lineConstraint;
    if (passthrough) {
        m_syncing = true;
        m_model->extendSource(m_source, m_index, firstNewLine,
                              logdor::RowSet::all(m_index->lineCount()));
        restoreSelectionSilently();
        m_syncing = false;
        if (m_pinnedForExtend)
            m_view->scrollToBottom();
        refreshHistogram();
        return;
    }

    bool needsSeverity = false;
    const QList<int> columns = filterColumns(&needsSeverity);
    if (!columns.isEmpty() || needsSeverity) {
        // The cached columns (query's and column predicate's) cover only the
        // old lines; tail-extract them and splice before scanning. If the
        // cache is missing a column outright, take the full path.
        const bool cacheComplete = m_columnCache.missing(columns).isEmpty()
            && (!needsSeverity || m_columnCache.hasSeverity());
        if (!cacheComplete) {
            applyFilter(m_lastOptions);
            return;
        }
        m_tailExtractSplice = firstNewLine;
        m_extractWatcher.setFuture(extractColumns(
            m_source, m_index, m_parser, columns, needsSeverity,
            m_timeContext, kDefaultFilterChunkLines, firstNewLine));
        return;
    }

    startTailScan(firstNewLine);
}

void LogViewerWidget::setParser(std::shared_ptr<const FormatParser> parser)
{
    m_parser = std::move(parser);
    m_extractWatcher.cancel();
    m_sortWatcher.cancel();
    m_columnCache.clear(); // columns are parser-specific
    m_activeQuery.reset();
    m_sortColumn = -1;
    clearSortIndicator();
    m_syncing = true;
    m_model->setSource(m_source, m_index, m_parser);
    m_syncing = false;
    configureColumns();
}

void LogViewerWidget::configureColumns()
{
    if (!m_parser)
        return;
    auto* header = m_view->horizontalHeader();
    header->setSectionResizeMode(QHeaderView::ResizeToContents);
    const auto schema = m_parser->schema();
    for (int i = 0; i < schema.size(); ++i) {
        if (schema[i].hint == FieldHint::Message)
            header->setSectionResizeMode(i + 1, QHeaderView::Stretch);
    }
}

void LogViewerWidget::exportVisibleRows()
{
    QString selectedFilter;
    const QString path = QFileDialog::getSaveFileName(
        this, tr("Export Visible Rows"), QString(),
        tr("Text (*.txt);;CSV (*.csv)"), &selectedFilter);
    if (path.isEmpty())
        return;

    ExportRequest request;
    request.outPath = path;
    request.format = selectedFilter.contains(QStringLiteral("*.csv"))
            || path.endsWith(QStringLiteral(".csv"), Qt::CaseInsensitive)
        ? ExportFormat::Csv
        : ExportFormat::Text;

    auto* watcher = new QFutureWatcher<ExportResult>(this);
    connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher]() {
        watcher->deleteLater();
        if (watcher->future().isCanceled())
            return;
        const ExportResult result = watcher->result();
        showStatusStrip(result.error.isEmpty()
                            ? tr("Exported %L1 rows in %2 ms")
                                  .arg(result.rowsWritten)
                                  .arg(result.elapsedMs)
                            : result.error);
    });
    watcher->setFuture(exportRows(m_source, m_index, m_parser,
                                  m_model->rowSet(), m_model->rowOrder(),
                                  std::move(request)));
}

int LogViewerWidget::histogramTimeColumn() const
{
    if (!m_parser)
        return -1;
    const auto schema = m_parser->schema();
    for (int i = 0; i < schema.size(); ++i) {
        if (schema[i].hint == FieldHint::Timestamp)
            return i;
    }
    for (int i = 0; i < schema.size(); ++i) {
        if (schema[i].type == FieldType::DateTime)
            return i;
    }
    return -1;
}

void LogViewerWidget::setHistogramVisible(bool visible)
{
    m_histogramStrip->setVisible(visible);
    if (visible)
        refreshHistogram();
    else
        m_histogramWatcher.cancel();
}

void LogViewerWidget::refreshHistogram()
{
    if (!m_histogramStrip->isVisibleTo(this) || !m_source || !m_index
        || !m_parser)
        return;
    const int column = histogramTimeColumn();
    if (column < 0) {
        m_histogramStrip->clearHistogram(); // renders "No timestamps"
        return;
    }
    const bool wantSeverity = m_parser->colorsBySeverity();
    if (m_extractWatcher.isRunning()) {
        // Don't fight an extraction already in flight; rebucket after it.
        m_histogramAfterExtract = true;
        return;
    }
    if (ensureColumns({ column }, wantSeverity)) {
        m_histogramAfterExtract = true;
        return; // continues in onExtractFinished
    }
    m_histogramWatcher.cancel();
    m_histogramWatcher.setFuture(scanHistogram(
        m_model->rowSet(), m_columnCache.column(column),
        wantSeverity ? m_columnCache.severity() : nullptr));
}

void LogViewerWidget::showStatusStrip(const QString& message)
{
    m_statusStrip->setText(message);
    m_statusStrip->show();
}

void LogViewerWidget::clearSortIndicator()
{
    m_view->horizontalHeader()->setSortIndicator(-1, Qt::AscendingOrder);
}

void LogViewerWidget::setAnnotationHub(AnnotationHub* hub)
{
    m_annotationHub = hub;
    m_model->setAnnotationHub(hub);
}

void LogViewerWidget::onContextMenuRequested(const QPoint& pos)
{
    QMenu menu(this);
    const QModelIndex clicked = m_view->indexAt(pos);
    addFilterActions(&menu, clicked);

    if (!menu.isEmpty())
        menu.addSeparator();
    QAction* timelineAction = menu.addAction(tr("Show Timeline"));
    timelineAction->setCheckable(true);
    timelineAction->setChecked(m_histogramStrip->isVisibleTo(this));
    connect(timelineAction, &QAction::triggered, this,
            [this](bool on) { setHistogramVisible(on); });

    if (clicked.isValid() && m_source && m_index) {
        const qint64 line = m_model->sourceLineForRow(clicked.row());
        if (line >= 0) {
            const QString text = QString::fromUtf8(
                m_source->read(m_index->offsetOf(line),
                               m_index->lengthOf(line)))
                                     .trimmed();
            if (!text.isEmpty()) {
                QAction* highlightAction
                    = menu.addAction(tr("Highlight lines like this"));
                connect(highlightAction, &QAction::triggered, this,
                        [this, text]() { emit highlightRequested(text); });
            }
        }
    }

    if (m_source && m_index && m_parser && m_model->rowCount() > 0) {
        QAction* exportAction = menu.addAction(tr("Export Visible Rows..."));
        connect(exportAction, &QAction::triggered, this,
                [this]() { exportVisibleRows(); });
    }

    if (m_annotationHub && m_annotationHub->hasFile()) {
        if (!menu.isEmpty())
            menu.addSeparator();

        // Add: one annotation per contiguous run of the selection (annotating
        // a scattered selection as one min..max range would cover unselected
        // lines).
        QList<QPair<qint64, qint64>> runs;
        for (int line : std::as_const(m_lastSelection)) {
            if (!runs.isEmpty() && runs.last().second + 1 == line)
                runs.last().second = line;
            else
                runs.append({ line, line });
        }
        QAction* addAction = menu.addAction(
            runs.size() > 1 ? tr("Add note to %1 sections...").arg(runs.size())
                            : tr("Add note..."));
        addAction->setEnabled(!runs.isEmpty());
        connect(addAction, &QAction::triggered, this, [this, runs]() {
            AnnotationDialog dialog(this);
            if (dialog.exec() != QDialog::Accepted || dialog.note().isEmpty())
                return;
            for (const auto& run : runs)
                m_annotationHub->addAnnotation(run.first, run.second,
                                               dialog.note(), dialog.color(),
                                               dialog.tag());
        });

        // Edit/Remove for annotations covering the clicked line.
        const qint64 clickedLine =
            clicked.isValid() ? m_model->sourceLineForRow(clicked.row()) : -1;
        const auto annotations = clickedLine >= 0
            ? m_annotationHub->set().annotationsAtLine(clickedLine)
            : QList<logdor::Annotation>();

        if (!annotations.isEmpty()) {
            menu.addSeparator();
            const auto label = [](const logdor::Annotation& annotation) {
                QString text = annotation.note.left(40).simplified();
                if (annotation.note.size() > 40)
                    text += QStringLiteral("...");
                return text;
            };
            const auto editAnnotation = [this](logdor::Annotation annotation) {
                AnnotationDialog dialog(this);
                dialog.setNote(annotation.note);
                dialog.setColor(annotation.color);
                dialog.setTag(annotation.tag);
                if (dialog.exec() != QDialog::Accepted)
                    return;
                annotation.note = dialog.note();
                annotation.color = dialog.color();
                annotation.tag = dialog.tag();
                m_annotationHub->updateAnnotation(std::move(annotation));
            };

            if (annotations.size() == 1) {
                const logdor::Annotation annotation = annotations.first();
                connect(menu.addAction(tr("Edit note...")), &QAction::triggered,
                        this, [editAnnotation, annotation]() { editAnnotation(annotation); });
                connect(menu.addAction(tr("Remove note")), &QAction::triggered,
                        this, [this, annotation]() {
                            m_annotationHub->removeAnnotation(annotation.id);
                        });
            } else {
                QMenu* editMenu = menu.addMenu(tr("Edit note"));
                QMenu* removeMenu = menu.addMenu(tr("Remove note"));
                for (const auto& annotation : annotations) {
                    connect(editMenu->addAction(label(annotation)),
                            &QAction::triggered, this,
                            [editAnnotation, annotation]() { editAnnotation(annotation); });
                    connect(removeMenu->addAction(label(annotation)),
                            &QAction::triggered, this, [this, annotation]() {
                                m_annotationHub->removeAnnotation(annotation.id);
                            });
                }
            }
        }
    }

    if (!menu.isEmpty())
        menu.exec(m_view->viewport()->mapToGlobal(pos));
}

void LogViewerWidget::addFilterActions(QMenu* menu, const QModelIndex& clicked)
{
    // Column 0 is "No." - not a schema field.
    if (!m_parser || !clicked.isValid() || clicked.column() < 1)
        return;
    const QList<logdor::FieldSchema> schema = m_parser->schema();
    const int fieldColumn = clicked.column() - 1;
    if (fieldColumn >= schema.size())
        return;

    const QString value = clicked.data(Qt::DisplayRole).toString();
    const QString include = buildQueryTerm(schema[fieldColumn], value, false);
    if (include.isEmpty())
        return; // inexpressible, e.g. non-numeric text in an Integer column
    const QString exclude = buildQueryTerm(schema[fieldColumn], value, true);

    const auto label = [](QString term) {
        term = term.simplified();
        if (term.size() > 48)
            term = term.left(48) + QStringLiteral("...");
        return term.replace(u'&', QStringLiteral("&&")); // menu mnemonics
    };
    connect(menu->addAction(tr("Filter: %1").arg(label(include))),
            &QAction::triggered, this,
            [this, include]() { emit filterTermRequested(include); });
    connect(menu->addAction(tr("Exclude: %1").arg(label(exclude))),
            &QAction::triggered, this,
            [this, exclude]() { emit filterTermRequested(exclude); });

    // Timestamp cells: range filters from this row's time. The cell text
    // round-trips as a query literal under the same zone/reference-year
    // rules the column was extracted with; suppressed when it doesn't parse.
    if (schema[fieldColumn].type == logdor::FieldType::DateTime) {
        const QString after = buildQueryTerm(schema[fieldColumn], value,
                                             logdor::QueryCmp::Ge,
                                             m_timeContext);
        if (!after.isEmpty())
            connect(menu->addAction(tr("Filter: at or after this time")),
                    &QAction::triggered, this,
                    [this, after]() { emit filterTermRequested(after); });
        const QString before = buildQueryTerm(schema[fieldColumn], value,
                                              logdor::QueryCmp::Le,
                                              m_timeContext);
        if (!before.isEmpty())
            connect(menu->addAction(tr("Filter: at or before this time")),
                    &QAction::triggered, this,
                    [this, before]() { emit filterTermRequested(before); });
    }
}

//=== Filtering ===============================================================

void LogViewerWidget::applyFilter(const FilterOptions& options)
{
    m_lastOptions = options;
    if (!m_source || !m_index || !m_parser)
        return;

    m_activeQuery.reset();
    m_scanAfterExtract = false;

    if (options.inQueryMode && !options.query.isEmpty()) {
        QueryError error;
        m_activeQuery = CompiledQuery::compile(
            options.query, m_parser->schema(),
            options.caseSensitivity, {}, &error, m_timeContext);
        if (!m_activeQuery) {
            // Keep the previous rows; surface the schema-aware message.
            showStatusStrip(tr("Query error: %1").arg(error.message));
            emit queryError(error.message, int(error.position));
            return;
        }
    }
    m_statusStrip->hide();
    bool needsSeverity = false;
    const QList<int> columns = filterColumns(&needsSeverity);
    if ((!columns.isEmpty() || needsSeverity)
        && ensureColumns(columns, needsSeverity)) {
        m_scanAfterExtract = true;
        return; // scan continues in onExtractFinished
    }
    if (m_tailExtractSplice >= 0) {
        // A follow-mode tail extract for the previous filter is in flight;
        // when it lands it would splice that filter's rows over this scan.
        m_extractWatcher.cancel();
        m_tailExtractSplice = -1;
    }
    startScan();
}

void LogViewerWidget::setExtraPredicate(
    std::function<bool(qint64, QByteArrayView)> predicate, bool refilter)
{
    m_extraPredicate = std::move(predicate);
    if (refilter && m_source && m_index)
        applyFilter(m_lastOptions);
}

void LogViewerWidget::setLineConstraint(
    std::shared_ptr<const std::vector<qint32>> sortedLines)
{
    if (sortedLines && sortedLines->empty())
        sortedLines.reset();
    m_lineConstraint = std::move(sortedLines);
    if (m_source && m_index)
        applyFilter(m_lastOptions);
}

void LogViewerWidget::setColumnPredicate(QList<int> columns,
                                         bool needsSeverity,
                                         ColumnPredicate predicate,
                                         bool refilter)
{
    m_columnPredicate = std::move(predicate);
    m_predicateColumns = m_columnPredicate ? std::move(columns) : QList<int>();
    m_predicateNeedsSeverity = m_columnPredicate && needsSeverity;
    if (refilter && m_source && m_index)
        applyFilter(m_lastOptions);
}

QList<int> LogViewerWidget::filterColumns(bool* needsSeverity) const
{
    QList<int> columns;
    *needsSeverity = m_predicateNeedsSeverity;
    if (m_activeQuery) {
        columns = m_activeQuery->referencedColumns();
        *needsSeverity = *needsSeverity || m_activeQuery->needsSeverity();
    }
    for (int col : m_predicateColumns) {
        if (!columns.contains(col))
            columns.append(col);
    }
    return columns;
}

bool LogViewerWidget::ensureColumns(const QList<int>& columns, bool needsSeverity)
{
    // A cached column shorter than the index is stale - the file grew via a
    // passthrough extend that doesn't splice the cache. Re-extract it in
    // full rather than read past its end.
    QList<int> missing;
    for (int col : columns) {
        const auto cached = m_columnCache.column(col);
        if (!cached || cached->lineCount() != m_index->lineCount())
            missing.append(col);
    }
    const bool severityMissing = needsSeverity
        && !(m_columnCache.hasSeverity()
             && qint64(m_columnCache.severity()->size())
                 == m_index->lineCount());
    if (missing.isEmpty() && !severityMissing)
        return false;
    m_extractWatcher.cancel();
    // A cancelled follow-mode tail extract must not make this full extract
    // splice onto its cached head.
    m_tailExtractSplice = -1;
    m_extractWatcher.setFuture(extractColumns(m_source, m_index, m_parser,
                                              missing, severityMissing,
                                              m_timeContext));
    return true;
}

void LogViewerWidget::onExtractFinished()
{
    if (m_extractWatcher.future().isCanceled())
        return;
    const ColumnScanResult result = m_extractWatcher.future().result();

    if (m_tailExtractSplice >= 0) {
        // Follow mode: splice each tail column onto its cached head, then
        // run the tail scan over the completed cache.
        const qint64 splice = m_tailExtractSplice;
        m_tailExtractSplice = -1;
        for (auto it = result.columns.begin(); it != result.columns.end();
             ++it) {
            const auto head = m_columnCache.column(it.key());
            m_columnCache.insert(
                it.key(), std::make_shared<const ColumnData>(
                              ColumnData::appended(*head, splice, *it.value())));
        }
        if (result.severity) {
            const auto head = m_columnCache.severity();
            auto merged = std::make_shared<std::vector<quint8>>();
            merged->reserve(size_t(splice) + result.severity->size());
            merged->insert(merged->end(), head->begin(),
                           head->begin() + splice);
            merged->insert(merged->end(), result.severity->begin(),
                           result.severity->end());
            m_columnCache.setSeverity(std::move(merged));
        }
        startTailScan(splice);
        return;
    }

    m_columnCache.insert(result);
    if (m_scanAfterExtract) {
        m_scanAfterExtract = false;
        startScan();
    }
    if (m_sortAfterExtract) {
        m_sortAfterExtract = false;
        startSort();
    }
    if (m_histogramAfterExtract) {
        m_histogramAfterExtract = false;
        refreshHistogram();
    }
}

void LogViewerWidget::startTailScan(qint64 spliceLine)
{
    m_scanWatcher.cancel();
    m_tailScanSplice = spliceLine;
    const qint64 firstLine
        = std::max<qint64>(0, spliceLine - m_lastOptions.contextLinesBefore);
    LineFilter filter = buildLineFilter();
    m_scanWatcher.setFuture(scanFilter(m_source, m_index, std::move(filter),
                                       kDefaultFilterChunkLines, firstLine));
}

void LogViewerWidget::finishTailScan(qint64 spliceLine,
                                     const FilterScanResult& result)
{
    // Keep only rows at or past the splice; context rows the tail scan
    // found below it were already decided by the old scan (minor boundary
    // wobble around new matches' backward context is accepted).
    std::vector<qint32> tailLines;
    tailLines.reserve(size_t(result.rows.size()));
    for (qint64 row = 0; row < result.rows.size(); ++row) {
        const qint64 line = result.rows.sourceLine(row);
        if (line >= spliceLine)
            tailLines.push_back(qint32(line));
    }
    RowSet spliced = RowSet::appended(m_model->rowSet(), spliceLine,
                                      std::move(tailLines),
                                      m_index->lineCount());

    m_syncing = true;
    m_model->extendSource(m_source, m_index, spliceLine, std::move(spliced));
    restoreSelectionSilently();
    m_syncing = false;
    if (m_pinnedForExtend)
        m_view->scrollToBottom();
    refreshHistogram();
}

void LogViewerWidget::startScan()
{
    m_scanWatcher.cancel();
    m_tailScanSplice = -1;
    m_fullScanPending = true;

    LineFilter filter = buildLineFilter();
    m_scanWatcher.setFuture(scanFilter(m_source, m_index, std::move(filter)));
}

LineFilter LogViewerWidget::buildLineFilter() const
{
    LineFilter filter;
    if (m_activeQuery) {
        filter.fieldQuery = m_activeQuery;
        filter.columns = m_columnCache.snapshot(
            m_activeQuery->referencedColumns(), m_activeQuery->needsSeverity());
    } else if (!m_lastOptions.inQueryMode) {
        filter.query = m_lastOptions.query;
        filter.regexMode = m_lastOptions.inRegexMode;
    }
    filter.caseSensitive = m_lastOptions.caseSensitivity == Qt::CaseSensitive;
    filter.invert = m_lastOptions.invertFilter;
    filter.contextBefore = m_lastOptions.contextLinesBefore;
    filter.contextAfter = m_lastOptions.contextLinesAfter;

    // Compose: line constraint (membership) AND plugin chrome predicate.
    if (m_lineConstraint) {
        auto constraint = m_lineConstraint;
        auto chrome = m_extraPredicate;
        filter.extraPredicate = [constraint, chrome](qint64 line,
                                                     QByteArrayView raw) {
            if (!std::binary_search(constraint->begin(), constraint->end(),
                                    qint32(line)))
                return false;
            return !chrome || chrome(line, raw);
        };
    } else {
        filter.extraPredicate = m_extraPredicate;
    }

    if (m_columnPredicate) {
        // AND the column predicate in, over a snapshot of the cache taken
        // now (the scan starts only once its columns are extracted).
        const logdor::ColumnSnapshot columns = m_columnCache.snapshot(
            m_predicateColumns, m_predicateNeedsSeverity);
        // Lines the snapshot covers; a column not cached yet covers none, so
        // the predicate never reads past (or without) its data.
        qint64 rows = m_index ? m_index->lineCount() : 0;
        if (!columns.covers(m_predicateColumns, m_predicateNeedsSeverity))
            rows = 0;
        for (const auto& data : columns.columns)
            rows = std::min(rows, data->lineCount());
        if (columns.severity)
            rows = std::min(rows, qint64(columns.severity->size()));
        auto previous = std::move(filter.extraPredicate);
        filter.extraPredicate = [previous, predicate = m_columnPredicate,
                                 columns, rows](qint64 line, QByteArrayView raw) {
            if (previous && !previous(line, raw))
                return false;
            return line < rows && predicate(line, columns);
        };
    }
    return filter;
}

void LogViewerWidget::onScanFinished()
{
    if (m_scanWatcher.future().isCanceled())
        return;
    const FilterScanResult result = m_scanWatcher.future().result();

    if (m_tailScanSplice >= 0) {
        const qint64 splice = m_tailScanSplice;
        m_tailScanSplice = -1;
        finishTailScan(splice, result);
        return;
    }

    m_fullScanPending = false;
    m_syncing = true;
    m_model->setRowSet(result.rows); // clears any sort order
    m_syncing = false;

    if (m_pendingRestore) {
        applyPendingRestore();
    } else if (m_sortColumn >= 0) {
        // Row set changed under an active sort: re-sort (re-extracting the
        // key column if the cache was invalidated), then restore selection
        // when the order lands.
        requestSort();
    } else {
        m_syncing = true;
        restoreSelectionSilently();
        m_syncing = false;
        applyPendingScroll();
    }

    refreshHistogram();
    emit filterApplied(result.matchCount, result.elapsedMs);

    if (m_deferredIndex) {
        // Growth that arrived during this pass: apply it as a tail update.
        auto source = std::exchange(m_deferredSource, nullptr);
        auto index = std::exchange(m_deferredIndex, nullptr);
        const qint64 firstNewLine = std::exchange(m_deferredFirstNewLine, -1);
        extendCoreSource(std::move(source), std::move(index), firstNewLine);
    }
}

//=== Sorting =================================================================

void LogViewerWidget::onHeaderClicked(int section)
{
    if (!m_source || !m_index || !m_parser)
        return;

    // Cycle: ascending -> descending -> natural order.
    if (m_sortColumn == section) {
        if (m_sortOrder == Qt::AscendingOrder) {
            m_sortOrder = Qt::DescendingOrder;
        } else {
            m_sortColumn = -1;
            clearSortIndicator();
            m_syncing = true;
            m_model->setRowOrder({});
            restoreSelectionSilently();
            m_syncing = false;
            return;
        }
    } else {
        m_sortColumn = section;
        m_sortOrder = Qt::AscendingOrder;
    }
    m_view->horizontalHeader()->setSortIndicator(m_sortColumn, m_sortOrder);
    requestSort();
}

void LogViewerWidget::requestSort()
{
    if (!m_parser || m_sortColumn < 0)
        return;

    if (m_sortColumn == 0) {
        // The No. column: natural or reversed-natural, no keys needed.
        startSort();
        return;
    }

    if (m_tailExtractSplice >= 0) {
        // Follow-mode tail work is in flight and the query's cached columns
        // are short of the grown index: refilter in full, which re-sorts
        // when its scan lands.
        m_extractWatcher.cancel();
        m_tailExtractSplice = -1;
        applyFilter(m_lastOptions);
        return;
    }

    const int schemaColumn = m_sortColumn - 1;
    const auto schema = m_parser->schema();
    if (schemaColumn >= schema.size())
        return;
    const bool severityKind = schema[schemaColumn].hint == FieldHint::SeverityName;
    if (ensureColumns(severityKind ? QList<int>() : QList<int>{ schemaColumn },
                      severityKind)) {
        m_sortAfterExtract = true;
        return; // sort continues in onExtractFinished
    }
    startSort();
}

void LogViewerWidget::startSort()
{
    m_sortWatcher.cancel();

    if (m_sortColumn == 0) {
        // Natural order needs no scan at all.
        std::vector<qint32> order;
        if (m_sortOrder == Qt::DescendingOrder) {
            order.resize(size_t(m_model->rowSet().size()));
            for (size_t i = 0; i < order.size(); ++i)
                order[i] = qint32(order.size() - 1 - i);
        }
        m_syncing = true;
        m_model->setRowOrder(std::move(order));
        restoreSelectionSilently();
        m_syncing = false;
        applyPendingScroll();
        return;
    }

    const int schemaColumn = m_sortColumn - 1;
    const auto schema = m_parser->schema();
    SortKeyKind kind = SortKeyKind::Text;
    if (schema[schemaColumn].hint == FieldHint::SeverityName)
        kind = SortKeyKind::Severity;
    else if (schema[schemaColumn].type == FieldType::Integer)
        kind = SortKeyKind::Integer;
    else if (schema[schemaColumn].type == FieldType::DateTime) {
        // Temporal order via the extracted epochs; when nothing parsed
        // (unknown format), lexicographic text keeps the old behavior.
        const auto column = m_columnCache.column(schemaColumn);
        if (column && column->validIntCount() > 0)
            kind = SortKeyKind::Integer;
    }

    m_sortWatcher.setFuture(sortRows(m_model->rowSet(), kind,
                                     m_columnCache.column(schemaColumn),
                                     m_columnCache.severity()));
}

void LogViewerWidget::onSortFinished()
{
    if (m_sortWatcher.future().isCanceled() || m_sortColumn < 0)
        return;
    SortResult result = m_sortWatcher.future().result();
    if (qint64(result.order.size()) != m_model->rowSet().size())
        return; // row set changed since the sort started; a re-sort is queued

    if (m_sortOrder == Qt::DescendingOrder)
        std::reverse(result.order.begin(), result.order.end());

    m_syncing = true;
    m_model->setRowOrder(std::move(result.order));
    restoreSelectionSilently();
    m_syncing = false;
    applyPendingScroll();
}

//=== Per-file view state =====================================================

QJsonObject LogViewerWidget::saveViewState() const
{
    QJsonObject state;
    if (!m_lastSelection.isEmpty()) {
        QJsonArray selection;
        for (int line : m_lastSelection)
            selection.append(line);
        state.insert(QStringLiteral("selection"), selection);
    }
    if (m_sortColumn >= 0) {
        state.insert(QStringLiteral("sortColumn"), m_sortColumn);
        state.insert(QStringLiteral("sortOrder"), int(m_sortOrder));
    }
    const QModelIndex top = m_view->indexAt(QPoint(0, 0));
    if (top.isValid()) {
        const qint64 line = m_model->sourceLineForRow(top.row());
        if (line >= 0)
            state.insert(QStringLiteral("firstVisibleLine"), double(line));
    }
    return state;
}

void LogViewerWidget::restoreViewState(const QJsonObject& state)
{
    PendingViewState pending;
    pending.sortColumn = state.value(QLatin1String("sortColumn")).toInt(-1);
    pending.sortOrder = Qt::SortOrder(
        state.value(QLatin1String("sortOrder")).toInt(int(Qt::AscendingOrder)));

    QList<int> selection;
    const QJsonArray lines = state.value(QLatin1String("selection")).toArray();
    for (const QJsonValue& line : lines)
        selection.append(line.toInt());
    // restoreSelectionSilently() re-applies this after every row-set swap.
    m_lastSelection = normalizedSelection(std::move(selection));

    m_pendingScrollLine =
        qint64(state.value(QLatin1String("firstVisibleLine")).toDouble(-1));
    m_pendingRestore = pending;
}

void LogViewerWidget::applyPendingRestore()
{
    const PendingViewState pending = *m_pendingRestore;
    m_pendingRestore.reset();

    m_syncing = true;
    restoreSelectionSilently();
    m_syncing = false;

    if (pending.sortColumn >= 0) {
        m_sortColumn = pending.sortColumn;
        m_sortOrder = pending.sortOrder;
        m_view->horizontalHeader()->setSortIndicator(m_sortColumn, m_sortOrder);
        requestSort(); // scroll follows in onSortFinished
        return;
    }
    applyPendingScroll();
}

void LogViewerWidget::applyPendingScroll()
{
    if (m_pendingScrollLine < 0)
        return;
    int row = m_model->rowForSourceLine(m_pendingScrollLine);
    if (row < 0 && !m_model->hasRowOrder())
        row = nearestRowForSourceLine(m_pendingScrollLine);
    if (row >= 0)
        m_view->scrollTo(m_model->index(row, 0),
                         QAbstractItemView::PositionAtTop);
    m_pendingScrollLine = -1;
}

int LogViewerWidget::nearestRowForSourceLine(qint64 line) const
{
    // Natural order only: row positions are ascending in source line, so the
    // first row at-or-after the target is the nearest survivor.
    const logdor::RowSet& rows = m_model->rowSet();
    if (rows.size() == 0)
        return -1;
    qint64 lo = 0;
    qint64 hi = rows.size() - 1;
    while (lo < hi) {
        const qint64 mid = lo + (hi - lo) / 2;
        if (rows.sourceLine(mid) < line)
            lo = mid + 1;
        else
            hi = mid;
    }
    return int(lo);
}

//=== Selection sync ==========================================================

void LogViewerWidget::restoreSelectionSilently()
{
    // Caller holds m_syncing.
    if (m_lastSelection.isEmpty())
        return;
    m_view->selectionModel()->select(selectionForSourceLines(m_lastSelection),
                                     QItemSelectionModel::Select
                                         | QItemSelectionModel::Rows);
}

QItemSelection
LogViewerWidget::selectionForSourceLines(const QList<int>& sourceLines) const
{
    // One select() per row is quadratic in QItemSelectionModel (each call
    // merges into the existing ranges and emits selectionChanged), so build
    // contiguous row ranges and select them in one call.
    std::vector<int> rows;
    rows.reserve(size_t(sourceLines.size()));
    for (int line : sourceLines) {
        const int row = m_model->rowForSourceLine(line);
        if (row >= 0)
            rows.push_back(row);
    }
    std::sort(rows.begin(), rows.end());
    rows.erase(std::unique(rows.begin(), rows.end()), rows.end());

    QItemSelection result;
    for (size_t i = 0; i < rows.size();) {
        size_t j = i;
        while (j + 1 < rows.size() && rows[j + 1] == rows[j] + 1)
            ++j;
        result.append(QItemSelectionRange(m_model->index(rows[i], 0),
                                          m_model->index(rows[j], 0)));
        i = j + 1;
    }
    return result;
}

void LogViewerWidget::onSelectionChanged()
{
    if (m_syncing)
        return;
    QList<int> lines;
    const auto rows = m_view->selectionModel()->selectedRows();
    lines.reserve(rows.size());
    for (const QModelIndex& index : rows) {
        const qint64 line = m_model->sourceLineForRow(index.row());
        if (line >= 0)
            lines.append(int(line));
    }
    std::sort(lines.begin(), lines.end());
    m_lastSelection = lines;
    emit linesSelected(lines);
}

void LogViewerWidget::selectSourceLines(const QList<int>& sourceLines)
{
    m_syncing = true;
    const QItemSelection rows = selectionForSourceLines(sourceLines);
    m_view->selectionModel()->select(rows,
                                     QItemSelectionModel::ClearAndSelect
                                         | QItemSelectionModel::Rows);
    const int firstRow = rows.isEmpty() ? -1 : rows.first().top();
    if (firstRow >= 0)
        m_view->scrollTo(m_model->index(firstRow, 0),
                         QAbstractItemView::PositionAtCenter);
    m_lastSelection = normalizedSelection(sourceLines);
    m_syncing = false;
}
