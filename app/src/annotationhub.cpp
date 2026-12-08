#include "annotationhub.h"

AnnotationHub::AnnotationHub(QObject* parent)
    : QObject(parent)
{
    m_author = qEnvironmentVariable("USER");
    if (m_author.isEmpty())
        m_author = qEnvironmentVariable("USERNAME");

    connect(&m_reanchorWatcher, &QFutureWatcherBase::finished,
            this, &AnnotationHub::onReanchorFinished);
}

void AnnotationHub::beginFile(std::shared_ptr<logdor::FileSource> source,
                              std::shared_ptr<const logdor::LineIndex> index,
                              logdor::AnnotationSet loaded)
{
    m_reanchorWatcher.cancel();
    m_reanchorPending = false;
    m_source = std::move(source);
    m_index = std::move(index);
    m_identity = logdor::computeFileIdentity(*m_source);
    m_set = std::move(loaded);
    emit annotationsChanged();
    if (!m_set.isEmpty())
        startReanchor();
}

void AnnotationHub::clear()
{
    m_reanchorWatcher.cancel();
    m_reanchorPending = false;
    m_source.reset();
    m_index.reset();
    m_identity = {};
    m_set = {};
    emit annotationsChanged();
}

void AnnotationHub::startReanchor()
{
    if (!m_source || !m_index || m_set.isEmpty())
        return;
    m_reanchorWatcher.cancel();
    m_reanchorWatcher.setFuture(
        logdor::reanchorAnnotations(m_set, m_source, m_index));
    m_reanchorPending = true;
}

void AnnotationHub::restartPendingReanchor()
{
    // The scan works on a copy of the set; applying its result would undo
    // the edit just made. Rescan the edited set instead.
    if (!m_reanchorPending)
        return;
    m_reanchorWatcher.cancel();
    m_reanchorPending = false;
    startReanchor();
}

void AnnotationHub::onReanchorFinished()
{
    // Only the live scan's result applies: never a cancelled one, nor a
    // late notification for a future this watcher no longer tracks.
    const QFuture<logdor::ReanchorResult> future = m_reanchorWatcher.future();
    if (!m_reanchorPending || !future.isFinished() || future.isCanceled())
        return;
    m_reanchorPending = false;
    const logdor::ReanchorResult result = future.result();
    const bool wasDirty = m_set.isDirty(); // edits made while scanning
    m_set = result.set;
    if (wasDirty || result.reanchored > 0)
        m_set.markDirty();
    emit annotationsChanged();
    emit reanchorFinished(result.verified, result.reanchored, result.orphaned);
}

bool AnnotationHub::extendFile(std::shared_ptr<logdor::FileSource> source,
                               std::shared_ptr<const logdor::LineIndex> index)
{
    if (!m_source)
        return false;
    m_source = std::move(source);
    m_index = std::move(index);

    constexpr quint32 kPrefixCap = 64 * 1024; // see computeFileIdentity()
    if (m_identity.prefixLength >= kPrefixCap) {
        m_identity.size = m_source->size(); // the hashed prefix is fixed now
        return false;
    }
    const logdor::FileIdentity grown = logdor::computeFileIdentity(*m_source);
    const bool changed = grown.prefixSha256 != m_identity.prefixSha256;
    m_identity = grown;
    if (changed && !m_set.isEmpty())
        m_set.markDirty(); // re-save under the new identity
    return changed;
}

QString AnnotationHub::lineText(qint64 line) const
{
    if (!m_source || !m_index || line < 0 || line >= m_index->lineCount())
        return {};
    return QString::fromUtf8(
        m_source->read(m_index->offsetOf(line), m_index->lengthOf(line)));
}

QUuid AnnotationHub::addAnnotation(qint64 startLine, qint64 endLine,
                                   const QString& note, const QString& color,
                                   const QString& tag)
{
    if (!m_source || !m_index || startLine < 0 || endLine < startLine
        || startLine >= m_index->lineCount())
        return {};

    logdor::Annotation annotation;
    annotation.id = QUuid::createUuid();
    annotation.startLine = startLine;
    annotation.endLine = qMin(endLine, m_index->lineCount() - 1);
    annotation.note = note;
    annotation.color = color;
    annotation.tag = tag;
    annotation.author = m_author;
    annotation.createdAt = QDateTime::currentDateTimeUtc();
    annotation.modifiedAt = annotation.createdAt;
    const logdor::LineAnchor anchor =
        logdor::makeAnchor(*m_source, *m_index, startLine);
    annotation.anchorHash = anchor.anchorHash;
    annotation.snippet = anchor.snippet;

    const QUuid id = annotation.id;
    m_set.upsert(std::move(annotation));
    restartPendingReanchor();
    emit annotationsChanged();
    return id;
}

bool AnnotationHub::updateAnnotation(logdor::Annotation annotation)
{
    if (!m_set.find(annotation.id))
        return false;
    annotation.modifiedAt = QDateTime::currentDateTimeUtc();
    m_set.upsert(std::move(annotation));
    restartPendingReanchor();
    emit annotationsChanged();
    return true;
}

bool AnnotationHub::removeAnnotation(const QUuid& id)
{
    if (!m_set.remove(id))
        return false;
    restartPendingReanchor();
    emit annotationsChanged();
    return true;
}

void AnnotationHub::mergeFrom(const logdor::AnnotationSet& imported)
{
    m_set = logdor::mergeAnnotations(m_set, imported);
    emit annotationsChanged();
    startReanchor(); // imported anchors need verification against this file
}
