#include "logdor/FormatRegistry.h"

#include "logdor/ClfParser.h"
#include "logdor/CsvParser.h"
#include "logdor/DockerJsonParser.h"
#include "logdor/FileSource.h"
#include "logdor/GelfParser.h"
#include "logdor/JsonLinesParser.h"
#include "logdor/LineIndex.h"
#include "logdor/LogcatParser.h"
#include "logdor/NetLogParser.h"
#include "logdor/PlainTextParser.h"
#include "logdor/W3CExtendedParser.h"

#include <algorithm>

namespace logdor {

QList<std::shared_ptr<const FormatParser>> builtinParsers()
{
    return {
        std::make_shared<const ClfParser>(),
        std::make_shared<const LogcatParser>(),
        // The specific JSON shapes go before the generic one: list order is
        // the stable-sort tiebreak in detectFormat.
        std::make_shared<const DockerJsonParser>(),
        std::make_shared<const GelfParser>(),
        std::make_shared<const JsonLinesParser>(),
        std::make_shared<const PlainTextParser>(),
    };
}

QList<std::shared_ptr<const FormatParser>> fileDerivedParsers(
    const FileSource& source, const LineIndex& index)
{
    QList<std::shared_ptr<const FormatParser>> parsers;
    // Most specific first: the order is the stable-sort tiebreak in
    // detectFormat, same convention as builtinParsers().
    if (auto netlog = NetLogParser::fromFile(source, index))
        parsers.append(std::move(netlog));
    if (auto w3c = W3CExtendedParser::fromFile(source, index))
        parsers.append(std::move(w3c));
    // fromFile builds a schema from any first line; only a multi-column one
    // is evidence the file is actually CSV (matchesStructure agrees: it
    // never matches single-column schemas).
    if (auto csv = CsvParser::fromFile(source, index);
        csv && csv->schema().size() >= 2)
        parsers.append(std::move(csv));
    return parsers;
}

std::shared_ptr<const FormatParser> parserById(QStringView id)
{
    return parserById(id, builtinParsers());
}

std::shared_ptr<const FormatParser> parserById(
    QStringView id, const QList<std::shared_ptr<const FormatParser>>& parsers)
{
    for (const auto& parser : parsers) {
        if (parser->id() == id)
            return parser;
    }
    return nullptr;
}

QList<FormatScore> detectFormat(const FileSource& source, const LineIndex& index,
                                int maxSampleLines)
{
    return detectFormat(source, index, builtinParsers(), maxSampleLines);
}

QList<FormatScore> detectFormat(const FileSource& source, const LineIndex& index,
                                const QList<std::shared_ptr<const FormatParser>>& parsers,
                                int maxSampleLines)
{
    constexpr quint64 kSampleByteCap = 1024 * 1024;
    // Read each sample once. A line longer than the cap is skipped, not
    // truncated: a cut JSON object would fail matchesStructure anyway, and
    // reading it whole would defeat the cap.
    // The cap bounds the bytes READ, not the file offset: a skipped line costs
    // nothing, so a net-export capture's multi-MB constants line doesn't push
    // its event lines out of the sample.
    constexpr int kMaxSkippedLines = 64;
    QList<QByteArray> samples;
    samples.reserve(maxSampleLines);
    quint64 budget = kSampleByteCap;
    int skipped = 0;
    for (qint64 line = 0; line < index.lineCount()
         && samples.size() < maxSampleLines;
         ++line) {
        const qsizetype length = index.lengthOf(line);
        if (quint64(length) > kSampleByteCap) {
            if (++skipped > kMaxSkippedLines)
                break;
            continue;
        }
        // Every other line costs its bytes plus the newline, so a file of
        // blank lines still stops after ~1 MiB of them.
        const quint64 cost = quint64(qMax<qsizetype>(length, 0)) + 1;
        if (cost > budget)
            break;
        budget -= cost;
        if (length > 0)
            samples.append(source.read(index.offsetOf(line), length));
    }

    QList<FormatScore> scores;
    scores.reserve(parsers.size());
    for (const auto& parser : parsers) {
        qint64 matched = 0;
        for (const QByteArray& raw : samples) {
            if (parser->matchesStructure(QByteArrayView(raw)))
                ++matched;
        }
        const double fraction = samples.isEmpty()
            ? (parser->id() == u"plaintext" ? 1.0 : 0.0)
            : double(matched) / double(samples.size());
        scores.append({ parser->id(), fraction * parser->specificity() });
    }

    std::stable_sort(scores.begin(), scores.end(),
                     [](const FormatScore& a, const FormatScore& b) {
                         return a.score > b.score;
                     });
    return scores;
}

} // namespace logdor
