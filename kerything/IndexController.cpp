// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026  Reikooters <https://github.com/Reikooters>

#include "IndexController.h"

#include <algorithm>
#include <iostream>
#include <shared_mutex>
#include <mutex>
#include <cctype>
#include <charconv>
#include <limits>
#include <numeric>
#include <utility>
#include <unistd.h>

#if defined(__GLIBC__)
#include <malloc.h>
#endif

#include <QDate>
#include <QDateTime>
#include <QFile>
#include <QHash>
#include <QIODevice>
#include <QSet>
#include <QTextStream>

#include <re2/re2.h>
#include <re2/stringpiece.h>

#include <chrono>

#include "SearchResultColumns.h"

namespace {
    using Clock = std::chrono::steady_clock;

    qint64 elapsedMsSince(const Clock::time_point start)
    {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            Clock::now() - start
        ).count();
    }

    class PhaseTimer {
    public:
        explicit PhaseTimer(QString label, qint64 thresholdMs = 25)
            : label_(std::move(label)),
              thresholdMs_(thresholdMs),
              start_(Clock::now())
        {
        }

        ~PhaseTimer()
        {
            const qint64 elapsedMs = elapsedMsSince(start_);

#ifdef KERYTHING_ENABLE_LOGGING
            if (elapsedMs >= thresholdMs_) {
                std::cerr << label_.toStdString()
                          << " took "
                          << elapsedMs
                          << "ms\n";
            }
#endif
        }

    private:
        QString label_;
        qint64 thresholdMs_ = 0;
        Clock::time_point start_;
    };

    void appendUnsignedVarint(uint32_t value, std::vector<uint8_t>& out)
    {
        while (value >= 0x80) {
            out.push_back(static_cast<uint8_t>((value & 0x7F) | 0x80));
            value >>= 7;
        }

        out.push_back(static_cast<uint8_t>(value));
    }

    bool readUnsignedVarint(
        const std::vector<uint8_t>& bytes,
        std::size_t& offset,
        std::size_t end,
        uint32_t& value
    ) {
        value = 0;
        uint32_t shift = 0;

        while (offset < end && shift <= 28) {
            const uint8_t byte = bytes[offset++];
            value |= static_cast<uint32_t>(byte & 0x7F) << shift;

            if ((byte & 0x80) == 0) {
                return true;
            }

            shift += 7;
        }

        return false;
    }

    void appendCompressedPosting(
        std::vector<uint8_t>& postings,
        uint32_t recordIdx,
        uint32_t& previousRecordIdx,
        bool& firstPosting
    ) {
        const uint32_t encodedValue = firstPosting
            ? recordIdx
            : recordIdx - previousRecordIdx;

        appendUnsignedVarint(encodedValue, postings);
        previousRecordIdx = recordIdx;
        firstPosting = false;
    }

    // Overload using TrigramEntry
    template <typename Fn>
    void forEachRecordIdxForTrigram(
        const std::vector<IndexController::TrigramEntry>& index,
        uint32_t trigram,
        Fn&& fn)
    {
        const auto range = std::equal_range(
            index.begin(),
            index.end(),
            IndexController::TrigramEntry{trigram, 0},
            [](const auto& a, const auto& b) {
                return a.trigram < b.trigram;
            }
        );

        for (auto it = range.first; it != range.second; ++it) {
            fn(it->recordIdx);
        }
    }

    // Overload using compacted trigram index
    template <typename Fn>
    void forEachRecordIdxForTrigram(
        const std::vector<IndexController::TrigramRange>& ranges,
        const std::vector<uint8_t>& postings,
        uint32_t trigram,
        Fn&& fn)
    {
        const auto it = std::lower_bound(
            ranges.begin(),
            ranges.end(),
            IndexController::TrigramRange{trigram, 0, 0},
            [](const auto& a, const auto& b) {
                return a.trigram < b.trigram;
            }
        );

        if (it == ranges.end() || it->trigram != trigram) {
            return;
        }

        std::size_t readOffset = it->offset;

        if (readOffset > postings.size()) {
            return;
        }

        uint32_t previousRecordIdx = 0;

        for (uint32_t decodedCount = 0; decodedCount < it->count; ++decodedCount) {
            uint32_t encodedValue = 0;

            if (!readUnsignedVarint(
                    postings,
                    readOffset,
                    postings.size(),
                    encodedValue
                )) {
                return;
                }

            const uint32_t recordIdx = decodedCount == 0
                ? encodedValue
                : previousRecordIdx + encodedValue;

            previousRecordIdx = recordIdx;
            fn(recordIdx);
        }
    }

    struct QueryKeyword {
        std::string text;
        std::string lowercaseText;
    };

    struct QueryPhrase {
        std::string text;
        std::string lowercaseText;
    };

    struct QueryTrigram {
        uint32_t trigram = 0;
        std::size_t postingCount = 0;
    };

    enum class QueryGramKind : uint8_t {
        Bigram,
        Trigram
    };

    struct QueryGram {
        QueryGramKind kind = QueryGramKind::Trigram;
        uint32_t gram = 0;
        std::size_t postingCount = 0;
    };

    enum class CandidateSourceKind : uint8_t {
        Bigram,
        Trigram,
        Extension
    };

    struct CandidateSource {
        CandidateSourceKind kind = CandidateSourceKind::Trigram;
        uint32_t gram = 0;
        std::size_t estimatedCount = 0;
    };

    struct RegexPrefilterPlan {
        std::vector<std::string> requiredLiterals;
        std::vector<std::string> caseSensitiveRequiredLiterals;
        std::optional<IndexController::ExtensionSet> requiredExtensions;
    };

    struct RankedRegexSource {
        CandidateSource source;
        std::string literal;
    };

    struct EffectiveExtensionFilter {
        IndexController::ExtensionSet extensions;
        bool impossible = false;

        [[nodiscard]] bool hasFilter() const noexcept
        {
            return !extensions.empty();
        }
    };

    bool extensionTokenHasCompoundSuffix(std::string_view extension) noexcept
    {
        return extension.find('.') != std::string_view::npos;
    }

    std::string_view indexedExtensionForFilterToken(std::string_view extension)
    {
        if (extension.empty()) {
            return {};
        }

        const std::size_t dotPos = extension.rfind('.');

        if (dotPos == std::string_view::npos) {
            return extension;
        }

        // Match current invalid-query behavior for tokens such as "foo.":
        // no indexed bucket can be selected, so no results are returned.
        if (dotPos + 1 >= extension.size()) {
            return {};
        }

        return extension.substr(dotPos + 1);
    }

    bool extensionFilterTokenCanMatchIndexedExtension(
        std::string_view extension,
        std::string_view indexedExtension
    ) {
        return indexedExtensionForFilterToken(extension) == indexedExtension;
    }

    EffectiveExtensionFilter combineExplicitAndRegexExtensionFilters(
        const IndexController::ExtensionSet& explicitExtensionFilter,
        const std::optional<IndexController::ExtensionSet>& regexExtensionFilter
    ) {
        EffectiveExtensionFilter result;

        if (explicitExtensionFilter.empty()) {
            if (regexExtensionFilter) {
                result.extensions = *regexExtensionFilter;
            }

            return result;
        }

        if (!regexExtensionFilter || regexExtensionFilter->empty()) {
            result.extensions = explicitExtensionFilter;
            return result;
        }

        /*
         * explicitExtensionFilter may contain compound suffixes from ext:, such as
         * "tar.gz". Regex-derived extension filters are final-extension filters,
         * such as "gz". Keep explicit tokens whose indexed final extension can
         * survive the regex-derived final-extension constraint.
         */
        for (const std::string& explicitExtension : explicitExtensionFilter) {
            for (const std::string& regexExtension : *regexExtensionFilter) {
                if (extensionFilterTokenCanMatchIndexedExtension(
                        explicitExtension,
                        regexExtension
                    )) {
                    result.extensions.insert(explicitExtension);
                    break;
                }
            }
        }

        result.impossible = result.extensions.empty();
        return result;
    }

    bool isAsciiWordCharacter(unsigned char c) noexcept
    {
        return std::isalnum(c) || c == '_';
    }

    std::string asciiLowercaseCopy(std::string_view text)
    {
        std::string out(text);
        std::transform(
            out.begin(),
            out.end(),
            out.begin(),
            [](unsigned char c) {
                return static_cast<char>(std::tolower(c));
            }
        );
        return out;
    }

    bool isWholeWordMatchAt(
            std::string_view text,
            std::size_t pos,
            std::size_t length
        ) {
        if (length == 0 || pos > text.size() || pos + length > text.size()) {
            return false;
        }

        const bool leftBoundary =
            pos == 0 ||
            !isAsciiWordCharacter(static_cast<unsigned char>(text[pos - 1]));

        const bool rightBoundary =
            pos + length >= text.size() ||
            !isAsciiWordCharacter(static_cast<unsigned char>(text[pos + length]));

        return leftBoundary && rightBoundary;
    }

    bool containsWholeWord(std::string_view haystack, std::string_view needle)
    {
        if (needle.empty()) {
            return true;
        }

        std::size_t pos = 0;

        while ((pos = haystack.find(needle, pos)) != std::string_view::npos) {
            if (isWholeWordMatchAt(haystack, pos, needle.size())) {
                return true;
            }

            pos += std::max<std::size_t>(needle.size(), 1);
        }

        return false;
    }

    bool matchesKeyword(
        std::string_view haystack,
        std::string_view needle,
        const IndexController::SearchOptions& options
    ) {
        return options.matchWholeWord
            ? containsWholeWord(haystack, needle)
            : IndexController::contains(haystack, needle);
    }

    bool matchesPhrase(
        std::string_view haystack,
        std::string_view phrase,
        const IndexController::SearchOptions& options
    ) {
        if (phrase.empty()) {
            return true;
        }

        return options.matchWholeWord
            ? containsWholeWord(haystack, phrase)
            : IndexController::contains(haystack, phrase);
    }

    bool parseUnsignedDecimal(std::string_view text, quint64& value)
    {
        if (text.empty()) {
            return false;
        }

        quint64 parsed = 0;
        const char* begin = text.data();
        const char* end = text.data() + text.size();

        const auto result = std::from_chars(begin, end, parsed, 10);
        if (result.ec != std::errc{} || result.ptr != end) {
            return false;
        }

        value = parsed;
        return true;
    }

    std::optional<quint64> parseSizeValue(std::string_view text)
    {
        if (text.empty()) {
            return std::nullopt;
        }

        std::size_t numberEnd = 0;
        while (numberEnd < text.size() &&
               std::isdigit(static_cast<unsigned char>(text[numberEnd]))) {
            ++numberEnd;
        }

        if (numberEnd == 0) {
            return std::nullopt;
        }

        quint64 number = 0;
        if (!parseUnsignedDecimal(text.substr(0, numberEnd), number)) {
            return std::nullopt;
        }

        const std::string unit = asciiLowercaseCopy(text.substr(numberEnd));
        quint64 multiplier = 1;

        if (unit.empty() || unit == "b") {
            multiplier = 1;
        }
        else if (unit == "k" || unit == "kb" || unit == "kib") {
            multiplier = 1024ULL;
        }
        else if (unit == "m" || unit == "mb" || unit == "mib") {
            multiplier = 1024ULL * 1024ULL;
        }
        else if (unit == "g" || unit == "gb" || unit == "gib") {
            multiplier = 1024ULL * 1024ULL * 1024ULL;
        }
        else if (unit == "t" || unit == "tb" || unit == "tib") {
            multiplier = 1024ULL * 1024ULL * 1024ULL * 1024ULL;
        }
        else if (unit == "p" || unit == "pb" || unit == "pib") {
            multiplier = 1024ULL * 1024ULL * 1024ULL * 1024ULL * 1024ULL;
        }
        else {
            return std::nullopt;
        }

        if (number > std::numeric_limits<quint64>::max() / multiplier) {
            return std::nullopt;
        }

        return number * multiplier;
    }

    std::optional<std::size_t> rangeSeparatorPosForSizeFilter(std::string_view expression)
    {
        if (const std::size_t dotRangePos = expression.find("..");
            dotRangePos != std::string_view::npos) {
            return dotRangePos;
        }

        if (const std::size_t hyphenRangePos = expression.find('-');
            hyphenRangePos != std::string_view::npos) {
            return hyphenRangePos;
        }

        return std::nullopt;
    }

    std::optional<std::size_t> rangeSeparatorPosForModifiedFilter(std::string_view expression)
    {
        if (const std::size_t dotRangePos = expression.find("..");
            dotRangePos != std::string_view::npos) {
            return dotRangePos;
        }

        // ISO date range shorthand: YYYY-MM-DD-YYYY-MM-DD
        // The separator hyphen is the one after the first 10-character date.
        static constexpr std::size_t IsoDateLength = 10;
        if (expression.size() > IsoDateLength &&
            expression[IsoDateLength] == '-') {
            return IsoDateLength;
        }

        return std::nullopt;
    }

    bool parseSizeFilter(
        std::string_view expression,
        IndexController::ParsedSearchQuery::UInt64Range& out
    ) {
        if (expression.empty()) {
            return false;
        }

        if (const std::optional<std::size_t> rangePos =
                rangeSeparatorPosForSizeFilter(expression)) {
            const std::size_t separatorLength =
                expression.substr(*rangePos).starts_with("..") ? 2 : 1;

            const std::string_view minText = expression.substr(0, *rangePos);
            const std::string_view maxText = expression.substr(*rangePos + separatorLength);

            if (minText.empty() && maxText.empty()) {
                return false;
            }

            out = {};

            if (!minText.empty()) {
                const std::optional<quint64> min = parseSizeValue(minText);
                if (!min) {
                    return false;
                }

                out.min = *min;
            }

            if (!maxText.empty()) {
                const std::optional<quint64> max = parseSizeValue(maxText);
                if (!max) {
                    return false;
                }

                out.max = *max;
            }

            if (out.min && out.max && *out.min > *out.max) {
                return false;
            }

            return true;
        }

        if (expression.starts_with(">=")) {
            const std::optional<quint64> value = parseSizeValue(expression.substr(2));
            if (!value) {
                return false;
            }

            out = {};
            out.min = *value;
            return true;
        }

        if (expression.starts_with("<=")) {
            const std::optional<quint64> value = parseSizeValue(expression.substr(2));
            if (!value) {
                return false;
            }

            out = {};
            out.max = *value;
            return true;
        }

        if (expression.starts_with('>')) {
            const std::optional<quint64> value = parseSizeValue(expression.substr(1));
            if (!value || *value == std::numeric_limits<quint64>::max()) {
                return false;
            }

            out = {};
            out.min = *value + 1;
            return true;
        }

        if (expression.starts_with('<')) {
            const std::optional<quint64> value = parseSizeValue(expression.substr(1));
            if (!value || *value == 0) {
                return false;
            }

            out = {};
            out.max = *value - 1;
            return true;
        }

        if (expression.starts_with('=')) {
            const std::optional<quint64> exact = parseSizeValue(expression.substr(1));
            if (!exact) {
                return false;
            }

            out = {};
            out.min = *exact;
            out.max = *exact;
            return true;
        }

        const std::optional<quint64> exact = parseSizeValue(expression);
        if (!exact) {
            return false;
        }

        out = {};
        out.min = *exact;
        out.max = *exact;
        return true;
    }

    std::optional<qint64> localStartOfDaySecs(const QDate& date)
    {
        if (!date.isValid()) {
            return std::nullopt;
        }

        const QDateTime startOfDay = date.startOfDay();
        if (!startOfDay.isValid()) {
            return std::nullopt;
        }

        return startOfDay.toSecsSinceEpoch();
    }

    bool parseIsoDateDayRange(
        std::string_view text,
        qint64& startInclusive,
        qint64& endExclusive
    ) {
        const QDate date = QDate::fromString(
            QString::fromLatin1(text.data(), static_cast<qsizetype>(text.size())),
            Qt::ISODate
        );

        if (!date.isValid()) {
            return false;
        }

        const std::optional<qint64> start = localStartOfDaySecs(date);
        const std::optional<qint64> end = localStartOfDaySecs(date.addDays(1));

        if (!start || !end) {
            return false;
        }

        startInclusive = *start;
        endExclusive = *end;
        return true;
    }

    bool parseModifiedFilter(
        std::string_view expression,
        IndexController::ParsedSearchQuery::Int64HalfOpenRange& out
    ) {
        if (expression.empty()) {
            return false;
        }

        const QDate today = QDate::currentDate();

        if (expression == "today") {
            const std::optional<qint64> start = localStartOfDaySecs(today);
            const std::optional<qint64> end = localStartOfDaySecs(today.addDays(1));

            if (!start || !end) {
                return false;
            }

            out = {};
            out.minInclusive = *start;
            out.maxExclusive = *end;
            return true;
        }

        if (expression == "yesterday") {
            const QDate yesterday = today.addDays(-1);
            const std::optional<qint64> start = localStartOfDaySecs(yesterday);
            const std::optional<qint64> end = localStartOfDaySecs(today);

            if (!start || !end) {
                return false;
            }

            out = {};
            out.minInclusive = *start;
            out.maxExclusive = *end;
            return true;
        }

        if (expression.size() >= 2 && expression.back() == 'h') {
            quint64 hours = 0;
            if (!parseUnsignedDecimal(expression.substr(0, expression.size() - 1), hours) ||
                hours > static_cast<quint64>(std::numeric_limits<int>::max())) {
                return false;
            }

            const qint64 now = QDateTime::currentSecsSinceEpoch();
            const qint64 seconds = static_cast<qint64>(hours) * 3600;

            out = {};
            out.minInclusive = now - seconds;
            // Timestamps have second precision; include the current second.
            out.maxExclusive = now + 1;
            return true;
        }

        if (expression.size() >= 2 && expression.back() == 'd') {
            quint64 days = 0;
            if (!parseUnsignedDecimal(expression.substr(0, expression.size() - 1), days) ||
                days > static_cast<quint64>(std::numeric_limits<int>::max())) {
                return false;
            }

            const std::optional<qint64> start =
                localStartOfDaySecs(today.addDays(-static_cast<int>(days)));

            if (!start) {
                return false;
            }

            out = {};
            out.minInclusive = *start;
            out.maxExclusive = QDateTime::currentSecsSinceEpoch() + 1;
            return true;
        }

        if (const std::optional<std::size_t> rangePos =
                rangeSeparatorPosForModifiedFilter(expression)) {
            const std::size_t separatorLength =
                expression.substr(*rangePos).starts_with("..") ? 2 : 1;

            const std::string_view minText = expression.substr(0, *rangePos);
            const std::string_view maxText = expression.substr(*rangePos + separatorLength);

            if (minText.empty() && maxText.empty()) {
                return false;
            }

            out = {};

            if (!minText.empty()) {
                qint64 start = 0;
                qint64 ignoredEnd = 0;

                if (!parseIsoDateDayRange(minText, start, ignoredEnd)) {
                    return false;
                }

                out.minInclusive = start;
            }

            if (!maxText.empty()) {
                qint64 ignoredStart = 0;
                qint64 end = 0;

                if (!parseIsoDateDayRange(maxText, ignoredStart, end)) {
                    return false;
                }

                out.maxExclusive = end;
            }

            if (out.minInclusive &&
                out.maxExclusive &&
                *out.minInclusive >= *out.maxExclusive) {
                return false;
            }

            return true;
        }

        qint64 start = 0;
        qint64 end = 0;

        if (!parseIsoDateDayRange(expression, start, end)) {
            return false;
        }

        out = {};
        out.minInclusive = start;
        out.maxExclusive = end;
        return true;
    }

    bool recordMatchesStructuredFilters(
        const FileRecord& record,
        const IndexController::ParsedSearchQuery& parsedQuery
    ) {
        if (parsedQuery.invalidStructuredFilter) {
            return false;
        }

        if (!parsedQuery.sizeFilters.empty()) {
            // Kerything displays directories as "<DIR>" instead of a byte size,
            // so size filters should apply to files only.
            if ((record.flags & FileRecord_IsDir) != 0) {
                return false;
            }

            for (const auto& filter : parsedQuery.sizeFilters) {
                if (filter.min && record.size < *filter.min) {
                    return false;
                }

                if (filter.max && record.size > *filter.max) {
                    return false;
                }
            }
        }

        for (const auto& filter : parsedQuery.modifiedTimeFilters) {
            if (filter.minInclusive && record.modificationTime < *filter.minInclusive) {
                return false;
            }

            if (filter.maxExclusive && record.modificationTime >= *filter.maxExclusive) {
                return false;
            }
        }

        return true;
    }

    uint32_t makeTrigram(std::string_view text, std::size_t offset)
    {
        return (static_cast<uint32_t>(static_cast<unsigned char>(text[offset])) << 16) |
               (static_cast<uint32_t>(static_cast<unsigned char>(text[offset + 1])) << 8) |
               static_cast<uint32_t>(static_cast<unsigned char>(text[offset + 2]));
    }

    uint32_t makeBigram(std::string_view text, std::size_t offset)
    {
        return (static_cast<uint32_t>(static_cast<unsigned char>(text[offset])) << 8) |
               static_cast<uint32_t>(static_cast<unsigned char>(text[offset + 1]));
    }

    std::string regexPatternFromParsedQuery(
        const IndexController::ParsedSearchQuery& parsedQuery
    ) {
        std::string regexPattern;

        for (std::size_t i = 0; i < parsedQuery.keywords.size(); ++i) {
            if (i != 0) {
                regexPattern += ' ';
            }

            regexPattern += parsedQuery.keywords[i];
        }

        return regexPattern;
    }

    std::string searchQueryForPlainRegexLiteralFastPath(
        const IndexController::ParsedSearchQuery& parsedQuery,
        std::string_view literal
    ) {
        std::string query(literal);

        if (!parsedQuery.extensions.empty()) {
            if (!query.empty()) {
                query += ' ';
            }

            query += "ext:";

            bool firstExtension = true;
            for (const std::string& extension : parsedQuery.extensions) {
                if (!firstExtension) {
                    query += ';';
                }

                query += extension;
                firstExtension = false;
            }
        }

        if (parsedQuery.filesOnly) {
            if (!query.empty()) {
                query += ' ';
            }

            query += "file:";
        }

        if (parsedQuery.foldersOnly) {
            if (!query.empty()) {
                query += ' ';
            }

            query += "folder:";
        }

        return query;
    }

    re2::RE2::Options kerythingRegexOptions(
        const IndexController::SearchOptions& searchOptions
    ) {
        re2::RE2::Options options;
        options.set_log_errors(false);
        options.set_never_nl(true);
        options.set_case_sensitive(searchOptions.matchCase);
        return options;
    }

    bool regexMetaCharacterCanMakePreviousOptional(char c) noexcept
    {
        return c == '*' || c == '?' || c == '{';
    }

    bool regexOperatorBreaksMandatoryLiteralRun(char c) noexcept
    {
        switch (c) {
            case '.':
            case '^':
            case '$':
            case '|':
            case '(':
            case ')':
            case '[':
            case ']':
            case '+':
            case '*':
            case '?':
            case '{':
            case '}':
                return true;

            default:
                return false;
        }
    }

    bool escapedRegexCharIsLiteral(char c) noexcept
    {
        switch (c) {
            case '.':
            case '\\':
            case '+':
            case '*':
            case '?':
            case '^':
            case '$':
            case '(':
            case ')':
            case '[':
            case ']':
            case '{':
            case '}':
            case '|':
            case '-':
                return true;

            default:
                return false;
        }
    }

    std::optional<std::string> plainRegexLiteralText(std::string_view pattern)
    {
        std::string literal;
        literal.reserve(pattern.size());

        for (std::size_t i = 0; i < pattern.size(); ++i) {
            const char c = pattern[i];

            if (c == '\\') {
                if (i + 1 >= pattern.size()) {
                    return std::nullopt;
                }

                const char escaped = pattern[++i];

                /*
                 * Escaped regex operators are still literal text, e.g. "\.txt"
                 * means ".txt". Escapes such as "\d", "\w", "\s", "\p{...}",
                 * and "\x.." are not plain literal text, so keep them on the
                 * RE2 path.
                 */
                if (!escapedRegexCharIsLiteral(escaped)) {
                    return std::nullopt;
                }

                literal.push_back(escaped);
                continue;
            }

            if (regexOperatorBreaksMandatoryLiteralRun(c)) {
                return std::nullopt;
            }

            literal.push_back(c);
        }

        return literal;
    }

    std::vector<std::string> extractConservativeRegexLiteralRuns(std::string_view pattern)
    {
        std::vector<std::string> runs;
        std::string current;
        bool disableLiteralPrefilter = false;

        auto flush = [&]() {
            if (current.size() >= 2) {
                runs.push_back(std::move(current));
            }

            current.clear();
        };

        auto skipCharacterClass = [&](std::size_t& i) {
            bool escaped = false;

            while (++i < pattern.size()) {
                const char classChar = pattern[i];

                if (escaped) {
                    escaped = false;
                    continue;
                }

                if (classChar == '\\') {
                    escaped = true;
                    continue;
                }

                if (classChar == ']') {
                    break;
                }
            }
        };

        auto skipRegexGroup = [&](std::size_t& i) {
            int depth = 1;
            bool escaped = false;
            bool inCharacterClass = false;

            while (++i < pattern.size()) {
                const char groupChar = pattern[i];

                if (escaped) {
                    escaped = false;
                    continue;
                }

                if (groupChar == '\\') {
                    escaped = true;
                    continue;
                }

                if (inCharacterClass) {
                    if (groupChar == ']') {
                        inCharacterClass = false;
                    }

                    continue;
                }

                if (groupChar == '[') {
                    inCharacterClass = true;
                    continue;
                }

                if (groupChar == '(') {
                    ++depth;
                    continue;
                }

                if (groupChar == ')') {
                    --depth;

                    if (depth == 0) {
                        break;
                    }
                }
            }
        };

        for (std::size_t i = 0; i < pattern.size(); ++i) {
            const char c = pattern[i];

            if (c == '|') {
                /*
                 * Alternation makes surrounding literal runs branch-specific
                 * unless a full regex analysis proves otherwise. This extractor
                 * is intentionally conservative: if a literal is not mandatory
                 * for every possible match, it must not be used as a prefilter.
                 */
                disableLiteralPrefilter = true;
                break;
            }

            if (c == '[') {
                /*
                 * Character classes are alternatives, not literal text.
                 * For example, [0-2] must not contribute the literal "0-2"
                 * to the n-gram prefilter. Skip over the class so regex
                 * metacharacters inside it are not handled as top-level syntax.
                 */
                flush();
                skipCharacterClass(i);
                continue;
            }

            if (c == '(') {
                /*
                 * Groups can contain alternation, captures, optional constructs,
                 * and quantifiers applied after the closing ')'. Rather than try
                 * to prove which literals inside the group are mandatory, skip
                 * the group and continue collecting literals that occur outside it.
                 *
                 * This preserves useful safe literals in patterns such as:
                 *
                 *   (abc|def)xyz     => xyz
                 *   foo(bar)?baz     => foo, baz
                 *   foo(?:bar|baz)$  => foo
                 */
                flush();
                skipRegexGroup(i);
                continue;
            }

            if (c == '\\') {
                if (i + 1 >= pattern.size()) {
                    flush();
                    break;
                }

                const char escaped = pattern[++i];

                if (escapedRegexCharIsLiteral(escaped)) {
                    current.push_back(escaped);
                } else {
                    // Classes like \d, \w, and \s are not fixed literals.
                    flush();
                }

                continue;
            }

            if (regexMetaCharacterCanMakePreviousOptional(c)) {
                // Avoid treating a literal before *, ?, or {m,n} as mandatory.
                if (!current.empty()) {
                    current.pop_back();
                }

                flush();

                if (c == '{') {
                    while (i < pattern.size() && pattern[i] != '}') {
                        ++i;
                    }
                }

                continue;
            }

            if (regexOperatorBreaksMandatoryLiteralRun(c)) {
                flush();
                continue;
            }

            current.push_back(c);
        }

        if (disableLiteralPrefilter) {
            return {};
        }

        flush();

        std::sort(
            runs.begin(),
            runs.end(),
            [](const std::string& lhs, const std::string& rhs) {
                if (lhs.size() != rhs.size()) {
                    return lhs.size() > rhs.size();
                }

                return lhs < rhs;
            }
        );

        runs.erase(
            std::unique(runs.begin(), runs.end()),
            runs.end()
        );

        static constexpr std::size_t MaxLiteralRunsForPrefilter = 4;
        if (runs.size() > MaxLiteralRunsForPrefilter) {
            runs.resize(MaxLiteralRunsForPrefilter);
        }

        return runs;
    }

    bool isRegexLiteralExtensionCharacter(unsigned char c) noexcept
    {
        return std::isalnum(c) || c == '_' || c == '-' || c == '+';
    }

    /*
     * Regex-derived extension filters are only safe when the extension suffix is
     * mandatory for every possible match. A pattern such as:
     *
     *   foo|bar\.txt$
     *
     * must not be prefiltered to .txt files, because the "foo" branch can match
     * other extensions. Use this lightweight check to reject that common unsafe
     * shape before applying the final-extension optimization.
     */
    bool hasTopLevelRegexAlternation(std::string_view pattern)
    {
        int groupDepth = 0;
        bool escaped = false;
        bool inCharacterClass = false;

        for (const char c : pattern) {
            if (escaped) {
                escaped = false;
                continue;
            }

            if (c == '\\') {
                escaped = true;
                continue;
            }

            if (inCharacterClass) {
                if (c == ']') {
                    inCharacterClass = false;
                }

                continue;
            }

            if (c == '[') {
                inCharacterClass = true;
                continue;
            }

            if (c == '(') {
                ++groupDepth;
                continue;
            }

            if (c == ')' && groupDepth > 0) {
                --groupDepth;
                continue;
            }

            if (c == '|' && groupDepth == 0) {
                return true;
            }
        }

        return false;
    }

    bool hasUnescapedTrailingRegexEndAnchor(std::string_view pattern)
    {
        if (pattern.empty() || pattern.back() != '$') {
            return false;
        }

        std::size_t backslashCount = 0;
        std::size_t pos = pattern.size() - 1;

        while (pos > 0 && pattern[pos - 1] == '\\') {
            ++backslashCount;
            --pos;
        }

        return backslashCount % 2 == 0;
    }

    std::optional<IndexController::ExtensionSet> extractRegexFinalExtensionAlternation(
        std::string_view pattern
    ) {
        if (hasTopLevelRegexAlternation(pattern)) {
            return std::nullopt;
        }

        if (!hasUnescapedTrailingRegexEndAnchor(pattern)) {
            return std::nullopt;
        }

        std::optional<IndexController::ExtensionSet> result;

        for (std::size_t i = 0; i + 2 < pattern.size(); ++i) {
            if (pattern[i] != '\\' || pattern[i + 1] != '.' || pattern[i + 2] != '(') {
                continue;
            }

            std::size_t pos = i + 3;

            if (pos + 1 < pattern.size() &&
                pattern[pos] == '?' &&
                pattern[pos + 1] == ':') {
                pos += 2;
            }

            std::vector<std::string> extensions;
            std::string current;
            bool valid = true;

            while (pos < pattern.size()) {
                const char c = pattern[pos];

                if (c == ')') {
                    if (!current.empty()) {
                        extensions.push_back(std::move(current));
                        current.clear();
                    }

                    ++pos;
                    break;
                }

                if (c == '|') {
                    if (current.empty()) {
                        valid = false;
                        break;
                    }

                    extensions.push_back(std::move(current));
                    current.clear();
                    ++pos;
                    continue;
                }

                if (c == '\\') {
                    // Keep the first pass intentionally conservative. Escaped
                    // characters inside the extension alternatives are unusual,
                    // and treating them as unsupported avoids false prefilters.
                    valid = false;
                    break;
                }

                if (!isRegexLiteralExtensionCharacter(static_cast<unsigned char>(c))) {
                    valid = false;
                    break;
                }

                current.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
                ++pos;
            }

            if (!valid || extensions.empty()) {
                continue;
            }

            while (pos < pattern.size() && pattern[pos] == '$') {
                ++pos;
            }

            // Only use this optimization when the extension group is anchored at
            // the end of the regex. Without a trailing '$', a pattern such as
            // "\.jou" can still match "file.journal", so filtering to extension
            // "jou" would incorrectly discard valid matches.
            if (pos != pattern.size()) {
                continue;
            }

            IndexController::ExtensionSet extensionSet;
            extensionSet.reserve(extensions.size());

            for (std::string& extension : extensions) {
                extension = IndexController::normalizeExtensionToken(extension);

                if (!extension.empty()) {
                    extensionSet.insert(std::move(extension));
                }
            }

            if (!extensionSet.empty()) {
                result = std::move(extensionSet);
            }
        }

        return result;
    }

    std::optional<IndexController::ExtensionSet> extractRegexFinalSimpleExtension(
        std::string_view pattern
    ) {
        if (hasTopLevelRegexAlternation(pattern)) {
            return std::nullopt;
        }

        if (!hasUnescapedTrailingRegexEndAnchor(pattern)) {
            return std::nullopt;
        }

        std::size_t end = pattern.size();

        while (end > 0 && pattern[end - 1] == '$') {
            --end;
        }

        if (end < 4) {
            return std::nullopt;
        }

        std::size_t dotPos = std::string_view::npos;

        for (std::size_t i = 0; i + 1 < end; ++i) {
            if (pattern[i] == '\\' && pattern[i + 1] == '.') {
                dotPos = i;
            }
        }

        if (dotPos == std::string_view::npos) {
            return std::nullopt;
        }

        const std::size_t extensionStart = dotPos + 2;
        if (extensionStart >= end) {
            return std::nullopt;
        }

        std::string extension;
        extension.reserve(end - extensionStart);

        for (std::size_t i = extensionStart; i < end; ++i) {
            const unsigned char c = static_cast<unsigned char>(pattern[i]);

            if (!isRegexLiteralExtensionCharacter(c)) {
                return std::nullopt;
            }

            extension.push_back(static_cast<char>(std::tolower(c)));
        }

        extension = IndexController::normalizeExtensionToken(extension);
        if (extension.empty()) {
            return std::nullopt;
        }

        IndexController::ExtensionSet extensionSet;
        extensionSet.insert(std::move(extension));
        return extensionSet;
    }

    std::vector<uint32_t> collectExtensionCandidates(
        const IndexController::DeviceIndex& index,
        const IndexController::ExtensionSet& extensions
    ) {
        std::vector<uint32_t> candidates;

        if (extensions.empty()) {
            return candidates;
        }

        std::size_t estimatedSize = 0;

        for (const std::string& extension : extensions) {
            const std::string_view indexedExtension =
                indexedExtensionForFilterToken(extension);

            if (indexedExtension.empty()) {
                continue;
            }

            if (const std::vector<uint32_t>* records =
                    index.recordIndicesForExtension(indexedExtension)) {
                estimatedSize += records->size();
            }
        }

        candidates.reserve(estimatedSize);

        for (const std::string& extension : extensions) {
            const std::string_view indexedExtension =
                indexedExtensionForFilterToken(extension);

            if (indexedExtension.empty()) {
                continue;
            }

            const std::vector<uint32_t>* records =
                index.recordIndicesForExtension(indexedExtension);

            if (!records) {
                continue;
            }

            candidates.insert(
                candidates.end(),
                records->begin(),
                records->end()
            );
        }

        std::sort(candidates.begin(), candidates.end());
        candidates.erase(
            std::unique(candidates.begin(), candidates.end()),
            candidates.end()
        );

        return candidates;
    }

    std::size_t estimateExtensionCandidateCountBeforeDedup(
        const IndexController::DeviceIndex& index,
        const IndexController::ExtensionSet& extensions
    ) {
        std::size_t count = 0;

        for (const std::string& extension : extensions) {
            const std::string_view indexedExtension =
                indexedExtensionForFilterToken(extension);

            if (indexedExtension.empty()) {
                continue;
            }

            if (const std::vector<uint32_t>* records =
                    index.recordIndicesForExtension(indexedExtension)) {
                count += records->size();
            }
        }

        return count;
    }

    template <typename AppendResultFn>
    void collectRecordsMatchingNonKeywordFilters(
        const IndexController::DeviceIndex& index,
        const IndexController::ExtensionSet& extensionFilter,
        const IndexController::ParsedSearchQuery& parsedQuery,
        bool foldersOnly,
        bool filesOnly,
        AppendResultFn&& appendResult
    ) {
        const bool hasExtensionFilter = !extensionFilter.empty();

        // No indexed item can be both a file and a folder.
        if (filesOnly && foldersOnly) {
            return;
        }

        // Extension filters are file-only, so this combination can never match.
        if (foldersOnly && hasExtensionFilter) {
            return;
        }

        if (parsedQuery.invalidStructuredFilter) {
            return;
        }

        auto appendIfMatches = [&](uint32_t recordIdx) {
            if (recordIdx >= index.fileRecords.size()) {
                return;
            }

            if (index.isDeletedRecord(recordIdx)) {
                return;
            }

            const FileRecord& rec = index.fileRecords[recordIdx];
            const bool isDirectory = (rec.flags & FileRecord_IsDir) != 0;

            if (!recordMatchesStructuredFilters(rec, parsedQuery)) {
                return;
            }

            if (foldersOnly && !isDirectory) {
                return;
            }

            if (filesOnly && isDirectory) {
                return;
            }

            // Extension filters apply to files only. Reject directories before
            // touching the string pool or scanning the name for a final extension.
            if (hasExtensionFilter && isDirectory) {
                return;
            }

            if (rec.nameOffset + rec.nameLen > index.stringPool.size()) {
                return;
            }

            if (hasExtensionFilter) {
                const std::string_view lowercaseName =
                    index.lowercaseRecordName(rec, recordIdx);

                if (lowercaseName.empty()) {
                    return;
                }

                if (!IndexController::matchesFileExtensionFilter(
                        rec,
                        lowercaseName,
                        extensionFilter
                    )) {
                    return;
                }
            }

            appendResult(index, recordIdx);
        };

        if (hasExtensionFilter) {
            const std::vector<uint32_t> extensionCandidates =
                collectExtensionCandidates(index, extensionFilter);

            for (const uint32_t recordIdx : extensionCandidates) {
                appendIfMatches(recordIdx);
            }

            return;
        }

        for (uint32_t recordIdx = 0;
             recordIdx < static_cast<uint32_t>(index.fileRecords.size());
             ++recordIdx) {
            appendIfMatches(recordIdx);
        }
    }

    void intersectSortedUniqueCandidates(
        std::vector<uint32_t>& candidates,
        const std::vector<uint32_t>& filter
    ) {
        std::vector<uint32_t> nextCandidates;
        nextCandidates.reserve(std::min(candidates.size(), filter.size()));

        std::set_intersection(
            candidates.begin(),
            candidates.end(),
            filter.begin(),
            filter.end(),
            std::back_inserter(nextCandidates)
        );

        candidates = std::move(nextCandidates);
    }

    std::size_t trigramPostingCount(
        const std::vector<IndexController::TrigramEntry>& index,
        uint32_t trigram)
    {
        const auto range = std::equal_range(
            index.begin(),
            index.end(),
            IndexController::TrigramEntry{trigram, 0},
            [](const auto& a, const auto& b) {
                return a.trigram < b.trigram;
            }
        );

        return static_cast<std::size_t>(std::distance(range.first, range.second));
    }

    std::size_t trigramPostingCount(
        const std::vector<IndexController::TrigramRange>& ranges,
        uint32_t trigram)
    {
        const auto it = std::lower_bound(
            ranges.begin(),
            ranges.end(),
            IndexController::TrigramRange{trigram, 0, 0},
            [](const auto& a, const auto& b) {
                return a.trigram < b.trigram;
            }
        );

        if (it == ranges.end() || it->trigram != trigram) {
            return 0;
        }

        return it->count;
    }

    std::vector<QueryTrigram> trigramsForLiteral(
        const IndexController::DeviceIndex& index,
        std::string_view literal
    ) {
        std::vector<QueryTrigram> trigrams;

        if (literal.size() < 3) {
            return trigrams;
        }

        trigrams.reserve(literal.size() - 2);

        for (std::size_t i = 0; i <= literal.size() - 3; ++i) {
            const uint32_t trigram = makeTrigram(literal, i);

            trigrams.push_back({
                trigram,
                trigramPostingCount(index.trigramRanges, trigram) +
                trigramPostingCount(index.liveDeltaFlatIndex, trigram)
            });
        }

        std::sort(
            trigrams.begin(),
            trigrams.end(),
            [](const QueryTrigram& lhs, const QueryTrigram& rhs) {
                if (lhs.trigram != rhs.trigram) {
                    return lhs.trigram < rhs.trigram;
                }

                return lhs.postingCount < rhs.postingCount;
            }
        );

        trigrams.erase(
            std::unique(
                trigrams.begin(),
                trigrams.end(),
                [](const QueryTrigram& lhs, const QueryTrigram& rhs) {
                    return lhs.trigram == rhs.trigram;
                }
            ),
            trigrams.end()
        );

        for (QueryTrigram& queryTrigram : trigrams) {
            queryTrigram.postingCount =
                trigramPostingCount(index.trigramRanges, queryTrigram.trigram) +
                trigramPostingCount(index.liveDeltaFlatIndex, queryTrigram.trigram);
        }

        std::sort(
            trigrams.begin(),
            trigrams.end(),
            [](const QueryTrigram& lhs, const QueryTrigram& rhs) {
                if (lhs.postingCount != rhs.postingCount) {
                    return lhs.postingCount < rhs.postingCount;
                }

                return lhs.trigram < rhs.trigram;
            }
        );

        return trigrams;
    }

    std::vector<QueryGram> gramsForKeyword(
        const IndexController::DeviceIndex& index,
        std::string_view keyword
    ) {
        std::vector<QueryGram> grams;

        if (keyword.size() >= 3) {
            grams.reserve(keyword.size() - 2);

            for (std::size_t i = 0; i <= keyword.size() - 3; ++i) {
                const uint32_t trigram = makeTrigram(keyword, i);

                grams.push_back({
                    QueryGramKind::Trigram,
                    trigram,
                    trigramPostingCount(index.trigramRanges, trigram) +
                    trigramPostingCount(index.liveDeltaFlatIndex, trigram)
                });
            }
        } else if (keyword.size() == 2) {
            const uint32_t bigram = makeBigram(keyword, 0);

            grams.push_back({
                QueryGramKind::Bigram,
                bigram,
                trigramPostingCount(index.bigramRanges, bigram) +
                trigramPostingCount(index.liveDeltaBigramFlatIndex, bigram)
            });
        }

        std::sort(
            grams.begin(),
            grams.end(),
            [](const QueryGram& lhs, const QueryGram& rhs) {
                if (lhs.kind != rhs.kind) {
                    return lhs.kind < rhs.kind;
                }

                if (lhs.gram != rhs.gram) {
                    return lhs.gram < rhs.gram;
                }

                return lhs.postingCount < rhs.postingCount;
            }
        );

        grams.erase(
            std::unique(
                grams.begin(),
                grams.end(),
                [](const QueryGram& lhs, const QueryGram& rhs) {
                    return lhs.kind == rhs.kind && lhs.gram == rhs.gram;
                }
            ),
            grams.end()
        );

        for (QueryGram& queryGram : grams) {
            if (queryGram.kind == QueryGramKind::Bigram) {
                queryGram.postingCount =
                    trigramPostingCount(index.bigramRanges, queryGram.gram) +
                    trigramPostingCount(index.liveDeltaBigramFlatIndex, queryGram.gram);
            } else {
                queryGram.postingCount =
                    trigramPostingCount(index.trigramRanges, queryGram.gram) +
                    trigramPostingCount(index.liveDeltaFlatIndex, queryGram.gram);
            }
        }

        std::sort(
            grams.begin(),
            grams.end(),
            [](const QueryGram& lhs, const QueryGram& rhs) {
                if (lhs.postingCount != rhs.postingCount) {
                    return lhs.postingCount < rhs.postingCount;
                }

                if (lhs.kind != rhs.kind) {
                    return lhs.kind < rhs.kind;
                }

                return lhs.gram < rhs.gram;
            }
        );

        return grams;
    }

    std::vector<CandidateSource> candidateSourcesForDevice(
        const IndexController::DeviceIndex& index,
        const std::vector<QueryKeyword>& queryKeywords,
        const std::vector<QueryPhrase>& queryPhrases,
        const IndexController::ExtensionSet& extensionFilter,
        IndexController::SearchDiagnostics* diagnostics
    ) {
        std::vector<CandidateSource> sources;
        std::size_t bestGramEstimate = std::numeric_limits<std::size_t>::max();

        auto appendGramsForLiteral = [&](std::string_view literal) {
            const std::vector<QueryGram> grams =
                gramsForKeyword(index, literal);

            sources.reserve(sources.size() + grams.size());

            for (const QueryGram& gram : grams) {
                bestGramEstimate = std::min(bestGramEstimate, gram.postingCount);

                sources.push_back({
                    gram.kind == QueryGramKind::Bigram
                        ? CandidateSourceKind::Bigram
                        : CandidateSourceKind::Trigram,
                    gram.gram,
                    gram.postingCount
                });
            }
        };

        for (const QueryKeyword& queryKeyword : queryKeywords) {
            appendGramsForLiteral(queryKeyword.lowercaseText);
        }

        for (const QueryPhrase& queryPhrase : queryPhrases) {
            appendGramsForLiteral(queryPhrase.lowercaseText);
        }

        if (!extensionFilter.empty()) {
            const std::size_t extensionEstimate =
                estimateExtensionCandidateCountBeforeDedup(index, extensionFilter);

            /*
             * Extension candidates have a higher materialization cost than a compact
             * n-gram posting list because collecting them may need to concatenate and
             * deduplicate large extension vectors. Use extension as a first-class
             * candidate source only when it is absolutely small, or when it is close
             * enough to the best n-gram estimate that ranking it can still pay off.
             *
             * If this skips the extension source, extension filtering still happens
             * during refinement, so correctness is unchanged.
             */
            static constexpr std::size_t MaxAlwaysMaterializeExtensionCandidates = 100'000;
            static constexpr std::size_t ExtensionVsGramRatioLimit = 2;

            const bool noGramSource =
                bestGramEstimate == std::numeric_limits<std::size_t>::max();

            const bool shouldUseExtensionSource =
                extensionEstimate == 0 ||
                extensionEstimate <= MaxAlwaysMaterializeExtensionCandidates ||
                noGramSource ||
                extensionEstimate <= bestGramEstimate * ExtensionVsGramRatioLimit;

            if (shouldUseExtensionSource) {
                sources.push_back({
                    CandidateSourceKind::Extension,
                    0,
                    extensionEstimate
                });
            } else if (diagnostics) {
                ++diagnostics->extensionSourcesSkipped;
                diagnostics->extensionSourceSkippedRawCandidateCount += extensionEstimate;
            }
        }

        std::sort(
            sources.begin(),
            sources.end(),
            [](const CandidateSource& lhs, const CandidateSource& rhs) {
                if (lhs.kind != rhs.kind) {
                    return lhs.kind < rhs.kind;
                }

                if (lhs.gram != rhs.gram) {
                    return lhs.gram < rhs.gram;
                }

                return lhs.estimatedCount < rhs.estimatedCount;
            }
        );

        sources.erase(
            std::unique(
                sources.begin(),
                sources.end(),
                [](const CandidateSource& lhs, const CandidateSource& rhs) {
                    return lhs.kind == rhs.kind && lhs.gram == rhs.gram;
                }
            ),
            sources.end()
        );

        std::sort(
            sources.begin(),
            sources.end(),
            [](const CandidateSource& lhs, const CandidateSource& rhs) {
                if (lhs.estimatedCount != rhs.estimatedCount) {
                    return lhs.estimatedCount < rhs.estimatedCount;
                }

                if (lhs.kind != rhs.kind) {
                    return lhs.kind < rhs.kind;
                }

                return lhs.gram < rhs.gram;
            }
        );

        return sources;
    }

    bool intersectCandidateSetWithExtensionCandidates(
        const IndexController::DeviceIndex& index,
        const IndexController::ExtensionSet& extensionFilter,
        std::vector<uint32_t>& candidates,
        bool& firstSource,
        IndexController::SearchDiagnostics* diagnostics
    ) {
        const std::size_t estimatedCount =
            estimateExtensionCandidateCountBeforeDedup(index, extensionFilter);

        if (diagnostics) {
            diagnostics->hasExtensionFilter = true;
            ++diagnostics->extensionSourcesUsed;
            diagnostics->extensionSourceRawCandidateCount += estimatedCount;
        }

        if (estimatedCount == 0) {
            candidates.clear();
            return false;
        }

        std::vector<uint32_t> extensionCandidates =
            collectExtensionCandidates(index, extensionFilter);

        if (diagnostics) {
            diagnostics->extensionSourceDedupCandidateCount += extensionCandidates.size();
        }

        if (extensionCandidates.empty()) {
            candidates.clear();
            return false;
        }

        if (firstSource) {
            candidates = std::move(extensionCandidates);
            firstSource = false;
            return !candidates.empty();
        }

        intersectSortedUniqueCandidates(candidates, extensionCandidates);
        return !candidates.empty();
    }

    bool intersectCandidateSetWithTrigram(
        const IndexController::DeviceIndex& index,
        uint32_t trigram,
        std::size_t postingCount,
        std::vector<uint32_t>& candidates,
        bool& firstTrigram
    ) {
        if (postingCount == 0) {
            candidates.clear();
            return false;
        }

        const bool hasLiveDelta = !index.liveDeltaFlatIndex.empty();

        if (firstTrigram) {
            candidates.reserve(postingCount);

            forEachRecordIdxForTrigram(
                index.trigramRanges,
                index.trigramPostings,
                trigram,
                [&](uint32_t recordIdx) {
                    candidates.push_back(recordIdx);
                }
            );

            if (hasLiveDelta) {
                forEachRecordIdxForTrigram(
                    index.liveDeltaFlatIndex,
                    trigram,
                    [&](uint32_t recordIdx) {
                        candidates.push_back(recordIdx);
                    }
                );

                std::sort(candidates.begin(), candidates.end());
                candidates.erase(
                    std::unique(candidates.begin(), candidates.end()),
                    candidates.end()
                );
            }

            firstTrigram = false;
            return !candidates.empty();
        }

        std::vector<uint32_t> trigramRecordIndices;
        trigramRecordIndices.reserve(postingCount);

        forEachRecordIdxForTrigram(
            index.trigramRanges,
            index.trigramPostings,
            trigram,
            [&](uint32_t recordIdx) {
                trigramRecordIndices.push_back(recordIdx);
            }
        );

        if (hasLiveDelta) {
            forEachRecordIdxForTrigram(
                index.liveDeltaFlatIndex,
                trigram,
                [&](uint32_t recordIdx) {
                    trigramRecordIndices.push_back(recordIdx);
                }
            );

            std::sort(trigramRecordIndices.begin(), trigramRecordIndices.end());
            trigramRecordIndices.erase(
                std::unique(trigramRecordIndices.begin(), trigramRecordIndices.end()),
                trigramRecordIndices.end()
            );
        }

        intersectSortedUniqueCandidates(candidates, trigramRecordIndices);
        return !candidates.empty();
    }

    bool intersectCandidateSetWithBigram(
        const IndexController::DeviceIndex& index,
        uint32_t bigram,
        std::size_t postingCount,
        std::vector<uint32_t>& candidates,
        bool& firstGram
    ) {
        if (postingCount == 0) {
            candidates.clear();
            return false;
        }

        const bool hasLiveDelta = !index.liveDeltaBigramFlatIndex.empty();

        if (firstGram) {
            candidates.reserve(postingCount);

            forEachRecordIdxForTrigram(
                index.bigramRanges,
                index.bigramPostings,
                bigram,
                [&](uint32_t recordIdx) {
                    candidates.push_back(recordIdx);
                }
            );

            if (hasLiveDelta) {
                forEachRecordIdxForTrigram(
                    index.liveDeltaBigramFlatIndex,
                    bigram,
                    [&](uint32_t recordIdx) {
                        candidates.push_back(recordIdx);
                    }
                );

                std::sort(candidates.begin(), candidates.end());
                candidates.erase(
                    std::unique(candidates.begin(), candidates.end()),
                    candidates.end()
                );
            }

            firstGram = false;
            return !candidates.empty();
        }

        std::vector<uint32_t> bigramRecordIndices;
        bigramRecordIndices.reserve(postingCount);

        forEachRecordIdxForTrigram(
            index.bigramRanges,
            index.bigramPostings,
            bigram,
            [&](uint32_t recordIdx) {
                bigramRecordIndices.push_back(recordIdx);
            }
        );

        if (hasLiveDelta) {
            forEachRecordIdxForTrigram(
                index.liveDeltaBigramFlatIndex,
                bigram,
                [&](uint32_t recordIdx) {
                    bigramRecordIndices.push_back(recordIdx);
                }
            );

            std::sort(bigramRecordIndices.begin(), bigramRecordIndices.end());
            bigramRecordIndices.erase(
                std::unique(bigramRecordIndices.begin(), bigramRecordIndices.end()),
                bigramRecordIndices.end()
            );
        }

        intersectSortedUniqueCandidates(candidates, bigramRecordIndices);
        return !candidates.empty();
    }

    bool intersectCandidateSetWithGram(
        const IndexController::DeviceIndex& index,
        const QueryGram& queryGram,
        std::vector<uint32_t>& candidates,
        bool& firstGram
    ) {
        if (queryGram.kind == QueryGramKind::Bigram) {
            return intersectCandidateSetWithBigram(
                index,
                queryGram.gram,
                queryGram.postingCount,
                candidates,
                firstGram
            );
        }

        return intersectCandidateSetWithTrigram(
            index,
            queryGram.gram,
            queryGram.postingCount,
            candidates,
            firstGram
        );
    }

    bool intersectCandidateSetWithSource(
        const IndexController::DeviceIndex& index,
        const CandidateSource& source,
        const IndexController::ExtensionSet& extensionFilter,
        std::vector<uint32_t>& candidates,
        bool& firstSource,
        IndexController::SearchDiagnostics* diagnostics
    ) {
        switch (source.kind) {
            case CandidateSourceKind::Bigram:
                if (diagnostics) {
                    ++diagnostics->bigramSourcesUsed;
                }

                return intersectCandidateSetWithBigram(
                    index,
                    source.gram,
                    source.estimatedCount,
                    candidates,
                    firstSource
                );

            case CandidateSourceKind::Trigram:
                if (diagnostics) {
                    ++diagnostics->trigramSourcesUsed;
                }

                return intersectCandidateSetWithTrigram(
                    index,
                    source.gram,
                    source.estimatedCount,
                    candidates,
                    firstSource
                );

            case CandidateSourceKind::Extension:
                return intersectCandidateSetWithExtensionCandidates(
                    index,
                    extensionFilter,
                    candidates,
                    firstSource,
                    diagnostics
                );
        }

        candidates.clear();
        return false;
    }

    // Overload using TrigramEntry
    bool containsTrigram(
        const std::vector<IndexController::TrigramEntry>& index,
        uint32_t trigram)
    {
        const auto range = std::equal_range(
            index.begin(),
            index.end(),
            IndexController::TrigramEntry{trigram, 0},
            [](const auto& a, const auto& b) {
                return a.trigram < b.trigram;
            }
        );

        return range.first != range.second;
    }

    // Overload using compacted trigram index
    bool containsTrigram(
        const std::vector<IndexController::TrigramRange>& ranges,
        uint32_t trigram)
    {
        const auto it = std::lower_bound(
            ranges.begin(),
            ranges.end(),
            IndexController::TrigramRange{trigram, 0, 0},
            [](const auto& a, const auto& b) {
                return a.trigram < b.trigram;
            }
        );

        return it != ranges.end() && it->trigram == trigram;
    }

    std::size_t totalDecodedTrigramPostingCount(
        const std::vector<IndexController::TrigramRange>& ranges
    ) {
        std::size_t total = 0;

        for (const IndexController::TrigramRange& range : ranges) {
            total += range.count;
        }

        return total;
    }

    void buildCompactTrigramIndexFromSortedEntries(
        const std::vector<IndexController::TrigramEntry>& sortedEntries,
        std::vector<IndexController::TrigramRange>& ranges,
        std::vector<uint8_t>& postings)
    {
        ranges.clear();
        postings.clear();

        if (sortedEntries.empty()) {
            ranges.shrink_to_fit();
            postings.shrink_to_fit();
            return;
        }

        // Varint-delta encoded postings are usually much smaller than the raw
        // uint32_t posting stream. Reserving the raw byte size prevents repeated
        // reallocations during the first build while still allowing shrink_to_fit()
        // to release the unused tail below.
        postings.reserve(sortedEntries.size() * sizeof(uint32_t));

        std::size_t i = 0;

        while (i < sortedEntries.size()) {
            const uint32_t trigram = sortedEntries[i].trigram;
            const uint32_t offset = static_cast<uint32_t>(postings.size());

            uint32_t count = 0;
            uint32_t previousRecordIdx = 0;
            bool firstPosting = true;

            do {
                appendCompressedPosting(
                    postings,
                    sortedEntries[i].recordIdx,
                    previousRecordIdx,
                    firstPosting
                );

                ++count;
                ++i;
            } while (i < sortedEntries.size() && sortedEntries[i].trigram == trigram);

            ranges.push_back({
                trigram,
                offset,
                count
            });
        }

        ranges.shrink_to_fit();
        postings.shrink_to_fit();
    }

    void buildCompactBigramIndexFromSortedEntries(
        const std::vector<IndexController::BigramEntry>& sortedEntries,
        std::vector<IndexController::BigramRange>& ranges,
        std::vector<uint8_t>& postings)
    {
        buildCompactTrigramIndexFromSortedEntries(sortedEntries, ranges, postings);
    }

    RegexPrefilterPlan buildRegexPrefilterPlan(
        std::string_view pattern,
        std::string_view lowercasePattern
    ) {
        RegexPrefilterPlan plan;

        /*
         * This is intentionally conservative. Each fact stored in the plan must be
         * mandatory for every possible match. RE2 remains the final source of truth
         * during refinement.
         *
         * requiredLiterals are lowercased for index lookup and case-insensitive
         * refinement. caseSensitiveRequiredLiterals preserve the user's original
         * regex text for case-sensitive pre-RE2 refinement.
         */
        plan.requiredLiterals = extractConservativeRegexLiteralRuns(lowercasePattern);
        plan.caseSensitiveRequiredLiterals = extractConservativeRegexLiteralRuns(pattern);

        plan.requiredExtensions = extractRegexFinalExtensionAlternation(lowercasePattern);
        if (!plan.requiredExtensions) {
            plan.requiredExtensions = extractRegexFinalSimpleExtension(lowercasePattern);
        }

        return plan;
    }

    bool containsAllRequiredRegexLiterals(
        std::string_view name,
        const std::vector<std::string>& requiredLiterals
    ) {
        for (const std::string& literal : requiredLiterals) {
            if (!IndexController::contains(name, literal)) {
                return false;
            }
        }

        return true;
    }

    std::vector<QueryGram> rarestGramsForRegexLiteral(
        const IndexController::DeviceIndex& index,
        std::string_view literal
    ) {
        std::vector<QueryGram> grams = gramsForKeyword(index, literal);

        /*
         * Every gram from a mandatory literal is also mandatory, so using all of
         * them is correct. However, intersecting many common grams can cost more
         * than simply refining a smaller candidate set with RE2. Keep only the
         * rarest few grams per literal as a safe, high-value prefilter.
         */
        static constexpr std::size_t MaxRegexGramsPerLiteral = 4;

        if (grams.size() > MaxRegexGramsPerLiteral) {
            grams.resize(MaxRegexGramsPerLiteral);
        }

        return grams;
    }

    std::vector<RankedRegexSource> rankedRegexSourcesForDevice(
        const IndexController::DeviceIndex& index,
        const RegexPrefilterPlan& plan,
        const EffectiveExtensionFilter& effectiveExtensionFilter
    ) {
        std::vector<RankedRegexSource> sources;

        /*
         * Explicit ext: filters and regex-derived extension filters have already
         * been combined into effectiveExtensionFilter. Add that combined set as
         * one ranked source so candidate generation only scans extension buckets
         * that can survive all extension constraints.
         */
        if (effectiveExtensionFilter.hasFilter()) {
            sources.push_back({
                CandidateSource{
                    CandidateSourceKind::Extension,
                    0,
                    estimateExtensionCandidateCountBeforeDedup(
                        index,
                        effectiveExtensionFilter.extensions
                    )
                },
                {}
            });
        }

        for (const std::string& literal : plan.requiredLiterals) {
            const std::vector<QueryGram> grams =
                rarestGramsForRegexLiteral(index, literal);

            sources.reserve(sources.size() + grams.size());

            for (const QueryGram& gram : grams) {
                sources.push_back({
                    CandidateSource{
                        gram.kind == QueryGramKind::Bigram
                            ? CandidateSourceKind::Bigram
                            : CandidateSourceKind::Trigram,
                        gram.gram,
                        gram.postingCount
                    },
                    literal
                });
            }
        }

        std::sort(
            sources.begin(),
            sources.end(),
            [](const RankedRegexSource& lhs, const RankedRegexSource& rhs) {
                const CandidateSource& a = lhs.source;
                const CandidateSource& b = rhs.source;

                if (a.kind != b.kind) {
                    return a.kind < b.kind;
                }

                if (a.gram != b.gram) {
                    return a.gram < b.gram;
                }

                return a.estimatedCount < b.estimatedCount;
            }
        );

        sources.erase(
            std::unique(
                sources.begin(),
                sources.end(),
                [](const RankedRegexSource& lhs, const RankedRegexSource& rhs) {
                    return lhs.source.kind == rhs.source.kind &&
                           lhs.source.gram == rhs.source.gram;
                }
            ),
            sources.end()
        );

        std::sort(
            sources.begin(),
            sources.end(),
            [](const RankedRegexSource& lhs, const RankedRegexSource& rhs) {
                const CandidateSource& a = lhs.source;
                const CandidateSource& b = rhs.source;

                if (a.estimatedCount != b.estimatedCount) {
                    return a.estimatedCount < b.estimatedCount;
                }

                if (a.kind != b.kind) {
                    return a.kind < b.kind;
                }

                return a.gram < b.gram;
            }
        );

        return sources;
    }

    bool intersectCandidateSetWithRegexSource(
        const IndexController::DeviceIndex& index,
        const RankedRegexSource& rankedSource,
        const EffectiveExtensionFilter& effectiveExtensionFilter,
        std::vector<uint32_t>& candidates,
        bool& firstSource,
        IndexController::SearchDiagnostics* diagnostics
    ) {
        const CandidateSource& source = rankedSource.source;

        switch (source.kind) {
            case CandidateSourceKind::Bigram:
                if (diagnostics) {
                    ++diagnostics->bigramSourcesUsed;
                }

                return intersectCandidateSetWithBigram(
                    index,
                    source.gram,
                    source.estimatedCount,
                    candidates,
                    firstSource
                );

            case CandidateSourceKind::Trigram:
                if (diagnostics) {
                    ++diagnostics->trigramSourcesUsed;
                }

                return intersectCandidateSetWithTrigram(
                    index,
                    source.gram,
                    source.estimatedCount,
                    candidates,
                    firstSource
                );

            case CandidateSourceKind::Extension:
                if (!effectiveExtensionFilter.hasFilter()) {
                    candidates.clear();
                    return false;
                }

                return intersectCandidateSetWithExtensionCandidates(
                    index,
                    effectiveExtensionFilter.extensions,
                    candidates,
                    firstSource,
                    diagnostics
                );
        }

        candidates.clear();
        return false;
    }

    std::vector<uint32_t> collectBestFallbackRegexCandidates(
        const IndexController::DeviceIndex& index,
        const EffectiveExtensionFilter& effectiveExtensionFilter,
        IndexController::SearchDiagnostics* diagnostics
    ) {
        if (!effectiveExtensionFilter.hasFilter()) {
            return {};
        }

        if (diagnostics) {
            diagnostics->hasExtensionFilter = true;
            ++diagnostics->extensionSourcesUsed;
            diagnostics->extensionSourceRawCandidateCount +=
                estimateExtensionCandidateCountBeforeDedup(
                    index,
                    effectiveExtensionFilter.extensions
                );
        }

        std::vector<uint32_t> candidates =
            collectExtensionCandidates(index, effectiveExtensionFilter.extensions);

        if (diagnostics) {
            diagnostics->extensionSourceDedupCandidateCount += candidates.size();
            diagnostics->candidateCountBeforeRefine += candidates.size();
        }

        return candidates;
    }

    QByteArray liveEntryKey(quint64 parentInode, std::string_view name)
    {
        QByteArray key = QByteArray::number(static_cast<qulonglong>(parentInode));
        key.append('\0');
        key.append(name.data(), static_cast<qsizetype>(name.size()));
        return key;
    }

    QByteArray liveEntryKey(quint64 parentInode, const QByteArray& name)
    {
        QByteArray key = QByteArray::number(static_cast<qulonglong>(parentInode));
        key.append('\0');
        key.append(name);
        return key;
    }

    QByteArray namespacedLiveEntryKey(
        quint64 parentFsNamespace,
        quint64 parentInode,
        std::string_view name)
    {
        QByteArray key = QByteArray::number(static_cast<qulonglong>(parentFsNamespace));
        key.append('\0');
        key.append(QByteArray::number(static_cast<qulonglong>(parentInode)));
        key.append('\0');
        key.append(name.data(), static_cast<qsizetype>(name.size()));
        return key;
    }

    QByteArray namespacedLiveEntryKey(
        quint64 parentFsNamespace,
        quint64 parentInode,
        const QByteArray& name)
    {
        QByteArray key = QByteArray::number(static_cast<qulonglong>(parentFsNamespace));
        key.append('\0');
        key.append(QByteArray::number(static_cast<qulonglong>(parentInode)));
        key.append('\0');
        key.append(name);
        return key;
    }

    bool operationReferencesUnindexedNamespace(
            const IndexController::DeviceIndex& device,
            const LiveUpdateOperation& operation)
    {
        if (!device.hasFileRecordNamespaces()) {
            return false;
        }

        auto namespaceIsMissing = [&device](quint64 fsNamespace) {
            return fsNamespace != 0 &&
                   !device.hasIndexedFsNamespace(fsNamespace);
        };

        switch (operation.kind) {
            case LiveUpdateOperationKind::MetadataChanged:
                return namespaceIsMissing(operation.fsNamespace);

            case LiveUpdateOperationKind::Upsert:
                return namespaceIsMissing(operation.fsNamespace) ||
                       namespaceIsMissing(operation.parentFsNamespace);

            case LiveUpdateOperationKind::DeleteEntry:
                return namespaceIsMissing(operation.parentFsNamespace);

            case LiveUpdateOperationKind::NeedsRescan:
            case LiveUpdateOperationKind::Ignored:
            default:
                return false;
        }
    }

    QString formatBytes(quint64 bytes)
    {
        static constexpr double KiB = 1024.0;
        static constexpr double MiB = KiB * 1024.0;
        static constexpr double GiB = MiB * 1024.0;

        if (bytes >= static_cast<quint64>(GiB)) {
            return QStringLiteral("%1 GiB").arg(bytes / GiB, 0, 'f', 2);
        }

        if (bytes >= static_cast<quint64>(MiB)) {
            return QStringLiteral("%1 MiB").arg(bytes / MiB, 0, 'f', 2);
        }

        if (bytes >= static_cast<quint64>(KiB)) {
            return QStringLiteral("%1 KiB").arg(bytes / KiB, 0, 'f', 2);
        }

        return QStringLiteral("%1 B").arg(bytes);
    }

    QString formatBytesPerItem(quint64 bytes, std::size_t count)
    {
        if (count == 0) {
            return QStringLiteral("n/a");
        }

        const double bytesPerItem =
            static_cast<double>(bytes) / static_cast<double>(count);

        return QStringLiteral("%1 B").arg(bytesPerItem, 0, 'f', 2);
    }

    template <typename Vector>
    quint64 vectorCapacityBytes(const Vector& vector)
    {
        using ValueType = typename Vector::value_type;
        return static_cast<quint64>(vector.capacity()) * sizeof(ValueType);
    }

    struct LowercasePoolOpportunity {
        std::size_t validRecords = 0;
        std::size_t invalidStringRefs = 0;

        std::size_t recordsWithAsciiUppercase = 0;
        std::size_t recordsWithoutAsciiUppercase = 0;

        std::size_t nameBytesWithAsciiUppercase = 0;
        std::size_t nameBytesWithoutAsciiUppercase = 0;
        std::size_t asciiUppercaseByteCount = 0;

        [[nodiscard]] std::size_t sparseLowercasePoolBytes() const noexcept
        {
            return nameBytesWithAsciiUppercase;
        }

        [[nodiscard]] std::size_t totalNameBytes() const noexcept
        {
            return nameBytesWithAsciiUppercase + nameBytesWithoutAsciiUppercase;
        }
    };

    struct TrigramDistributionStats {
        std::size_t rangeCount = 0;
        std::size_t postingCount = 0;

        uint32_t minPostingListSize = 0;
        uint32_t p50PostingListSize = 0;
        uint32_t p90PostingListSize = 0;
        uint32_t p95PostingListSize = 0;
        uint32_t p99PostingListSize = 0;
        uint32_t maxPostingListSize = 0;

        std::size_t top10PostingEntries = 0;
        std::size_t top100PostingEntries = 0;
        std::size_t postingListsWithOneEntry = 0;
        std::size_t postingListsWithAtLeast1024Entries = 0;
        std::size_t postingListsWithAtLeast65536Entries = 0;

        quint64 rawUint32PostingBytes = 0;
        quint64 compressedPostingBytes = 0;
        quint64 compressedPostingSavingBytes = 0;
    };

    struct CompressedTrigramValidationStats {
        std::size_t rangesChecked = 0;
        std::size_t invalidOffsets = 0;
        std::size_t decodeFailures = 0;
        std::size_t nonMonotonicLists = 0;
        std::size_t outOfRangeRecordRefs = 0;
        std::size_t trailingBytesInRanges = 0;
    };

    CompressedTrigramValidationStats validateCompressedTrigramIndex(
        const std::vector<IndexController::TrigramRange>& ranges,
        const std::vector<uint8_t>& postings,
        std::size_t fileRecordCount)
    {
        CompressedTrigramValidationStats stats;
        stats.rangesChecked = ranges.size();

        for (std::size_t rangeIdx = 0; rangeIdx < ranges.size(); ++rangeIdx) {
            const IndexController::TrigramRange& range = ranges[rangeIdx];

            if (range.offset > postings.size()) {
                ++stats.invalidOffsets;
                ++stats.decodeFailures;
                continue;
            }

            const std::size_t rangeEnd =
                rangeIdx + 1 < ranges.size()
                    ? static_cast<std::size_t>(ranges[rangeIdx + 1].offset)
                    : postings.size();

            if (rangeEnd < range.offset || rangeEnd > postings.size()) {
                ++stats.invalidOffsets;
                ++stats.decodeFailures;
                continue;
            }

            std::size_t readOffset = range.offset;
            uint32_t previousRecordIdx = 0;

            for (uint32_t decodedCount = 0; decodedCount < range.count; ++decodedCount) {
                uint32_t encodedValue = 0;

                if (!readUnsignedVarint(
                        postings,
                        readOffset,
                        rangeEnd,
                        encodedValue
                    )) {
                    ++stats.decodeFailures;
                    break;
                }

                const uint32_t recordIdx = decodedCount == 0
                    ? encodedValue
                    : previousRecordIdx + encodedValue;

                if (decodedCount != 0 && recordIdx < previousRecordIdx) {
                    ++stats.nonMonotonicLists;
                }

                if (recordIdx >= fileRecordCount) {
                    ++stats.outOfRangeRecordRefs;
                }

                previousRecordIdx = recordIdx;
            }

            if (readOffset != rangeEnd) {
                ++stats.trailingBytesInRanges;
            }
        }

        return stats;
    }

    TrigramDistributionStats calculateTrigramDistributionStats(
        const std::vector<IndexController::TrigramRange>& ranges,
        const std::vector<uint8_t>& postings)
    {
        TrigramDistributionStats stats;
        stats.rangeCount = ranges.size();
        stats.compressedPostingBytes = postings.capacity();

        if (ranges.empty()) {
            return stats;
        }

        std::vector<uint32_t> counts;
        counts.reserve(ranges.size());

        for (const IndexController::TrigramRange& range : ranges) {
            counts.push_back(range.count);
            stats.postingCount += range.count;

            if (range.count == 1) {
                ++stats.postingListsWithOneEntry;
            }

            if (range.count >= 1024) {
                ++stats.postingListsWithAtLeast1024Entries;
            }

            if (range.count >= 65536) {
                ++stats.postingListsWithAtLeast65536Entries;
            }
        }

        std::sort(counts.begin(), counts.end());

        auto percentile = [&](double ratio) -> uint32_t {
            if (counts.empty()) {
                return 0;
            }

            const std::size_t index = std::min<std::size_t>(
                counts.size() - 1,
                static_cast<std::size_t>(
                    static_cast<double>(counts.size() - 1) * ratio
                )
            );

            return counts[index];
        };

        stats.minPostingListSize = counts.front();
        stats.p50PostingListSize = percentile(0.50);
        stats.p90PostingListSize = percentile(0.90);
        stats.p95PostingListSize = percentile(0.95);
        stats.p99PostingListSize = percentile(0.99);
        stats.maxPostingListSize = counts.back();

        for (std::size_t i = 0; i < counts.size() && i < 10; ++i) {
            stats.top10PostingEntries += counts[counts.size() - 1 - i];
        }

        for (std::size_t i = 0; i < counts.size() && i < 100; ++i) {
            stats.top100PostingEntries += counts[counts.size() - 1 - i];
        }

        stats.rawUint32PostingBytes =
            static_cast<quint64>(stats.postingCount) * sizeof(uint32_t);

        stats.compressedPostingSavingBytes =
            stats.rawUint32PostingBytes > stats.compressedPostingBytes
                ? stats.rawUint32PostingBytes - stats.compressedPostingBytes
                : 0;

        return stats;
    }

    struct FsIndexKeyWidthStats {
        std::size_t liveRecordsChecked = 0;
        std::size_t deletedRecordsSkipped = 0;
        std::size_t recordsRequiringUInt64Refs = 0;

        uint64_t maxFsIndex = 0;
        uint64_t maxParentFsIndex = 0;

        bool allLiveRefsFitUInt32 = true;
        bool selectedStorageMatchesLiveRecords = true;
    };

    FsIndexKeyWidthStats calculateFsIndexKeyWidthStats(
        const IndexController::DeviceIndex& device)
    {
        FsIndexKeyWidthStats stats;

        for (uint32_t recordIdx = 0;
             recordIdx < static_cast<uint32_t>(device.fileRecords.size());
             ++recordIdx) {
            if (device.isDeletedRecord(recordIdx)) {
                ++stats.deletedRecordsSkipped;
                continue;
            }

            ++stats.liveRecordsChecked;

            const FileRecord& record = device.fileRecords[recordIdx];

            stats.maxFsIndex = std::max<uint64_t>(
                stats.maxFsIndex,
                record.fsIndex
            );

            stats.maxParentFsIndex = std::max<uint64_t>(
                stats.maxParentFsIndex,
                record.parentFsIndex
            );

            if (!IndexController::DeviceIndex::fsIndexFitsUInt32(record.fsIndex) ||
                !IndexController::DeviceIndex::fsIndexFitsUInt32(record.parentFsIndex)) {
                ++stats.recordsRequiringUInt64Refs;
                }
             }

        stats.allLiveRefsFitUInt32 =
            stats.recordsRequiringUInt64Refs == 0;

        stats.selectedStorageMatchesLiveRecords =
            device.fsIndexRefStorage == IndexController::DeviceIndex::FsIndexRefStorage::UInt64 ||
            stats.allLiveRefsFitUInt32;

        return stats;
    }

    bool containsAsciiUppercase(std::string_view text, std::size_t* uppercaseByteCount = nullptr)
    {
        bool found = false;

        for (const unsigned char c : text) {
            if (c >= 'A' && c <= 'Z') {
                found = true;

                if (uppercaseByteCount) {
                    ++(*uppercaseByteCount);
                }
            }
        }

        return found;
    }

    LowercasePoolOpportunity calculateLowercasePoolOpportunity(
        const IndexController::DeviceIndex& device)
    {
        LowercasePoolOpportunity opportunity;

        for (const FileRecord& record : device.fileRecords) {
            if (record.nameOffset + record.nameLen > device.stringPool.size()) {
                ++opportunity.invalidStringRefs;
                continue;
            }

            ++opportunity.validRecords;

            const std::string_view name(
                &device.stringPool[record.nameOffset],
                record.nameLen
            );

            std::size_t uppercaseByteCount = 0;
            const bool hasAsciiUppercase =
                containsAsciiUppercase(name, &uppercaseByteCount);

            opportunity.asciiUppercaseByteCount += uppercaseByteCount;

            if (hasAsciiUppercase) {
                ++opportunity.recordsWithAsciiUppercase;
                opportunity.nameBytesWithAsciiUppercase += record.nameLen;
            } else {
                ++opportunity.recordsWithoutAsciiUppercase;
                opportunity.nameBytesWithoutAsciiUppercase += record.nameLen;
            }
        }

        return opportunity;
    }

    template <typename Map>
    quint64 approximateUnorderedMapBucketBytes(const Map& map)
    {
        return static_cast<quint64>(map.bucket_count()) * sizeof(void*);
    }

    template <typename Map>
    quint64 approximateUnorderedMapNodePayloadBytes(const Map& map)
    {
        return static_cast<quint64>(map.size()) * sizeof(typename Map::value_type);
    }

    template <typename Map>
    quint64 estimatedUnorderedMapNodeOverheadBytes(const Map& map, quint64 overheadPerNode)
    {
        return static_cast<quint64>(map.size()) * overheadPerNode;
    }

    template <typename Map>
    void writeUnorderedMapOverheadEstimate(QTextStream& out, const Map& map, const QString& indent)
    {
        out << indent << "estimated node overhead only, assuming 16/24/32 bytes per node: "
            << formatBytes(estimatedUnorderedMapNodeOverheadBytes(map, 16))
            << " / "
            << formatBytes(estimatedUnorderedMapNodeOverheadBytes(map, 24))
            << " / "
            << formatBytes(estimatedUnorderedMapNodeOverheadBytes(map, 32))
            << '\n';

        out << indent << "estimated payload + buckets + 24-byte node overhead: "
            << formatBytes(
                approximateUnorderedMapNodePayloadBytes(map) +
                approximateUnorderedMapBucketBytes(map) +
                estimatedUnorderedMapNodeOverheadBytes(map, 24)
            )
            << '\n';
    }

    QString allocatorMemoryText()
    {
        QString text;
        QTextStream out(&text);

        out << "Allocator memory:\n";

#if defined(__GLIBC__)
        const struct mallinfo2 info = mallinfo2();

        out << "  glibc mallinfo2:\n";
        out << "    arena: " << formatBytes(static_cast<quint64>(info.arena))
            << " (non-mmapped heap space)\n";
        out << "    ordblks: " << info.ordblks
            << " (free chunks)\n";
        out << "    hblks: " << info.hblks
            << " (mmapped regions)\n";
        out << "    hblkhd: " << formatBytes(static_cast<quint64>(info.hblkhd))
            << " (mmapped region bytes)\n";
        out << "    uordblks: " << formatBytes(static_cast<quint64>(info.uordblks))
            << " (allocated bytes)\n";
        out << "    fordblks: " << formatBytes(static_cast<quint64>(info.fordblks))
            << " (free bytes retained by allocator)\n";
        out << "    keepcost: " << formatBytes(static_cast<quint64>(info.keepcost))
            << " (top-most releasable bytes estimate)\n";
#else
        out << "  unavailable: mallinfo2 is only reported for glibc builds\n";
#endif

        return text;
    }

    QString processStatusMemoryText()
    {
        const qint64 pid = static_cast<qint64>(::getpid());
        const QString statusPath = QStringLiteral("/proc/%1/status").arg(pid);
        const QString statmPath = QStringLiteral("/proc/%1/statm").arg(pid);
        const QString smapsRollupPath = QStringLiteral("/proc/%1/smaps_rollup").arg(pid);

        QString text;
        QTextStream out(&text);

        out << "Process memory:\n";
        out << "  pid: " << pid << '\n';

        QFile statusFile(statusPath);
        bool foundStatusMemoryLine = false;

        if (!statusFile.open(QIODevice::ReadOnly | QIODevice::Text)) {
            out << "  " << statusPath << ": unavailable (could not be read)\n";
        } else {
            out << "  from " << statusPath << ":\n";

            const QByteArray contents = statusFile.readAll();
            const QList<QByteArray> lines = contents.split('\n');

            for (QByteArray line : lines) {
                line = line.trimmed();

                if (line.startsWith("VmPeak:") ||
                    line.startsWith("VmSize:") ||
                    line.startsWith("VmLck:") ||
                    line.startsWith("VmPin:") ||
                    line.startsWith("VmHWM:") ||
                    line.startsWith("VmRSS:") ||
                    line.startsWith("RssAnon:") ||
                    line.startsWith("RssFile:") ||
                    line.startsWith("RssShmem:")) {
                    out << "    " << QString::fromUtf8(line) << '\n';
                    foundStatusMemoryLine = true;
                }
            }

            if (!foundStatusMemoryLine) {
                out << "    no Vm*/Rss* lines found";
                out << " (read " << contents.size() << " bytes)\n";
            }
        }

        QFile statmFile(statmPath);

        if (!statmFile.open(QIODevice::ReadOnly | QIODevice::Text)) {
            out << "  " << statmPath << ": unavailable (could not be read)\n";
            return text;
        }

        const QByteArray statmContents = statmFile.readAll().trimmed();
        const QList<QByteArray> fields = statmContents.split(' ');
        const long pageSize = ::sysconf(_SC_PAGESIZE);

        out << "  from " << statmPath << ":\n";
        out << "    raw: " << QString::fromUtf8(statmContents) << '\n';

        if (pageSize <= 0) {
            out << "    page size: unavailable\n";
            return text;
        }

        out << "    page size: " << pageSize << " bytes\n";

        auto fieldToBytes = [&](int index) -> std::optional<quint64> {
            if (index < 0 || index >= fields.size()) {
                return std::nullopt;
            }

            bool ok = false;
            const quint64 pages = fields.at(index).toULongLong(&ok);

            if (!ok) {
                return std::nullopt;
            }

            return pages * static_cast<quint64>(pageSize);
        };

        const std::optional<quint64> sizeBytes = fieldToBytes(0);
        const std::optional<quint64> residentBytes = fieldToBytes(1);
        const std::optional<quint64> sharedBytes = fieldToBytes(2);
        const std::optional<quint64> textBytes = fieldToBytes(3);
        const std::optional<quint64> dataBytes = fieldToBytes(5);

        if (sizeBytes) {
            out << "    size: " << formatBytes(*sizeBytes) << '\n';
        }

        if (residentBytes) {
            out << "    resident: " << formatBytes(*residentBytes) << '\n';
        }

        if (sharedBytes) {
            out << "    shared: " << formatBytes(*sharedBytes) << '\n';
        }

        if (textBytes) {
            out << "    text: " << formatBytes(*textBytes) << '\n';
        }

        if (dataBytes) {
            out << "    data + stack: " << formatBytes(*dataBytes) << '\n';
        }

        QFile smapsRollupFile(smapsRollupPath);

        if (!smapsRollupFile.open(QIODevice::ReadOnly | QIODevice::Text)) {
            out << "  " << smapsRollupPath << ": unavailable (could not be read)\n";
            return text;
        }

        out << "  from " << smapsRollupPath << ":\n";

        const QByteArray smapsRollupContents = smapsRollupFile.readAll();
        const QList<QByteArray> smapsRollupLines = smapsRollupContents.split('\n');

        bool foundSmapsRollupLine = false;

        for (QByteArray line : smapsRollupLines) {
            line = line.trimmed();

            if (line.startsWith("Rss:") ||
                line.startsWith("Pss:") ||
                line.startsWith("Pss_Dirty:") ||
                line.startsWith("Shared_Clean:") ||
                line.startsWith("Shared_Dirty:") ||
                line.startsWith("Private_Clean:") ||
                line.startsWith("Private_Dirty:") ||
                line.startsWith("Referenced:") ||
                line.startsWith("Anonymous:") ||
                line.startsWith("AnonHugePages:") ||
                line.startsWith("Swap:") ||
                line.startsWith("SwapPss:")) {
                out << "    " << QString::fromUtf8(line) << '\n';
                foundSmapsRollupLine = true;
            }
        }

        if (!foundSmapsRollupLine) {
            out << "    no selected smaps_rollup lines found";
            out << " (read " << smapsRollupContents.size() << " bytes)\n";
        }

        return text;
    }
}

IndexController::IndexController(QObject* parent)
    : QObject(parent)
{
}

void IndexController::setSavedIndexInfoProvider(SavedIndexInfoProvider provider)
{
    std::unique_lock lock(indexMutex_);
    savedIndexInfoProvider_ = std::move(provider);
}

void IndexController::DeviceIndex::buildBigramIndexParallel()
{
#ifdef KERYTHING_ENABLE_LOGGING
    std::cerr << "Building compact bigram index in parallel..." << std::endl;
#endif

    liveDeltaBigramFlatIndex.clear();

    std::size_t totalBigrams = 0;

    for (const FileRecord& rec : fileRecords) {
        if (rec.nameLen >= 2) {
            totalBigrams += rec.nameLen - 1;
        }
    }

    std::vector<BigramEntry> flatEntries;
    flatEntries.resize(totalBigrams);

    const std::size_t numRecords = fileRecords.size();
    std::vector<std::size_t> startOffsets(numRecords);

    std::size_t currentOffset = 0;
    for (std::size_t i = 0; i < numRecords; ++i) {
        startOffsets[i] = currentOffset;

        if (fileRecords[i].nameLen >= 2) {
            currentOffset += fileRecords[i].nameLen - 1;
        }
    }

    std::vector<uint32_t> workIndices(numRecords);
    std::iota(workIndices.begin(), workIndices.end(), 0);

    std::for_each(
        std::execution::par,
        workIndices.begin(),
        workIndices.end(),
        [&](uint32_t i) {
            const FileRecord& rec = fileRecords[i];

            if (rec.nameLen < 2) {
                return;
            }

            const std::string_view name = lowercaseRecordName(rec, i);

            if (name.size() < 2) {
                return;
            }

            std::size_t writePos = startOffsets[i];

            for (std::size_t j = 0; j <= name.size() - 2; ++j) {
                flatEntries[writePos++] = {
                    (static_cast<uint32_t>(static_cast<unsigned char>(name[j])) << 8) |
                    static_cast<uint32_t>(static_cast<unsigned char>(name[j + 1])),
                    i
                };
            }
        }
    );

#ifdef KERYTHING_ENABLE_LOGGING
    std::cerr << "Sorting " << flatEntries.size() << " bigrams..." << std::endl;
#endif

    std::sort(std::execution::par, flatEntries.begin(), flatEntries.end());

#ifdef KERYTHING_ENABLE_LOGGING
    std::cerr << "Removing duplicate bigrams..." << std::endl;
#endif

    auto last = std::unique(
        std::execution::par,
        flatEntries.begin(),
        flatEntries.end(),
        [](const auto& a, const auto& b) {
            return a.trigram == b.trigram && a.recordIdx == b.recordIdx;
        }
    );

    flatEntries.erase(last, flatEntries.end());

#ifdef KERYTHING_ENABLE_LOGGING
    std::cerr << "Compressing bigram index..." << std::endl;
#endif

    buildCompactBigramIndexFromSortedEntries(
        flatEntries,
        bigramRanges,
        bigramPostings
    );

#ifdef KERYTHING_ENABLE_LOGGING
    std::cerr << "Finished compact bigram index"
              << " ranges=" << bigramRanges.size()
              << " compressedPostingBytes=" << bigramPostings.size()
              << "\n";
#endif
}

const IndexController::DeviceIndex* IndexController::deviceIndex(quint64 indexId) const {
    std::shared_lock lock(indexMutex_);

    return deviceIndexUnlocked(indexId);
}

const IndexController::DeviceIndex* IndexController::deviceIndexUnlocked(quint64 indexId) const noexcept
{
    if (indexId >= indexLookupByIndexId_.size()) {
        return nullptr;
    }

    return indexLookupByIndexId_[static_cast<std::size_t>(indexId)];
}

IndexController::DeviceIndex* IndexController::deviceIndexUnlocked(quint64 indexId) noexcept
{
    if (indexId >= indexLookupByIndexId_.size()) {
        return nullptr;
    }

    return indexLookupByIndexId_[static_cast<std::size_t>(indexId)];
}

quint64 IndexController::addDevice(
    const QString& deviceId,
    const QString& devNode,
    const QString& fsType,
    const QString& label,
    const QStringList& mountPoints,
    const QString& primaryMountPoint,
    const std::vector<BlockDeviceMountInfo>& mounts,
    quint32 requestId
) {
    std::unique_lock lock(indexMutex_);

    // Check whether devNode is valid
    if (devNode.isEmpty()) {
        std::cerr << "IndexController: Empty devNode provided for requestId=" << requestId << "\n";
        return 0;
    }

    // Check whether a DeviceIndex with the given devNode already exists.
    // If so, update the existing DeviceIndex with the new information and clear
    // the file records and string pool.
    const auto existingDevNodeIt = indexIdByDevNode_.find(devNode);
    if (existingDevNodeIt != indexIdByDevNode_.end()) {
        const quint64 existingIndexId = existingDevNodeIt->second;

        if (DeviceIndex* existingDeviceIndex = deviceIndexUnlocked(existingIndexId)) {
            indexIdByRequestId_[requestId] = existingIndexId;

            DeviceIndex& deviceIndex = *existingDeviceIndex;
            deviceIndex.fsType = fsType;
            deviceIndex.label = label;
            deviceIndex.deviceId = deviceId;
            deviceIndex.devNode = devNode;
            deviceIndex.mountPoints = mountPoints;
            deviceIndex.primaryMountPoint = primaryMountPoint;
            deviceIndex.mounts = mounts;
            deviceIndex.mounted = !mountPoints.isEmpty();
            deviceIndex.isReady = false;
            deviceIndex.staleReasons = IndexStaleReason::None;
            deviceIndex.fileRecords.clear();
            deviceIndex.fileRecordNamespaces.clear();
            deviceIndex.indexedFsNamespaces.clear();
            deviceIndex.stringPool.clear();
            deviceIndex.deletedRecordBits.clear();
            deviceIndex.deletedRecordCount = 0;
            deviceIndex.lowercaseStringPool.clear();
            deviceIndex.lowercaseNameOffsetByRecord.clear();
            deviceIndex.trigramRanges.clear();
            deviceIndex.trigramPostings.clear();
            deviceIndex.bigramRanges.clear();
            deviceIndex.bigramPostings.clear();
            deviceIndex.liveDeltaFlatIndex.clear();
            deviceIndex.liveDeltaBigramFlatIndex.clear();
            deviceIndex.recordsByExtension.clear();
            deviceIndex.extensionIndexEntryCount = 0;
            deviceIndex.extensionIndexLiveDeltaEntries = 0;
            deviceIndex.fsIndexRefStorage = DeviceIndex::FsIndexRefStorage::UInt64;
            deviceIndex.directoryFsIndexRecordRefs32.clear();
            deviceIndex.directoryFsIndexRecordRefs64.clear();
            deviceIndex.liveDirectoryFsIndexRecordRefs32.clear();
            deviceIndex.liveDirectoryFsIndexRecordRefs64.clear();
            deviceIndex.fsIndexRecordRefs32.clear();
            deviceIndex.fsIndexRecordRefs64.clear();
            deviceIndex.liveFsIndexRecordRefs32.clear();
            deviceIndex.liveFsIndexRecordRefs64.clear();
            deviceIndex.namespacedDirectoryFsIndexRecordRefs.clear();
            deviceIndex.namespacedFsIndexRecordRefs.clear();
            deviceIndex.clearChildRecordIndex();
            deviceIndex.fsIndexLookupScratch.clear();
            deviceIndex.generation++;
            deviceIndex.lastIndexedTime = 0;

#ifdef KERYTHING_ENABLE_LOGGING
            std::cout << "IndexController: Device already exists, so it was reset for devNode="
                      << devNode.toStdString()
                      << " indexId=" << existingIndexId
                      << "\n";
#endif
            return 0;
        }

        // Stale path mapping: remove it and fall through to create a new device
        indexIdByDevNode_.erase(existingDevNodeIt);
    }

    quint64 indexId = nextIndexId_++;

    std::unique_ptr<DeviceIndex> deviceIndex = std::make_unique<DeviceIndex>();
    deviceIndex->indexId = indexId;
    deviceIndex->fsType = fsType;
    deviceIndex->label = label;
    deviceIndex->deviceId = deviceId;
    deviceIndex->devNode = devNode;
    deviceIndex->mountPoints = mountPoints;
    deviceIndex->primaryMountPoint = primaryMountPoint;
    deviceIndex->mounts = mounts;
    deviceIndex->mounted = !mountPoints.isEmpty();
    deviceIndex->staleReasons = IndexStaleReason::None;

    DeviceIndex* deviceIndexRaw = deviceIndex.get();

    indexByIndexId_.emplace(indexId, std::move(deviceIndex));

    if (indexId >= indexLookupByIndexId_.size()) {
        indexLookupByIndexId_.resize(static_cast<std::size_t>(indexId) + 1, nullptr);
    }

    indexLookupByIndexId_[static_cast<std::size_t>(indexId)] = deviceIndexRaw;

    indexIdByDevNode_[devNode] = indexId;
    indexIdByRequestId_[requestId] = indexId;

#ifdef KERYTHING_ENABLE_LOGGING
    std::cout << "IndexController: Added device " << devNode.toStdString()
              << " deviceId=" << deviceId.toStdString()
              << " devNode=" << devNode.toStdString()
              << " fsType=" << fsType.toStdString()
              << " indexId=" << indexId
              << " requestId=" << requestId << "\n";
#endif

    return indexId;
}

void IndexController::removeDeviceByIndexId(quint64 indexId) {
    bool removed = false;

    {
        std::unique_lock lock(indexMutex_);
        removed = removeDeviceByIndexIdUnlocked(indexId);
    }

    if (removed) {
        Q_EMIT deviceRemoved(indexId);
    }
}

bool IndexController::removeDeviceByDeviceId(const QString& deviceId)
{
    if (deviceId.isEmpty()) {
        return false;
    }

    quint64 removedIndexId = 0;
    bool removed = false;

    {
        std::unique_lock lock(indexMutex_);

        for (const auto& [indexId, deviceIndex] : indexByIndexId_) {
            if (deviceIndex && deviceIndex->deviceId == deviceId) {
                removedIndexId = indexId;
                removed = removeDeviceByIndexIdUnlocked(indexId);
                break;
            }
        }
    }

    if (removed) {
        Q_EMIT deviceRemoved(removedIndexId);
    }

    return removed;
}

bool IndexController::removeDeviceByIndexIdUnlocked(quint64 indexId) {
    // Look up the owning entry in the indexId -> DeviceIndex map.
    // We use find() instead of operator[] so we don't accidentally create
    // a new empty entry if the indexId does not exist.
    const auto deviceIt = indexByIndexId_.find(indexId);
    if (deviceIt == indexByIndexId_.end()) {
        std::cerr << "IndexController: removeDeviceByIndexId: No device for indexId=" << indexId << "\n";
        return false;
    }

    // Capture the device path before removing the DeviceIndex object.
    // We need this to clean up the reverse lookup map as well.
    const QString devicePath = deviceIt->second->devNode;

    // Remove the devicePath -> indexId mapping, but only if it still points
    // to the same device we are removing.
    const auto pathIt = indexIdByDevNode_.find(devicePath);
    if (pathIt != indexIdByDevNode_.end() && pathIt->second == indexId) {
        indexIdByDevNode_.erase(pathIt);
    }

    // Remove any requestId -> indexId entries that refer to this device.
    // This keeps the request lookup table from holding stale references after
    // a cancellation or failed scan.
    for (auto it = indexIdByRequestId_.begin(); it != indexIdByRequestId_.end(); ) {
        if (it->second == indexId) {
            it = indexIdByRequestId_.erase(it);
        } else {
            ++it;
        }
    }

    // Finally remove the owned DeviceIndex itself.
    if (indexId < indexLookupByIndexId_.size()) {
        indexLookupByIndexId_[static_cast<std::size_t>(indexId)] = nullptr;
    }

    indexByIndexId_.erase(deviceIt);

#ifdef KERYTHING_ENABLE_LOGGING
    std::cout << "IndexController: Removed device"
              << " devNode=" << devicePath.toStdString()
              << " indexId=" << indexId << "\n";
#endif

    return true;
}

bool IndexController::removeDeviceByRequestId(quint32 requestId) {
    quint64 removedIndexId = 0;
    bool removed = false;

    {
        std::unique_lock lock(indexMutex_);

        // Resolve the request to the device it belongs to.
        const auto requestIt = indexIdByRequestId_.find(requestId);
        if (requestIt == indexIdByRequestId_.end()) {
            return false;
        }

        removedIndexId = requestIt->second;

        // Remove the request mapping first so we don't leave a stale in-flight request.
        indexIdByRequestId_.erase(requestIt);

        // Remove the associated device and all of its reverse mappings.
        removed = removeDeviceByIndexIdUnlocked(removedIndexId);
    }

    if (removed) {
        Q_EMIT deviceRemoved(removedIndexId);
    }

    return removed;
}

void IndexController::appendDeviceFileRecordsByRequestId(const quint32 requestId, const std::vector<FileRecord> &records) {
    std::unique_lock lock(indexMutex_);

    const auto existingIndexIdIt = indexIdByRequestId_.find(requestId);
    if (existingIndexIdIt == indexIdByRequestId_.end()) {
        std::cerr << "IndexController: appendDeviceFileRecords: No device index for requestId=" << requestId << "\n";
        return;
    }

    const quint64 existingIndexId = existingIndexIdIt->second;

    const auto existingDeviceIndexIt = indexByIndexId_.find(existingIndexId);
    if (existingDeviceIndexIt == indexByIndexId_.end()) {
        std::cerr << "IndexController: appendDeviceFileRecords: No device index for indexId=" << existingIndexId
                  << " requestId=" << requestId << "\n";
        return;
    }

    DeviceIndex& deviceIndex = *existingDeviceIndexIt->second;

#ifdef KERYTHING_ENABLE_LOGGING
    std::cout << "IndexController: Appending " << records.size()
              << " file records to device " << deviceIndex.devNode.toStdString() << "\n";
#endif

    // Get the count of how many file records were the index before appending
    const std::size_t fileRecordsCountBefore = deviceIndex.fileRecords.size();

    // Reserve space for the new records
    deviceIndex.fileRecords.reserve(fileRecordsCountBefore + records.size());

    // Insert the new records into the device index.
    // Parent pointers are resolved once after the full scan has completed.
    deviceIndex.fileRecords.insert(deviceIndex.fileRecords.end(), records.begin(), records.end());
    deviceIndex.resizeDeletedRecordBitsForRecordCount(deviceIndex.fileRecords.size());

#ifdef KERYTHING_ENABLE_LOGGING
    std::cout << "IndexController: The index now contains " << deviceIndex.fileRecords.size()
              << " file records for device devNode=" << deviceIndex.devNode.toStdString() << "\n";
#endif
}

void IndexController::appendDeviceFileRecordNamespacesByRequestId(
    const quint32 requestId,
    const std::vector<FileRecordNamespace>& namespaces)
{
    std::unique_lock lock(indexMutex_);

    const auto existingIndexIdIt = indexIdByRequestId_.find(requestId);
    if (existingIndexIdIt == indexIdByRequestId_.end()) {
        std::cerr << "IndexController: appendDeviceFileRecordNamespaces: No device index for requestId="
                  << requestId << "\n";
        return;
    }

    const quint64 existingIndexId = existingIndexIdIt->second;

    const auto existingDeviceIndexIt = indexByIndexId_.find(existingIndexId);
    if (existingDeviceIndexIt == indexByIndexId_.end()) {
        std::cerr << "IndexController: appendDeviceFileRecordNamespaces: No device index for indexId="
                  << existingIndexId
                  << " requestId=" << requestId << "\n";
        return;
    }

    DeviceIndex& deviceIndex = *existingDeviceIndexIt->second;

    deviceIndex.fileRecordNamespaces.reserve(
        deviceIndex.fileRecordNamespaces.size() + namespaces.size()
    );

    deviceIndex.fileRecordNamespaces.insert(
        deviceIndex.fileRecordNamespaces.end(),
        namespaces.begin(),
        namespaces.end()
    );

#ifdef KERYTHING_ENABLE_LOGGING
    std::cout << "IndexController: Appended " << namespaces.size()
              << " file record namespace entries to device "
              << deviceIndex.devNode.toStdString()
              << " namespace entries now="
              << deviceIndex.fileRecordNamespaces.size()
              << " fileRecords="
              << deviceIndex.fileRecords.size()
              << "\n";
#endif
}

void IndexController::appendDeviceStringPoolByRequestId(const quint32 requestId, QByteArrayView stringPool) {
    std::unique_lock lock(indexMutex_);

    const auto existingIndexIdIt = indexIdByRequestId_.find(requestId);
    if (existingIndexIdIt == indexIdByRequestId_.end()) {
        std::cerr << "IndexController: appendDeviceFileRecords: No device index for requestId=" << requestId << "\n";
        return;
    }

    const quint64 existingIndexId = existingIndexIdIt->second;

    const auto existingDeviceIndexIt = indexByIndexId_.find(existingIndexId);
    if (existingDeviceIndexIt == indexByIndexId_.end()) {
        std::cerr << "IndexController: appendDeviceFileRecords: No device index for indexId=" << existingIndexId
                  << " requestId=" << requestId << "\n";
        return;
    }

    DeviceIndex& deviceIndex = *existingDeviceIndexIt->second;

#ifdef KERYTHING_ENABLE_LOGGING
    std::cout << "IndexController: Appending " << stringPool.size()
              << " string pool characters to device devNode=" << deviceIndex.devNode.toStdString() << "\n";
#endif

    // Reserve space for the new records
    deviceIndex.stringPool.reserve(deviceIndex.stringPool.size() + static_cast<size_t>(stringPool.size()));

    // Insert the new string pool data into the device index
    deviceIndex.stringPool.insert(deviceIndex.stringPool.end(), stringPool.begin(), stringPool.end());

#ifdef KERYTHING_ENABLE_LOGGING
    std::cout << "IndexController: The index now contains " << deviceIndex.stringPool.size()
              << " string pool characters for device devNode=" << deviceIndex.devNode.toStdString() << "\n";
#endif
}

bool IndexController::validateScanSidecarsByRequestId(quint32 requestId, QString* errorText)
{
    std::shared_lock lock(indexMutex_);

    const auto existingIndexIdIt = indexIdByRequestId_.find(requestId);
    if (existingIndexIdIt == indexIdByRequestId_.end()) {
        if (errorText) {
            *errorText = QStringLiteral("No device index for requestId=%1").arg(requestId);
        }

        return false;
    }

    const quint64 existingIndexId = existingIndexIdIt->second;

    const auto existingDeviceIndexIt = indexByIndexId_.find(existingIndexId);
    if (existingDeviceIndexIt == indexByIndexId_.end() || !existingDeviceIndexIt->second) {
        if (errorText) {
            *errorText = QStringLiteral("No device index for indexId=%1 requestId=%2")
                .arg(existingIndexId)
                .arg(requestId);
        }

        return false;
    }

    const DeviceIndex& deviceIndex = *existingDeviceIndexIt->second;

    const bool namespaceSidecarRequired =
        deviceIndex.fsType.trimmed().compare(QStringLiteral("btrfs"), Qt::CaseInsensitive) == 0;

    if (namespaceSidecarRequired && deviceIndex.fileRecordNamespaces.empty()) {
        if (errorText) {
            *errorText = QStringLiteral(
                "FileRecordNamespace sidecar is required for Btrfs scans"
            );
        }

        return false;
    }

    if (!deviceIndex.fileRecordNamespaces.empty() &&
        deviceIndex.fileRecordNamespaces.size() != deviceIndex.fileRecords.size()) {
        if (errorText) {
            *errorText = QStringLiteral(
                "FileRecordNamespace sidecar count mismatch: namespaces=%1 records=%2"
            )
                .arg(deviceIndex.fileRecordNamespaces.size())
                .arg(deviceIndex.fileRecords.size());
        }

        return false;
    }

    return true;
}

bool IndexController::removeRequestId(quint32 requestId) {
    std::unique_lock lock(indexMutex_);

    return indexIdByRequestId_.erase(requestId) > 0;
}

bool IndexController::updateDeviceRuntimeStateByDeviceId(
    const QString& deviceId,
    bool mounted,
    bool showOfflineResults,
    const QStringList& mountPoints,
    const QString& primaryMountPoint,
    const std::vector<BlockDeviceMountInfo>& mounts
) {
    if (deviceId.isEmpty()) {
        return false;
    }

    std::unique_lock lock(indexMutex_);

    for (const auto& [indexId, deviceIndex] : indexByIndexId_) {
        if (!deviceIndex || deviceIndex->deviceId != deviceId) {
            continue;
        }

        deviceIndex->mounted = mounted;
        deviceIndex->showOfflineResults = showOfflineResults;

        if (!mountPoints.isEmpty() || !primaryMountPoint.isEmpty() || !mounted) {
            deviceIndex->mountPoints = mountPoints;
            deviceIndex->primaryMountPoint = primaryMountPoint;
            deviceIndex->mounts = mounts;
        }

#ifdef KERYTHING_ENABLE_LOGGING
        std::cout << "IndexController: Updated runtime state"
                  << " deviceId=" << deviceId.toStdString()
                  << " mounted=" << (mounted ? "true" : "false")
                  << " showOfflineResults=" << (showOfflineResults ? "true" : "false")
                  << " searchable=" << (deviceIndex->isSearchable() ? "true" : "false")
                  << "\n";
#endif

        return true;
    }

    return false;
}

IndexController::LiveUpdateApplyResult IndexController::applyLiveUpdateOperations(
    const QString& deviceId,
    const std::vector<LiveUpdateOperation>& operations)
{
    static quint64 nextLiveBatchDebugId = 1;
    const quint64 liveBatchDebugId = nextLiveBatchDebugId++;
    const auto batchStart = Clock::now();

    LiveUpdateApplyResult result;

    qsizetype operationUpserts = 0;
    qsizetype operationDeletes = 0;
    qsizetype operationMetadata = 0;
    qsizetype operationNeedsRescan = 0;
    qsizetype operationOther = 0;

    for (const LiveUpdateOperation& operation : operations) {
        switch (operation.kind) {
            case LiveUpdateOperationKind::Upsert:
                ++operationUpserts;
                break;
            case LiveUpdateOperationKind::DeleteEntry:
                ++operationDeletes;
                break;
            case LiveUpdateOperationKind::MetadataChanged:
                ++operationMetadata;
                break;
            case LiveUpdateOperationKind::NeedsRescan:
                ++operationNeedsRescan;
                break;
            default:
                ++operationOther;
                break;
        }
    }

#ifdef KERYTHING_ENABLE_LOGGING
    std::cerr << "live batch #" << liveBatchDebugId
              << " start deviceId=" << deviceId.toStdString()
              << " operations=" << operations.size()
              << " upserts=" << operationUpserts
              << " deletes=" << operationDeletes
              << " metadata=" << operationMetadata
              << " needsRescan=" << operationNeedsRescan
              << " other=" << operationOther
              << "\n";
#endif

    if (deviceId.isEmpty() || operations.empty()) {
        return result;
    }

    std::unique_lock lock(indexMutex_);

    DeviceIndex* targetIndex = nullptr;

    for (const auto& [indexId, deviceIndex] : indexByIndexId_) {
        if (deviceIndex && deviceIndex->deviceId == deviceId) {
            targetIndex = deviceIndex.get();
            break;
        }
    }

    if (!targetIndex || !targetIndex->isReady) {
        result.missingDevice = static_cast<qsizetype>(operations.size());

#ifdef KERYTHING_ENABLE_LOGGING
        std::cerr << "live batch #" << liveBatchDebugId
                  << " end missing device elapsed="
                  << elapsedMsSince(batchStart)
                  << "ms\n";
#endif

        return result;
    }

    const bool useNamespaces = targetIndex->hasFileRecordNamespaces();

#ifdef KERYTHING_ENABLE_LOGGING
    if (targetIndex->fsType.compare(QStringLiteral("btrfs"), Qt::CaseInsensitive) == 0 &&
        !useNamespaces) {
        std::cerr << "live batch #" << liveBatchDebugId
                  << " warning: Btrfs live update batch is not using namespace-aware matching"
                  << " fileRecords=" << targetIndex->fileRecords.size()
                  << " fileRecordNamespaces=" << targetIndex->fileRecordNamespaces.size()
                  << "\n";
    }
#endif

    if (useNamespaces) {
        for (const LiveUpdateOperation& operation : operations) {
            if ((operation.kind == LiveUpdateOperationKind::Upsert ||
                 operation.kind == LiveUpdateOperationKind::MetadataChanged) &&
                operation.fsNamespace == 0) {
                ++result.needsRescan;
            }

            if ((operation.kind == LiveUpdateOperationKind::Upsert ||
                 operation.kind == LiveUpdateOperationKind::DeleteEntry) &&
                operation.parentFsNamespace == 0) {
                ++result.needsRescan;
            }
        }

        if (result.needsRescan > 0) {
#ifdef KERYTHING_ENABLE_LOGGING
            std::cerr << "live batch #" << liveBatchDebugId
                      << " rejected namespace-aware operation batch because at least one operation had namespace 0"
                      << "\n";
#endif
            return result;
        }
    }

    std::vector<LiveUpdateOperation> filteredOperations;
    const std::vector<LiveUpdateOperation>* operationsToApply = &operations;

    if (useNamespaces) {
        filteredOperations.reserve(operations.size());

        for (const LiveUpdateOperation& operation : operations) {
            if (operationReferencesUnindexedNamespace(*targetIndex, operation)) {
                ++result.ignoredUnindexedNamespace;

#ifdef KERYTHING_ENABLE_LOGGING
                std::cerr << "live batch #" << liveBatchDebugId
                          << " ignored operation for unindexed namespace"
                          << " kind=" << liveUpdateOperationKindToString(operation.kind).toStdString()
                          << " fsNamespace=" << operation.fsNamespace
                          << " parentFsNamespace=" << operation.parentFsNamespace
                          << " inode=" << operation.inode
                          << " parentInode=" << operation.parentInode
                          << " name=" << operation.name.toStdString()
                          << "\n";
#endif
                continue;
            }

            filteredOperations.push_back(operation);
        }

        operationsToApply = &filteredOperations;

        if (operationsToApply->empty()) {
#ifdef KERYTHING_ENABLE_LOGGING
            std::cerr << "live batch #" << liveBatchDebugId
                      << " ignored all operations because they only referenced unindexed namespaces"
                      << " ignoredUnindexedNamespace=" << result.ignoredUnindexedNamespace
                      << "\n";
#endif
            return result;
        }
    }

#ifdef KERYTHING_ENABLE_LOGGING
    std::cerr << "live batch #" << liveBatchDebugId
              << " using parent-child index for live delete/destination lookups"
              << " childRecordIndexBuilt="
              << (targetIndex->childRecordIndexBuilt ? "true" : "false")
              << " liveParentRecordRefs=" << targetIndex->liveParentRecordRefs.size()
              << " childRecordIndexLiveDeltaEntries="
              << targetIndex->childRecordIndexLiveDeltaEntries
              << "\n";
#endif

    std::vector<LiveUpdateOperation> pendingUpserts;
    pendingUpserts.reserve(operations.size());

    bool trigramIndexNeedsSort = false;

    {
        PhaseTimer timer(
            QStringLiteral("live batch #%1 collect pending upserts").arg(liveBatchDebugId)
        );

        for (const LiveUpdateOperation& operation : *operationsToApply) {
            if (operation.kind == LiveUpdateOperationKind::Upsert) {
                pendingUpserts.push_back(operation);
            }
        }
    }

    if (!pendingUpserts.empty()) {
        PhaseTimer timer(
            QStringLiteral("live batch #%1 reserve upsert storage").arg(liveBatchDebugId),
            10
        );

        std::size_t stringBytesToAppend = 0;
        std::size_t lowercaseStringBytesToAppend = 0;
        std::size_t estimatedTrigramsToAppend = 0;
        std::size_t estimatedBigramsToAppend = 0;
        std::size_t estimatedDirectoriesToAppend = 0;

        for (const LiveUpdateOperation& operation : pendingUpserts) {
            const QByteArray nameUtf8 = operation.name.toUtf8();
            const std::size_t nameSize = static_cast<std::size_t>(nameUtf8.size());

            stringBytesToAppend += nameSize;

            if (operation.isDirectory) {
                ++estimatedDirectoriesToAppend;
            }

            bool hasAsciiUppercase = false;

            for (const unsigned char c : nameUtf8) {
                if (c >= 'A' && c <= 'Z') {
                    hasAsciiUppercase = true;
                    break;
                }
            }

            if (hasAsciiUppercase) {
                lowercaseStringBytesToAppend += nameSize;
            }

            if (nameSize >= 3) {
                estimatedTrigramsToAppend += nameSize - 2;
            }

            if (nameSize >= 2) {
                estimatedBigramsToAppend += nameSize - 1;
            }
        }

        targetIndex->fileRecords.reserve(
            targetIndex->fileRecords.size() + pendingUpserts.size()
        );

        targetIndex->reserveDeletedRecordBitsForRecordCount(
            targetIndex->fileRecords.size() + pendingUpserts.size()
        );

        targetIndex->stringPool.reserve(
            targetIndex->stringPool.size() + stringBytesToAppend
        );

        targetIndex->lowercaseStringPool.reserve(
            targetIndex->lowercaseStringPool.size() + lowercaseStringBytesToAppend
        );

        targetIndex->lowercaseNameOffsetByRecord.reserve(
            targetIndex->lowercaseNameOffsetByRecord.size() + pendingUpserts.size()
        );

        targetIndex->liveDeltaFlatIndex.reserve(
            targetIndex->liveDeltaFlatIndex.size() + estimatedTrigramsToAppend
        );

        targetIndex->liveDeltaBigramFlatIndex.reserve(
            targetIndex->liveDeltaBigramFlatIndex.size() + estimatedBigramsToAppend
        );

        if (targetIndex->fsIndexRefStorage == DeviceIndex::FsIndexRefStorage::UInt32) {
            targetIndex->liveFsIndexRecordRefs32.reserve(
                targetIndex->liveFsIndexRecordRefs32.size() + pendingUpserts.size()
            );

            targetIndex->liveDirectoryFsIndexRecordRefs32.reserve(
                targetIndex->liveDirectoryFsIndexRecordRefs32.size() + estimatedDirectoriesToAppend
            );
        } else {
            targetIndex->liveFsIndexRecordRefs64.reserve(
                targetIndex->liveFsIndexRecordRefs64.size() + pendingUpserts.size()
            );

            targetIndex->liveDirectoryFsIndexRecordRefs64.reserve(
                targetIndex->liveDirectoryFsIndexRecordRefs64.size() + estimatedDirectoriesToAppend
            );
        }

#ifdef KERYTHING_ENABLE_LOGGING
        std::cerr << "live batch #" << liveBatchDebugId
                  << " reserved upsert storage"
                  << " pendingUpserts=" << pendingUpserts.size()
                  << " stringBytesToAppend=" << stringBytesToAppend
                  << " lowercaseStringBytesToAppend=" << lowercaseStringBytesToAppend
                  << " estimatedTrigramsToAppend=" << estimatedTrigramsToAppend
                  << " estimatedBigramsToAppend=" << estimatedBigramsToAppend
                  << " fileRecords size/capacity="
                  << targetIndex->fileRecords.size()
                  << "/"
                  << targetIndex->fileRecords.capacity()
                  << " stringPool size/capacity="
                  << targetIndex->stringPool.size()
                  << "/"
                  << targetIndex->stringPool.capacity()
                  << "\n";
#endif
    }

    std::vector<uint8_t> consumedUpserts(pendingUpserts.size(), 0);
    QHash<quint64, std::vector<std::size_t>> pendingUpsertIndicesByInode;

    {
        PhaseTimer timer(
            QStringLiteral("live batch #%1 build pending upsert inode map").arg(liveBatchDebugId)
        );

        if (!pendingUpserts.empty()) {
            pendingUpsertIndicesByInode.reserve(static_cast<qsizetype>(pendingUpserts.size()));

            for (std::size_t upsertIdx = 0; upsertIdx < pendingUpserts.size(); ++upsertIdx) {
                const LiveUpdateOperation& pendingUpsert = pendingUpserts[upsertIdx];

                if (pendingUpsert.inode == 0) {
                    continue;
                }

                pendingUpsertIndicesByInode[pendingUpsert.inode].push_back(upsertIdx);
            }
        }
    }

    bool fsIndexMapsNeedRebuild = false;

    qsizetype deleteLookupsFound = 0;
    qsizetype deleteLookupsMissing = 0;
    qsizetype markDeletedTreeCalls = 0;
    qsizetype markDeletedTreeTotalDeleted = 0;

    {
        PhaseTimer timer(
            QStringLiteral("live batch #%1 process non-upsert operations").arg(liveBatchDebugId),
            10
        );

        for (const LiveUpdateOperation& operation : *operationsToApply) {
            if (operation.kind == LiveUpdateOperationKind::Upsert) {
                continue;
            }

            if (operation.kind == LiveUpdateOperationKind::MetadataChanged) {
                if (operation.inode == 0) {
                    ++result.missingInode;
                    continue;
                }

                bool updatedAny = false;

                if (useNamespaces) {
                    const std::optional<uint32_t> recordIdx =
                        targetIndex->recordIdxForNamespacedFsIndex(
                            operation.fsNamespace,
                            operation.inode
                        );

                    if (!recordIdx) {
                        ++result.missingInode;
                        continue;
                    }

                    if (*recordIdx < targetIndex->fileRecords.size() &&
                        !targetIndex->isDeletedRecord(*recordIdx)) {
                        FileRecord& record = targetIndex->fileRecords[*recordIdx];
                        const bool wasDirectory = (record.flags & FileRecord_IsDir) != 0;

                        updateFileRecordMetadataFromLiveUpdateOperation(record, operation);

                        const bool isDirectory = (record.flags & FileRecord_IsDir) != 0;
                        if (wasDirectory && !isDirectory) {
                            addRecordToExtensionIndexIfApplicable(*targetIndex, *recordIdx);
                        }

                        updatedAny = true;
                    }
                } else {
                    const std::vector<uint32_t>* recordIndices =
                        targetIndex->recordIndicesForFsIndex(operation.inode);

                    if (!recordIndices || recordIndices->empty()) {
                        ++result.missingInode;
                        continue;
                    }

                    for (const uint32_t recordIdx : *recordIndices) {
                        if (recordIdx >= targetIndex->fileRecords.size() ||
                            targetIndex->isDeletedRecord(recordIdx)) {
                            continue;
                        }

                        FileRecord& record = targetIndex->fileRecords[recordIdx];
                        const bool wasDirectory = (record.flags & FileRecord_IsDir) != 0;

                        updateFileRecordMetadataFromLiveUpdateOperation(record, operation);

                        const bool isDirectory = (record.flags & FileRecord_IsDir) != 0;
                        if (wasDirectory && !isDirectory) {
                            addRecordToExtensionIndexIfApplicable(*targetIndex, recordIdx);
                        }

                        updatedAny = true;
                    }
                }

                if (updatedAny) {
                    ++result.metadataChanged;
                }
                else {
                    ++result.missingInode;
                }

                continue;
            }

            if (operation.kind == LiveUpdateOperationKind::DeleteEntry) {
                if (operation.parentInode == 0 || operation.name.isEmpty()) {
                    ++result.missingEntry;
                    continue;
                }

                const QByteArray nameUtf8 = operation.name.toUtf8();
                if (nameUtf8.isEmpty()) {
                    ++result.missingEntry;
                    continue;
                }

                const std::string_view nameView(
                    nameUtf8.constData(),
                    static_cast<std::size_t>(nameUtf8.size())
                );

                std::optional<uint32_t> deleteRecordIdx =
                    useNamespaces
                        ? targetIndex->childRecordIdxForParentFsIndexAndName(
                            operation.parentFsNamespace,
                            operation.parentInode,
                            nameView
                        )
                        : targetIndex->childRecordIdxForParentFsIndexAndName(
                            0,
                            operation.parentInode,
                            nameView
                        );

                if (!deleteRecordIdx) {
                    deleteRecordIdx = findLiveEntryRecordByParentFsIndexAndNameFallback(
                        *targetIndex,
                        useNamespaces ? operation.parentFsNamespace : 0,
                        operation.parentInode,
                        nameView
                    );
                }

                if (!deleteRecordIdx) {
                    ++deleteLookupsMissing;
                    ++result.missingEntry;
                    continue;
                }

                ++deleteLookupsFound;

                const uint32_t recordIdx = *deleteRecordIdx;

                if (recordIdx >= targetIndex->fileRecords.size() ||
                    targetIndex->isDeletedRecord(recordIdx)) {
                    ++result.missingEntry;
                    continue;
                }

                const FileRecord& record = targetIndex->fileRecords[recordIdx];
                const FileRecordNamespace namespaceEntry = targetIndex->namespaceForRecord(recordIdx);

                std::size_t matchingUpsertIdx = pendingUpserts.size();

                const auto pendingUpsertIndicesIt =
                    pendingUpsertIndicesByInode.constFind(record.fsIndex);

                if (pendingUpsertIndicesIt != pendingUpsertIndicesByInode.cend()) {
                    for (const std::size_t upsertIdx : pendingUpsertIndicesIt.value()) {
                        if (consumedUpserts[upsertIdx] != 0) {
                            continue;
                        }

                        const LiveUpdateOperation& pendingUpsert = pendingUpserts[upsertIdx];

                        if (useNamespaces &&
                            pendingUpsert.fsNamespace != namespaceEntry.fsNamespace) {
                            continue;
                        }

                        matchingUpsertIdx = upsertIdx;
                        break;
                    }
                }

                if (matchingUpsertIdx != pendingUpserts.size()) {
                    const LiveUpdateOperation& pendingUpsert = pendingUpserts[matchingUpsertIdx];

                    const QByteArray pendingNameUtf8 = pendingUpsert.name.toUtf8();
                    if (pendingNameUtf8.isEmpty()) {
                        ++result.missingEntry;
                        continue;
                    }

                    const std::string_view pendingNameView(
                        pendingNameUtf8.constData(),
                        static_cast<std::size_t>(pendingNameUtf8.size())
                    );

                    std::optional<uint32_t> existingDestination =
                        useNamespaces
                            ? targetIndex->childRecordIdxForParentFsIndexAndName(
                                pendingUpsert.parentFsNamespace,
                                pendingUpsert.parentInode,
                                pendingNameView
                            )
                            : targetIndex->childRecordIdxForParentFsIndexAndName(
                                0,
                                pendingUpsert.parentInode,
                                pendingNameView
                            );

                    if (!existingDestination) {
                        existingDestination = findLiveEntryRecordByParentFsIndexAndNameFallback(
                            *targetIndex,
                            useNamespaces ? pendingUpsert.parentFsNamespace : 0,
                            pendingUpsert.parentInode,
                            pendingNameView
                        );

                        if (existingDestination) {
                            logChildLookupMissDiagnostic(
                                *targetIndex,
                                useNamespaces ? pendingUpsert.parentFsNamespace : 0,
                                pendingUpsert.parentInode,
                                pendingNameView,
                                *existingDestination
                            );
                        }
                    }

                    const bool selfParent = pendingUpsert.inode == pendingUpsert.parentInode &&
                        (!useNamespaces || pendingUpsert.fsNamespace == pendingUpsert.parentFsNamespace);
                    const auto destinationParent = useNamespaces
                        ? targetIndex->directoryRecordIdxForNamespacedFsIndex(
                              pendingUpsert.parentFsNamespace, pendingUpsert.parentInode)
                        : targetIndex->directoryRecordIdxForFsIndex(pendingUpsert.parentInode);

                    if (selfParent) {
                        targetIndex->reportInvalidParentChain(
                            recordIdx, recordIdx, "live move rejected: self-parenting");
                    }

                    if (selfParent || (destinationParent && !targetIndex->walkParentChain(
                            *destinationParent, [&](uint32_t ancestor) {
                                return ancestor != recordIdx;
                            }, "live move rejected: destination is within source subtree"))) {
                        // Keep both records intact and stop the paired upsert from
                        // applying the same invalid move through the fallback path.
                        consumedUpserts[matchingUpsertIdx] = 1;
                        ++result.needsRescan;
                        continue;
                    }

                    if (existingDestination && *existingDestination != recordIdx) {
                        ++markDeletedTreeCalls;

                        bool deletedDestinationDirectory = false;
                        const qsizetype deletedDestinationCount =
                            targetIndex->markDeletedRecordTree(
                                *existingDestination,
                                &deletedDestinationDirectory
                            );

                        markDeletedTreeTotalDeleted += deletedDestinationCount;

                        if (deletedDestinationDirectory) {
                            fsIndexMapsNeedRebuild = true;
                        }

                        if (deletedDestinationCount > 0) {
                            targetIndex->extensionIndexLiveDeltaEntries +=
                                static_cast<std::size_t>(deletedDestinationCount);
                            targetIndex->childRecordIndexLiveDeltaEntries +=
                                static_cast<std::size_t>(deletedDestinationCount);
                            result.deleted += deletedDestinationCount;
                        }
                    }

                    if (destinationParent && updateRecordIdentityFromLiveUpdateOperation(
                            *targetIndex,
                            recordIdx,
                            *destinationParent,
                            pendingUpsert
                    )) {
                        consumedUpserts[matchingUpsertIdx] = 1;
                        trigramIndexNeedsSort = true;

                        if (useNamespaces) {
                            fsIndexMapsNeedRebuild = true;
                        }

                        ++result.upserted;
                        continue;
                    }
                }

                ++markDeletedTreeCalls;

                bool deletedDirectory = false;
                const qsizetype deletedCount =
                    targetIndex->markDeletedRecordTree(recordIdx, &deletedDirectory);

                markDeletedTreeTotalDeleted += deletedCount;

                if (deletedDirectory) {
                    fsIndexMapsNeedRebuild = true;
                }

                if (deletedCount > 0) {
                    targetIndex->extensionIndexLiveDeltaEntries +=
                        static_cast<std::size_t>(deletedCount);
                    targetIndex->childRecordIndexLiveDeltaEntries +=
                        static_cast<std::size_t>(deletedCount);
                    result.deleted += deletedCount;
                }
                else {
                    ++result.missingEntry;
                }

                continue;
            }

            if (operation.kind == LiveUpdateOperationKind::NeedsRescan) {
                ++result.needsRescan;
                continue;
            }

            ++result.unsupported;
        }
    }

#ifdef KERYTHING_ENABLE_LOGGING
    std::cerr << "live batch #" << liveBatchDebugId
              << " non-upsert summary"
              << " deleteLookupsFound=" << deleteLookupsFound
              << " deleteLookupsMissing=" << deleteLookupsMissing
              << " markDeletedTreeCalls=" << markDeletedTreeCalls
              << " markDeletedTreeTotalDeleted=" << markDeletedTreeTotalDeleted
              << "\n";
#endif

    {
        PhaseTimer timer(
            QStringLiteral("live batch #%1 process pending upserts").arg(liveBatchDebugId),
            10
        );

        int upsertPass = 0;

        while (!pendingUpserts.empty()) {
            ++upsertPass;

            const auto passStart = Clock::now();

            bool madeProgress = false;
            std::vector<LiveUpdateOperation> stillPending;
            stillPending.reserve(pendingUpserts.size());

            qsizetype passApplied = 0;
            qsizetype passMissingParent = 0;
            qsizetype passNeedsRescan = 0;
            qsizetype passUnsupported = 0;

            for (std::size_t upsertIdx = 0; upsertIdx < pendingUpserts.size(); ++upsertIdx) {
                if (consumedUpserts[upsertIdx] != 0) {
                    continue;
                }

                const LiveUpdateOperation& operation = pendingUpserts[upsertIdx];

                const UpsertApplyResult upsertResult =
                    applyUpsertOperation(*targetIndex, operation);

                switch (upsertResult) {
                    case UpsertApplyResult::Applied:
                        ++result.upserted;
                        ++passApplied;
                        madeProgress = true;
                        trigramIndexNeedsSort = true;
                        break;

                    case UpsertApplyResult::AppliedNeedsFsIndexRebuild:
                        ++result.upserted;
                        ++passApplied;
                        madeProgress = true;
                        trigramIndexNeedsSort = true;
                        fsIndexMapsNeedRebuild = true;
                        break;

                    case UpsertApplyResult::MissingParent:
                        ++passMissingParent;
                        stillPending.push_back(operation);
                        break;

                    case UpsertApplyResult::NeedsRescan:
                        ++result.needsRescan;
                        ++passNeedsRescan;
                        break;

                    case UpsertApplyResult::Invalid:
                    case UpsertApplyResult::NotUpsert:
                        ++result.unsupported;
                        ++passUnsupported;
                        break;
                }
            }

#ifdef KERYTHING_ENABLE_LOGGING
            std::cerr << "live batch #" << liveBatchDebugId
                      << " upsert pass " << upsertPass
                      << " input=" << pendingUpserts.size()
                      << " applied=" << passApplied
                      << " missingParent=" << passMissingParent
                      << " needsRescan=" << passNeedsRescan
                      << " unsupported=" << passUnsupported
                      << " elapsed=" << elapsedMsSince(passStart)
                      << "ms\n";
#endif

            if (!madeProgress) {
                result.missingParent += static_cast<qsizetype>(stillPending.size());
                break;
            }

            pendingUpserts = std::move(stillPending);
            consumedUpserts.assign(pendingUpserts.size(), 0);
        }
    }

    if (fsIndexMapsNeedRebuild) {
        PhaseTimer timer(
            QStringLiteral("live batch #%1 rebuild fs index maps").arg(liveBatchDebugId),
            10
        );

        // Rebuild inode maps so deleted/replaced records no longer participate
        // in metadata updates, parent lookup, or future live-update matching.
        targetIndex->rebuildFsIndexMaps();
    }

    if (trigramIndexNeedsSort) {
        PhaseTimer timer(
            QStringLiteral("live batch #%1 sort live update trigram index").arg(liveBatchDebugId),
            10
        );

        sortLiveUpdateTrigramIndex(*targetIndex);
        sortLiveUpdateBigramIndex(*targetIndex);
    }

    if (targetIndex->fsIndexLiveRefCount() > 0) {
        PhaseTimer timer(
            QStringLiteral("live batch #%1 sort live fs-index refs").arg(liveBatchDebugId),
            10
        );

        sortLiveFsIndexRecordRefs(*targetIndex);
    }

    if (targetIndex->directoryFsIndexLiveRefCount() > 0) {
        PhaseTimer timer(
            QStringLiteral("live batch #%1 sort live directory fs-index refs").arg(liveBatchDebugId),
            10
        );

        sortLiveDirectoryFsIndexRecordRefs(*targetIndex);
    }

    if (!targetIndex->liveParentRecordRefs.empty()) {
        PhaseTimer timer(
            QStringLiteral("live batch #%1 sort live parent-child refs").arg(liveBatchDebugId),
            10
        );

        targetIndex->sortAndDeduplicateLiveParentRecordRefs();
    }

    if (targetIndex->shouldRebuildChildRecordIndexAfterLiveUpdates()) {
        PhaseTimer timer(
            QStringLiteral("live batch #%1 rebuild parent-child index").arg(liveBatchDebugId),
            10
        );

        targetIndex->rebuildChildRecordIndex();
    }

    if (shouldRebuildFsIndexAfterLiveUpdates(*targetIndex)) {
        PhaseTimer timer(
            QStringLiteral("live batch #%1 rebuild fs-index refs").arg(liveBatchDebugId),
            10
        );

        rebuildFsIndexAfterLiveUpdates(*targetIndex);
    }

    if (shouldRebuildTrigramIndexAfterLiveUpdates(*targetIndex)) {
        PhaseTimer timer(
             QStringLiteral("live batch #%1 rebuild trigram index").arg(liveBatchDebugId),
             10
        );

        rebuildTrigramIndexAfterLiveUpdates(*targetIndex);
    }

    if (shouldRebuildBigramIndexAfterLiveUpdates(*targetIndex)) {
        PhaseTimer timer(
             QStringLiteral("live batch #%1 rebuild bigram index").arg(liveBatchDebugId),
             10
        );

        rebuildBigramIndexAfterLiveUpdates(*targetIndex);
    }

    if (shouldRebuildExtensionIndexAfterLiveUpdates(*targetIndex)) {
        PhaseTimer timer(
            QStringLiteral("live batch #%1 rebuild extension index").arg(liveBatchDebugId),
            10
        );

        rebuildExtensionIndexAfterLiveUpdates(*targetIndex);
    }

    if (targetIndex->fsType.compare(QStringLiteral("btrfs"), Qt::CaseInsensitive) == 0 &&
        !targetIndex->hasFileRecordNamespaces()) {
        ++result.needsRescan;

#ifdef KERYTHING_ENABLE_LOGGING
        std::cerr << "live batch #" << liveBatchDebugId
                  << " error: Btrfs namespace sidecar invariant broken"
                  << " fileRecords=" << targetIndex->fileRecords.size()
                  << " fileRecordNamespaces=" << targetIndex->fileRecordNamespaces.size()
                  << "\n";
#endif
    }

#ifdef KERYTHING_ENABLE_LOGGING
    std::cout << "IndexController: applied live update operations"
              << " deviceId=" << deviceId.toStdString()
              << " metadataChanged=" << result.metadataChanged
              << " upserted=" << result.upserted
              << " deleted=" << result.deleted
              << " needsRescan=" << result.needsRescan
              << " unsupported=" << result.unsupported
              << " missingDevice=" << result.missingDevice
              << " missingInode=" << result.missingInode
              << " missingParent=" << result.missingParent
              << " missingEntry=" << result.missingEntry
              << " ignoredUnindexedNamespace=" << result.ignoredUnindexedNamespace
              << "\n";

    std::cerr << "live batch #" << liveBatchDebugId
              << " end elapsed=" << elapsedMsSince(batchStart)
              << "ms"
              << " result metadataChanged=" << result.metadataChanged
              << " upserted=" << result.upserted
              << " deleted=" << result.deleted
              << " needsRescan=" << result.needsRescan
              << " unsupported=" << result.unsupported
              << " missingDevice=" << result.missingDevice
              << " missingInode=" << result.missingInode
              << " missingParent=" << result.missingParent
              << " missingEntry=" << result.missingEntry
              << " ignoredUnindexedNamespace=" << result.ignoredUnindexedNamespace
              << " extensionIndexLiveDeltaEntries=" << targetIndex->extensionIndexLiveDeltaEntries
              << " extensionIndexEntries=" << targetIndex->extensionIndexEntryCount
              << "\n";
#endif

    return result;
}

void IndexController::setReadyState(quint32 requestId, bool isReady) {
    bool shouldTrimAllocator = false;

    {
        std::unique_lock lock(indexMutex_);

        const auto existingIndexIdIt = indexIdByRequestId_.find(requestId);
        if (existingIndexIdIt == indexIdByRequestId_.end()) {
            std::cerr << "IndexController: setReadyState: No device index for requestId=" << requestId << "\n";
            return;
        }

        const quint64 existingIndexId = existingIndexIdIt->second;

        const auto existingDeviceIndexIt = indexByIndexId_.find(existingIndexId);
        if (existingDeviceIndexIt == indexByIndexId_.end()) {
            std::cerr << "IndexController: setReadyState: No device index for indexId=" << existingIndexId
                      << " requestId=" << requestId << "\n";
            return;
        }

        DeviceIndex& deviceIndex = *existingDeviceIndexIt->second;

        const bool becameReady = isReady && !deviceIndex.isReady;
        deviceIndex.isReady = isReady;

        if (becameReady) {
            deviceIndex.staleReasons = IndexStaleReason::None;
            deviceIndex.lastIndexedTime = QDateTime::currentSecsSinceEpoch();
            deviceIndex.lastUpdatedTime = deviceIndex.lastIndexedTime;
            deviceIndex.compactDeletedRecordBits();
            deviceIndex.fileRecordNamespaces.shrink_to_fit();
            deviceIndex.namespacedDirectoryFsIndexRecordRefs.shrink_to_fit();
            deviceIndex.namespacedFsIndexRecordRefs.shrink_to_fit();
            shouldTrimAllocator = true;
        }
    }

#if defined(__GLIBC__)
    if (shouldTrimAllocator) {
        ::malloc_trim(0);
    }
#endif
}

bool IndexController::setStaleReasonsByDeviceId(
    const QString& deviceId,
    IndexStaleReason reasons
) {
    if (deviceId.isEmpty()) {
        return false;
    }

    std::unique_lock lock(indexMutex_);

    bool changed = false;

    for (const auto& [indexId, deviceIndex] : indexByIndexId_) {
        Q_UNUSED(indexId);

        if (!deviceIndex || deviceIndex->deviceId != deviceId) {
            continue;
        }

        if (deviceIndex->staleReasons != reasons) {
            deviceIndex->staleReasons = reasons;
            changed = true;
        }
    }

    return changed;
}

bool IndexController::addStaleReasonByDeviceId(
    const QString& deviceId,
    IndexStaleReason reason
) {
    if (deviceId.isEmpty() || reason == IndexStaleReason::None) {
        return false;
    }

    std::unique_lock lock(indexMutex_);

    bool changed = false;

    for (const auto& [indexId, deviceIndex] : indexByIndexId_) {
        Q_UNUSED(indexId);

        if (!deviceIndex || deviceIndex->deviceId != deviceId) {
            continue;
        }

        const IndexStaleReason nextReasons = deviceIndex->staleReasons | reason;
        if (deviceIndex->staleReasons != nextReasons) {
            deviceIndex->staleReasons = nextReasons;
            changed = true;
        }
    }

    return changed;
}

bool IndexController::clearStaleReasonByDeviceId(
    const QString& deviceId,
    IndexStaleReason reason
) {
    if (deviceId.isEmpty() || reason == IndexStaleReason::None) {
        return false;
    }

    using Underlying = std::underlying_type_t<IndexStaleReason>;

    std::unique_lock lock(indexMutex_);

    bool changed = false;

    for (const auto& [indexId, deviceIndex] : indexByIndexId_) {
        Q_UNUSED(indexId);

        if (!deviceIndex || deviceIndex->deviceId != deviceId) {
            continue;
        }

        const auto current = static_cast<Underlying>(deviceIndex->staleReasons);
        const auto mask = static_cast<Underlying>(reason);
        const auto next = static_cast<IndexStaleReason>(current & ~mask);

        if (deviceIndex->staleReasons != next) {
            deviceIndex->staleReasons = next;
            changed = true;
        }
    }

    return changed;
}

bool IndexController::markStaleByDeviceId(const QString& deviceId, bool stale)
{
    return stale
        ? addStaleReasonByDeviceId(deviceId, IndexStaleReason::LiveUpdateFailure)
        : setStaleReasonsByDeviceId(deviceId, IndexStaleReason::None);
}

bool IndexController::markUpdatedByDeviceId(const QString& deviceId, qint64 updateTime)
{
    if (deviceId.isEmpty()) {
        return false;
    }

    if (updateTime <= 0) {
        updateTime = QDateTime::currentSecsSinceEpoch();
    }

    std::unique_lock lock(indexMutex_);

    bool changed = false;

    for (const auto& [indexId, deviceIndex] : indexByIndexId_) {
        Q_UNUSED(indexId);

        if (!deviceIndex || deviceIndex->deviceId != deviceId) {
            continue;
        }

        if (deviceIndex->lastUpdatedTime != updateTime) {
            deviceIndex->lastUpdatedTime = updateTime;
            changed = true;
        }
    }

    return changed;
}

bool IndexController::hasStaleIndexes() const
{
    std::shared_lock lock(indexMutex_);

    for (const auto& [indexId, deviceIndex] : indexByIndexId_) {
        Q_UNUSED(indexId);

        if (deviceIndex &&
            deviceIndex->isReady &&
            hasAnyIndexStaleReason(deviceIndex->staleReasons)) {
            return true;
        }
    }

    return false;
}

QStringList IndexController::staleDeviceIds() const
{
    QStringList out;

    std::shared_lock lock(indexMutex_);

    for (const auto& [indexId, deviceIndex] : indexByIndexId_) {
        Q_UNUSED(indexId);

        if (!deviceIndex ||
            !deviceIndex->isReady ||
            !hasAnyIndexStaleReason(deviceIndex->staleReasons)) {
            continue;
        }

        if (!deviceIndex->deviceId.isEmpty()) {
            out << deviceIndex->deviceId;
        }
    }

    out.removeDuplicates();
    return out;
}

std::optional<IndexController::CoreSnapshot> IndexController::coreSnapshotForDeviceId(
    const QString& deviceId
) const {
    if (deviceId.isEmpty()) {
        return std::nullopt;
    }

    std::shared_lock lock(indexMutex_);

    for (const auto& [indexId, deviceIndexPtr] : indexByIndexId_) {
        Q_UNUSED(indexId);

        if (!deviceIndexPtr || deviceIndexPtr->deviceId != deviceId || !deviceIndexPtr->isReady) {
            continue;
        }

        const DeviceIndex& device = *deviceIndexPtr;

        CoreSnapshot snapshot;
        snapshot.deviceId = device.deviceId;
        snapshot.devNode = device.devNode;
        snapshot.fsType = device.fsType;
        snapshot.label = device.label;
        snapshot.mountPoints = device.mountPoints;
        snapshot.primaryMountPoint = device.primaryMountPoint;
        snapshot.mounts = device.mounts;
        snapshot.mounted = device.mounted;
        snapshot.showOfflineResults = device.showOfflineResults;
        snapshot.lastIndexedTime = device.lastIndexedTime;
        snapshot.lastUpdatedTime = device.lastUpdatedTime;
        snapshot.fileRecords = device.fileRecords;
        snapshot.fileRecordNamespaces = device.fileRecordNamespaces;
        snapshot.stringPool = device.stringPool;
        snapshot.deletedRecordBits = device.deletedRecordBits;

        return snapshot;
    }

    return std::nullopt;
}

bool IndexController::addDeviceFromCoreSnapshot(CoreSnapshot snapshot)
{
    if (snapshot.deviceId.isEmpty() || snapshot.devNode.isEmpty()) {
        return false;
    }

    std::unique_ptr<DeviceIndex> deviceIndex = std::make_unique<DeviceIndex>();

    {
        std::unique_lock lock(indexMutex_);

        for (const auto& [existingIndexId, existingIndex] : indexByIndexId_) {
            if (existingIndex && existingIndex->deviceId == snapshot.deviceId) {
                removeDeviceByIndexIdUnlocked(existingIndexId);
                break;
            }
        }

        const quint64 indexId = nextIndexId_++;

        deviceIndex->indexId = indexId;
        deviceIndex->deviceId = snapshot.deviceId;
        deviceIndex->devNode = snapshot.devNode;
        deviceIndex->fsType = snapshot.fsType;
        deviceIndex->label = snapshot.label;
        deviceIndex->mountPoints = snapshot.mountPoints;
        deviceIndex->primaryMountPoint = snapshot.primaryMountPoint;
        deviceIndex->mounts = snapshot.mounts;
        deviceIndex->mounted = snapshot.mounted;
        deviceIndex->showOfflineResults = snapshot.showOfflineResults;
        deviceIndex->lastIndexedTime = snapshot.lastIndexedTime;
        deviceIndex->lastUpdatedTime = snapshot.lastUpdatedTime;
        deviceIndex->staleReasons = IndexStaleReason::LoadedFromDiskNeedsRefresh;
        deviceIndex->fileRecords = std::move(snapshot.fileRecords);
        deviceIndex->fileRecordNamespaces = std::move(snapshot.fileRecordNamespaces);
        deviceIndex->stringPool = std::move(snapshot.stringPool);
        deviceIndex->deletedRecordBits = std::move(snapshot.deletedRecordBits);
        deviceIndex->recomputeDeletedRecordCount();

        DeviceIndex* raw = deviceIndex.get();
        indexByIndexId_.emplace(indexId, std::move(deviceIndex));

        if (indexId >= indexLookupByIndexId_.size()) {
            indexLookupByIndexId_.resize(static_cast<std::size_t>(indexId) + 1, nullptr);
        }

        indexLookupByIndexId_[static_cast<std::size_t>(indexId)] = raw;
        indexIdByDevNode_[raw->devNode] = indexId;

        raw->buildLowercaseStringPool();
        raw->resolveParentPointers();
        raw->buildTrigramIndexParallel();
        raw->buildBigramIndexParallel();
        raw->buildExtensionIndex();
        raw->isReady = true;
    }

    return true;
}

QString IndexController::memoryStatsText() const
{
    std::shared_lock lock(indexMutex_);

    QString text;
    QTextStream out(&text);

    out << processStatusMemoryText();
    out << '\n';

    out << allocatorMemoryText();
    out << '\n';

    out << "Type sizes:\n";
    out << "  sizeof(FileRecord): " << sizeof(FileRecord) << " bytes\n";
    out << "  sizeof(FileRecordNamespace): " << sizeof(FileRecordNamespace) << " bytes\n";
    out << "  sizeof(indexed namespace id): " << sizeof(quint64) << " bytes\n";
    out << "  sizeof(TrigramEntry): " << sizeof(TrigramEntry) << " bytes\n";
    out << "  sizeof(TrigramRange): " << sizeof(TrigramRange) << " bytes\n";
    out << "  sizeof(RecordHandle): " << sizeof(RecordHandle) << " bytes\n";
    out << "  sizeof(std::vector<uint32_t>): " << sizeof(std::vector<uint32_t>) << " bytes\n";
    out << "  sizeof(FsIndexRecordRef32): "
        << sizeof(DeviceIndex::FsIndexRecordRef32)
        << " bytes\n";
    out << "  sizeof(FsIndexRecordRef64): "
        << sizeof(DeviceIndex::FsIndexRecordRef64)
        << " bytes\n";
    out << "  sizeof(NamespacedFsIndexRecordRef): "
        << sizeof(DeviceIndex::NamespacedFsIndexRecordRef)
        << " bytes\n";
    out << "  sizeof(ParentRecordRef): "
        << sizeof(DeviceIndex::ParentRecordRef)
        << " bytes\n";
    out << "  sizeof(recordsByExtension::value_type): "
        << sizeof(typename decltype(std::declval<DeviceIndex>().recordsByExtension)::value_type)
        << " bytes\n";
    out << '\n';

    out << "IndexController:\n";
    out << "  devices: " << indexByIndexId_.size() << '\n';
    out << "  indexByIndexId buckets: " << indexByIndexId_.bucket_count() << '\n';
    out << "  indexIdByDevNode entries/buckets: "
        << indexIdByDevNode_.size()
        << '/'
        << indexIdByDevNode_.bucket_count()
        << '\n';
    out << "  indexIdByRequestId entries/buckets: "
        << indexIdByRequestId_.size()
        << '/'
        << indexIdByRequestId_.bucket_count()
        << "\n\n";

    quint64 grandVectorBytes = 0;
    quint64 grandApproxHashPayloadBytes = 0;
    quint64 grandApproxHashBucketBytes = 0;
    quint64 grandEstimatedHashNodeOverhead24Bytes = 0;

    std::size_t grandRecords = 0;
    std::size_t grandFileRecordNamespaceEntries = 0;
    std::size_t grandIndexedFsNamespaces = 0;
    std::size_t grandNamespacedDirectoryRefs = 0;
    std::size_t grandNamespacedFsIndexRefs = 0;
    std::size_t grandIndexesWithNamespaceSidecars = 0;
    std::size_t grandIndexesWithInvalidNamespaceSidecars = 0;
    std::size_t grandFlatTrigrams = 0;
    std::size_t grandFlatBigrams = 0;
    std::size_t grandLiveDeltaTrigrams = 0;
    std::size_t grandLiveDeltaBigrams = 0;
    std::size_t grandStringBytes = 0;
    std::size_t grandLowercaseStringBytes = 0;
    std::size_t grandLowercaseNameOffsetEntries = 0;
    std::size_t grandFsIndexStoredRecordRefs = 0;
    std::size_t grandFsIndexFullRecordRefs = 0;
    std::size_t grandFsIndexLiveRecordRefs = 0;
    std::size_t grandFsIndexRecordsOmittedBecauseDeleted = 0;
    std::size_t grandFsIndexLiveRecordsChecked = 0;
    std::size_t grandFsIndexDeletedRecordsSkippedForWidth = 0;
    std::size_t grandFsIndexRecordsRequiringUInt64Refs = 0;
    uint64_t grandMaxFsIndex = 0;
    uint64_t grandMaxParentFsIndex = 0;
    bool grandFsIndexSelectedStorageMatchesLiveRecords = true;
    std::size_t grandExtensionStoredRecordRefs = 0;
    std::size_t maxSearchResultsFromReadySearchableDevices = 0;

    quint64 grandTrigramPostingsCapacityBytes = 0;
    quint64 grandBigramPostingsCapacityBytes = 0;
    quint64 grandRawUint32TrigramPostingBytes = 0;
    quint64 grandRawUint32BigramPostingBytes = 0;

    std::size_t grandCompressedTrigramRangesChecked = 0;
    std::size_t grandCompressedTrigramInvalidOffsets = 0;
    std::size_t grandCompressedTrigramDecodeFailures = 0;
    std::size_t grandCompressedTrigramNonMonotonicLists = 0;
    std::size_t grandCompressedTrigramOutOfRangeRecordRefs = 0;
    std::size_t grandCompressedTrigramTrailingBytesInRanges = 0;

    std::size_t grandLowercaseValidRecords = 0;
    std::size_t grandLowercaseInvalidStringRefs = 0;
    std::size_t grandRecordsWithAsciiUppercase = 0;
    std::size_t grandRecordsWithoutAsciiUppercase = 0;
    std::size_t grandNameBytesWithAsciiUppercase = 0;
    std::size_t grandNameBytesWithoutAsciiUppercase = 0;
    std::size_t grandAsciiUppercaseByteCount = 0;

    for (const auto& [indexId, deviceIndexPtr] : indexByIndexId_) {
        if (!deviceIndexPtr) {
            continue;
        }

        const DeviceIndex& device = *deviceIndexPtr;

        const quint64 fileRecordsBytes = vectorCapacityBytes(device.fileRecords);
        const quint64 fileRecordNamespacesBytes = vectorCapacityBytes(device.fileRecordNamespaces);
        const quint64 indexedFsNamespacesBytes = vectorCapacityBytes(device.indexedFsNamespaces);
        const quint64 stringPoolBytes = vectorCapacityBytes(device.stringPool);
        const quint64 lowercaseStringPoolBytes = vectorCapacityBytes(device.lowercaseStringPool);
        const quint64 lowercaseNameOffsetByRecordBytes =
            vectorCapacityBytes(device.lowercaseNameOffsetByRecord);
        const quint64 deletedBitsBytes = vectorCapacityBytes(device.deletedRecordBits);
        const quint64 trigramRangesBytes = vectorCapacityBytes(device.trigramRanges);
        const quint64 trigramPostingsBytes = vectorCapacityBytes(device.trigramPostings);
        const quint64 bigramRangesBytes = vectorCapacityBytes(device.bigramRanges);
        const quint64 bigramPostingsBytes = vectorCapacityBytes(device.bigramPostings);
        const quint64 liveDeltaFlatIndexBytes = vectorCapacityBytes(device.liveDeltaFlatIndex);
        const quint64 liveDeltaBigramFlatIndexBytes = vectorCapacityBytes(device.liveDeltaBigramFlatIndex);
        const quint64 directoryFsIndexRecordRefs32Bytes =
            vectorCapacityBytes(device.directoryFsIndexRecordRefs32);
        const quint64 directoryFsIndexRecordRefs64Bytes =
            vectorCapacityBytes(device.directoryFsIndexRecordRefs64);
        const quint64 liveDirectoryFsIndexRecordRefs32Bytes =
            vectorCapacityBytes(device.liveDirectoryFsIndexRecordRefs32);
        const quint64 liveDirectoryFsIndexRecordRefs64Bytes =
            vectorCapacityBytes(device.liveDirectoryFsIndexRecordRefs64);
        const quint64 fsIndexRecordRefs32Bytes =
            vectorCapacityBytes(device.fsIndexRecordRefs32);
        const quint64 fsIndexRecordRefs64Bytes =
            vectorCapacityBytes(device.fsIndexRecordRefs64);
        const quint64 liveFsIndexRecordRefs32Bytes =
            vectorCapacityBytes(device.liveFsIndexRecordRefs32);
        const quint64 liveFsIndexRecordRefs64Bytes =
            vectorCapacityBytes(device.liveFsIndexRecordRefs64);
        const quint64 namespacedDirectoryFsIndexRecordRefsBytes =
            vectorCapacityBytes(device.namespacedDirectoryFsIndexRecordRefs);
        const quint64 namespacedFsIndexRecordRefsBytes =
            vectorCapacityBytes(device.namespacedFsIndexRecordRefs);
        const quint64 childRecordOffsetsBytes =
            vectorCapacityBytes(device.childRecordOffsets);
        const quint64 childRecordRefsBytes =
            vectorCapacityBytes(device.childRecordRefs);
        const quint64 liveParentRecordRefsBytes =
            vectorCapacityBytes(device.liveParentRecordRefs);

        const quint64 directoryFsIndexRecordRefsBytes =
            directoryFsIndexRecordRefs32Bytes +
            directoryFsIndexRecordRefs64Bytes;

        const quint64 liveDirectoryFsIndexRecordRefsBytes =
            liveDirectoryFsIndexRecordRefs32Bytes +
            liveDirectoryFsIndexRecordRefs64Bytes;

        const quint64 fsIndexRecordRefsBytes =
            fsIndexRecordRefs32Bytes +
            fsIndexRecordRefs64Bytes;

        const quint64 liveFsIndexRecordRefsBytes =
            liveFsIndexRecordRefs32Bytes +
            liveFsIndexRecordRefs64Bytes;

        const TrigramDistributionStats trigramStats =
            calculateTrigramDistributionStats(
                device.trigramRanges,
                device.trigramPostings
            );

        const TrigramDistributionStats bigramStats =
            calculateTrigramDistributionStats(
                device.bigramRanges,
                device.bigramPostings
            );

        const CompressedTrigramValidationStats trigramValidationStats =
            validateCompressedTrigramIndex(
                device.trigramRanges,
                device.trigramPostings,
                device.fileRecords.size()
            );

        grandTrigramPostingsCapacityBytes += trigramPostingsBytes;
        grandBigramPostingsCapacityBytes += bigramPostingsBytes;
        grandRawUint32TrigramPostingBytes += trigramStats.rawUint32PostingBytes;
        grandRawUint32BigramPostingBytes += bigramStats.rawUint32PostingBytes;

        grandCompressedTrigramRangesChecked += trigramValidationStats.rangesChecked;
        grandCompressedTrigramInvalidOffsets += trigramValidationStats.invalidOffsets;
        grandCompressedTrigramDecodeFailures += trigramValidationStats.decodeFailures;
        grandCompressedTrigramNonMonotonicLists += trigramValidationStats.nonMonotonicLists;
        grandCompressedTrigramOutOfRangeRecordRefs += trigramValidationStats.outOfRangeRecordRefs;
        grandCompressedTrigramTrailingBytesInRanges += trigramValidationStats.trailingBytesInRanges;

        const LowercasePoolOpportunity lowercaseOpportunity =
            calculateLowercasePoolOpportunity(device);

        const quint64 sparseLowercasePoolBytes =
            static_cast<quint64>(lowercaseOpportunity.sparseLowercasePoolBytes());

        const quint64 lowercasePoolOnlySavingBytes =
            lowercaseStringPoolBytes > sparseLowercasePoolBytes
                ? lowercaseStringPoolBytes - sparseLowercasePoolBytes
                : 0;

        const quint64 perRecordUint32MetadataBytes =
            static_cast<quint64>(device.fileRecords.size()) * sizeof(uint32_t);

        const quint64 sparseLowercaseWithPerRecordUint32Bytes =
            sparseLowercasePoolBytes + perRecordUint32MetadataBytes;

        const quint64 lowercaseSavingWithPerRecordUint32Bytes =
            lowercaseStringPoolBytes > sparseLowercaseWithPerRecordUint32Bytes
                ? lowercaseStringPoolBytes - sparseLowercaseWithPerRecordUint32Bytes
                : 0;

        const std::size_t fsIndexStoredRecordRefs =
            device.fsIndexStoredRefCount();

        const std::size_t fsIndexRecordsOmittedBecauseDeleted =
            device.deletedRecordCount;

        const FsIndexKeyWidthStats fsIndexKeyWidthStats =
            calculateFsIndexKeyWidthStats(device);

        quint64 extensionVectorObjectBytes = 0;
        quint64 extensionVectorStorageBytes = 0;
        std::size_t extensionStoredRecordRefs = 0;

        for (const auto& [extension, recordIndices] : device.recordsByExtension) {
            Q_UNUSED(extension);
            extensionVectorObjectBytes += sizeof(recordIndices);
            extensionVectorStorageBytes += vectorCapacityBytes(recordIndices);
            extensionStoredRecordRefs += recordIndices.size();
        }

        const quint64 deviceVectorBytes =
            fileRecordsBytes +
            fileRecordNamespacesBytes +
            indexedFsNamespacesBytes +
            stringPoolBytes +
            lowercaseStringPoolBytes +
            lowercaseNameOffsetByRecordBytes +
            deletedBitsBytes +
            trigramRangesBytes +
            trigramPostingsBytes +
            bigramRangesBytes +
            bigramPostingsBytes +
            liveDeltaFlatIndexBytes +
            liveDeltaBigramFlatIndexBytes +
            directoryFsIndexRecordRefsBytes +
            liveDirectoryFsIndexRecordRefsBytes +
            fsIndexRecordRefsBytes +
            liveFsIndexRecordRefsBytes +
            namespacedDirectoryFsIndexRecordRefsBytes +
            namespacedFsIndexRecordRefsBytes +
            childRecordOffsetsBytes +
            childRecordRefsBytes +
            liveParentRecordRefsBytes +
            vectorCapacityBytes(device.fsIndexLookupScratch) +
            extensionVectorStorageBytes;

        const quint64 deviceApproxHashPayloadBytes =
            approximateUnorderedMapNodePayloadBytes(device.recordsByExtension) +
            extensionVectorObjectBytes;

        const quint64 deviceApproxHashBucketBytes =
            approximateUnorderedMapBucketBytes(device.recordsByExtension);

        const quint64 deviceEstimatedHashNodeOverhead24Bytes =
            estimatedUnorderedMapNodeOverheadBytes(device.recordsByExtension, 24);

        grandVectorBytes += deviceVectorBytes;
        grandApproxHashPayloadBytes += deviceApproxHashPayloadBytes;
        grandApproxHashBucketBytes += deviceApproxHashBucketBytes;
        grandEstimatedHashNodeOverhead24Bytes += deviceEstimatedHashNodeOverhead24Bytes;

        grandRecords += device.fileRecords.size();
        grandFileRecordNamespaceEntries += device.fileRecordNamespaces.size();
        grandIndexedFsNamespaces += device.indexedFsNamespaces.size();
        grandNamespacedDirectoryRefs += device.namespacedDirectoryFsIndexRecordRefs.size();
        grandNamespacedFsIndexRefs += device.namespacedFsIndexRecordRefs.size();

        if (!device.fileRecordNamespaces.empty()) {
            ++grandIndexesWithNamespaceSidecars;

            if (device.fileRecordNamespaces.size() != device.fileRecords.size()) {
                ++grandIndexesWithInvalidNamespaceSidecars;
            }
        }

        grandFlatTrigrams += trigramStats.postingCount;
        grandFlatBigrams += bigramStats.postingCount;
        grandLiveDeltaTrigrams += device.liveDeltaFlatIndex.size();
        grandLiveDeltaBigrams += device.liveDeltaBigramFlatIndex.size();
        grandStringBytes += device.stringPool.size();
        grandLowercaseStringBytes += device.lowercaseStringPool.size();
        grandLowercaseNameOffsetEntries += device.lowercaseNameOffsetByRecord.size();
        grandFsIndexStoredRecordRefs += fsIndexStoredRecordRefs;
        grandFsIndexFullRecordRefs += device.fsIndexFullRefCount();
        grandFsIndexLiveRecordRefs += device.fsIndexLiveRefCount();
        grandFsIndexRecordsOmittedBecauseDeleted += fsIndexRecordsOmittedBecauseDeleted;
        grandFsIndexLiveRecordsChecked += fsIndexKeyWidthStats.liveRecordsChecked;
        grandFsIndexDeletedRecordsSkippedForWidth += fsIndexKeyWidthStats.deletedRecordsSkipped;
        grandFsIndexRecordsRequiringUInt64Refs += fsIndexKeyWidthStats.recordsRequiringUInt64Refs;
        grandMaxFsIndex = std::max<uint64_t>(
            grandMaxFsIndex,
            fsIndexKeyWidthStats.maxFsIndex
        );
        grandMaxParentFsIndex = std::max<uint64_t>(
            grandMaxParentFsIndex,
            fsIndexKeyWidthStats.maxParentFsIndex
        );
        grandFsIndexSelectedStorageMatchesLiveRecords =
            grandFsIndexSelectedStorageMatchesLiveRecords &&
            fsIndexKeyWidthStats.selectedStorageMatchesLiveRecords;
        grandExtensionStoredRecordRefs += extensionStoredRecordRefs;

        grandLowercaseValidRecords += lowercaseOpportunity.validRecords;
        grandLowercaseInvalidStringRefs += lowercaseOpportunity.invalidStringRefs;
        grandRecordsWithAsciiUppercase += lowercaseOpportunity.recordsWithAsciiUppercase;
        grandRecordsWithoutAsciiUppercase += lowercaseOpportunity.recordsWithoutAsciiUppercase;
        grandNameBytesWithAsciiUppercase += lowercaseOpportunity.nameBytesWithAsciiUppercase;
        grandNameBytesWithoutAsciiUppercase += lowercaseOpportunity.nameBytesWithoutAsciiUppercase;
        grandAsciiUppercaseByteCount += lowercaseOpportunity.asciiUppercaseByteCount;

        if (device.isReady && device.isSearchable()) {
            for (uint32_t recordIdx = 0;
                 recordIdx < static_cast<uint32_t>(device.fileRecords.size());
                 ++recordIdx) {
                maxSearchResultsFromReadySearchableDevices +=
                    device.mountedResultMultiplicity(recordIdx);
            }
        }

        out << "Device indexId=" << device.indexId << ":\n";
        out << "  label: " << device.label << '\n';
        out << "  deviceId: " << device.deviceId << '\n';
        out << "  devNode: " << device.devNode << '\n';
        out << "  fsType: " << device.fsType << '\n';
        out << "  ready/searchable/mounted: "
            << (device.isReady ? "true" : "false")
            << '/'
            << (device.isSearchable() ? "true" : "false")
            << '/'
            << (device.mounted ? "true" : "false")
            << '\n';
        out << "  mountPoints: " << device.mountPoints.size() << '\n';
        out << '\n';

        out << "  vectors:\n";
        out << "    fileRecords size/capacity: "
            << device.fileRecords.size()
            << '/'
            << device.fileRecords.capacity()
            << " => "
            << formatBytes(fileRecordsBytes)
            << '\n';
        out << "    fileRecordNamespaces size/capacity: "
            << device.fileRecordNamespaces.size()
            << '/'
            << device.fileRecordNamespaces.capacity()
            << " => "
            << formatBytes(fileRecordNamespacesBytes)
            << '\n';
        out << "      namespace sidecar valid: "
            << (device.fileRecordNamespaces.empty() || device.hasFileRecordNamespaces()
                ? "true"
                : "false")
            << '\n';
        out << "    indexedFsNamespaces size/capacity: "
            << device.indexedFsNamespaces.size()
            << '/'
            << device.indexedFsNamespaces.capacity()
            << " => "
            << formatBytes(indexedFsNamespacesBytes)
            << '\n';
        out << "    stringPool size/capacity: "
            << device.stringPool.size()
            << '/'
            << device.stringPool.capacity()
            << " => "
            << formatBytes(stringPoolBytes)
            << '\n';
        out << "    lowercaseStringPool size/capacity: "
            << device.lowercaseStringPool.size()
            << '/'
            << device.lowercaseStringPool.capacity()
            << " => "
            << formatBytes(lowercaseStringPoolBytes)
            << '\n';
        out << "    lowercaseNameOffsetByRecord size/capacity: "
            << device.lowercaseNameOffsetByRecord.size()
            << '/'
            << device.lowercaseNameOffsetByRecord.capacity()
            << " => "
            << formatBytes(lowercaseNameOffsetByRecordBytes)
            << '\n';
        out << "      sparse lowercase opportunity:\n";
        out << "        valid records measured: "
            << lowercaseOpportunity.validRecords
            << '\n';
        out << "        invalid string refs skipped: "
            << lowercaseOpportunity.invalidStringRefs
            << '\n';
        out << "        records with ASCII uppercase: "
            << lowercaseOpportunity.recordsWithAsciiUppercase
            << '\n';
        out << "        records without ASCII uppercase: "
            << lowercaseOpportunity.recordsWithoutAsciiUppercase
            << '\n';
        out << "        ASCII uppercase bytes: "
            << lowercaseOpportunity.asciiUppercaseByteCount
            << '\n';
        out << "        name bytes needing lowercase copy: "
            << lowercaseOpportunity.nameBytesWithAsciiUppercase
            << " => "
            << formatBytes(static_cast<quint64>(lowercaseOpportunity.nameBytesWithAsciiUppercase))
            << '\n';
        out << "        name bytes reusable from original stringPool: "
            << lowercaseOpportunity.nameBytesWithoutAsciiUppercase
            << " => "
            << formatBytes(static_cast<quint64>(lowercaseOpportunity.nameBytesWithoutAsciiUppercase))
            << '\n';
        out << "        estimated sparse lowercase pool bytes: "
            << formatBytes(sparseLowercasePoolBytes)
            << '\n';
        out << "        estimated saving, pool only: "
            << formatBytes(lowercasePoolOnlySavingBytes)
            << '\n';
        out << "        estimated per-record uint32 metadata: "
            << formatBytes(perRecordUint32MetadataBytes)
            << '\n';
        out << "        estimated saving, pool plus per-record uint32 metadata: "
            << formatBytes(lowercaseSavingWithPerRecordUint32Bytes)
            << '\n';
        out << "    deletedRecordBits words size/capacity: "
            << device.deletedRecordBits.size()
            << '/'
            << device.deletedRecordBits.capacity()
            << " => "
            << formatBytes(deletedBitsBytes)
            << '\n';
        out << "    trigramRanges size/capacity: "
            << device.trigramRanges.size()
            << '/'
            << device.trigramRanges.capacity()
            << " => "
            << formatBytes(trigramRangesBytes)
            << '\n';
        out << "    trigramPostings size/capacity: "
            << device.trigramPostings.size()
            << '/'
            << device.trigramPostings.capacity()
            << " => "
            << formatBytes(trigramPostingsBytes)
            << " compressed bytes\n";
        out << "      trigram posting distribution:\n";
        out << "        unique trigrams/ranges: "
            << trigramStats.rangeCount
            << '\n';
        out << "        decoded posting entries: "
            << trigramStats.postingCount
            << '\n';
        out << "        posting-list size min/p50/p90/p95/p99/max: "
            << trigramStats.minPostingListSize
            << '/'
            << trigramStats.p50PostingListSize
            << '/'
            << trigramStats.p90PostingListSize
            << '/'
            << trigramStats.p95PostingListSize
            << '/'
            << trigramStats.p99PostingListSize
            << '/'
            << trigramStats.maxPostingListSize
            << '\n';
        out << "        posting lists with 1 entry: "
            << trigramStats.postingListsWithOneEntry
            << '\n';
        out << "        posting lists with >=1024 entries: "
            << trigramStats.postingListsWithAtLeast1024Entries
            << '\n';
        out << "        posting lists with >=65536 entries: "
            << trigramStats.postingListsWithAtLeast65536Entries
            << '\n';
        out << "        entries in top 10/top 100 largest posting lists: "
            << trigramStats.top10PostingEntries
            << '/'
            << trigramStats.top100PostingEntries
            << '\n';
        out << "        raw uint32 posting bytes would be: "
            << formatBytes(trigramStats.rawUint32PostingBytes)
            << '\n';
        out << "        compressed posting saving vs raw uint32: "
            << formatBytes(trigramStats.compressedPostingSavingBytes)
            << '\n';
        out << "      compressed trigram validation:\n";
        out << "        ranges checked: "
            << trigramValidationStats.rangesChecked
            << '\n';
        out << "        invalid offsets: "
            << trigramValidationStats.invalidOffsets
            << '\n';
        out << "        decode failures: "
            << trigramValidationStats.decodeFailures
            << '\n';
        out << "        non-monotonic lists: "
            << trigramValidationStats.nonMonotonicLists
            << '\n';
        out << "        out-of-range record refs: "
            << trigramValidationStats.outOfRangeRecordRefs
            << '\n';
        out << "        trailing bytes in ranges: "
            << trigramValidationStats.trailingBytesInRanges
            << '\n';

        out << "    bigramRanges size/capacity: "
            << device.bigramRanges.size()
            << '/'
            << device.bigramRanges.capacity()
            << " => "
            << formatBytes(bigramRangesBytes)
            << '\n';
        out << "    bigramPostings size/capacity: "
            << device.bigramPostings.size()
            << '/'
            << device.bigramPostings.capacity()
            << " => "
            << formatBytes(bigramPostingsBytes)
            << " compressed bytes\n";
        out << "      bigram posting distribution:\n";
        out << "        unique bigrams/ranges: "
            << bigramStats.rangeCount
            << '\n';
        out << "        decoded posting entries: "
            << bigramStats.postingCount
            << '\n';
        out << "        posting-list size min/p50/p90/p95/p99/max: "
            << bigramStats.minPostingListSize
            << '/'
            << bigramStats.p50PostingListSize
            << '/'
            << bigramStats.p90PostingListSize
            << '/'
            << bigramStats.p95PostingListSize
            << '/'
            << bigramStats.p99PostingListSize
            << '/'
            << bigramStats.maxPostingListSize
            << '\n';
        out << "        posting lists with 1 entry: "
            << bigramStats.postingListsWithOneEntry
            << '\n';
        out << "        posting lists with >=1024 entries: "
            << bigramStats.postingListsWithAtLeast1024Entries
            << '\n';
        out << "        posting lists with >=65536 entries: "
            << bigramStats.postingListsWithAtLeast65536Entries
            << '\n';
        out << "        entries in top 10/top 100 largest posting lists: "
            << bigramStats.top10PostingEntries
            << '/'
            << bigramStats.top100PostingEntries
            << '\n';
        out << "        raw uint32 posting bytes would be: "
            << formatBytes(bigramStats.rawUint32PostingBytes)
            << '\n';
        out << "        compressed posting saving vs raw uint32: "
            << formatBytes(bigramStats.compressedPostingSavingBytes)
            << '\n';

        out << "    liveDeltaFlatIndex size/capacity: "
            << device.liveDeltaFlatIndex.size()
            << '/'
            << device.liveDeltaFlatIndex.capacity()
            << " => "
            << formatBytes(liveDeltaFlatIndexBytes)
            << '\n';
        out << "    liveDeltaBigramFlatIndex size/capacity: "
            << device.liveDeltaBigramFlatIndex.size()
            << '/'
            << device.liveDeltaBigramFlatIndex.capacity()
            << " => "
            << formatBytes(liveDeltaBigramFlatIndexBytes)
            << '\n';
        out << '\n';

        out << "  maps:\n";
        out << "    fs-index ref storage: "
            << (device.fsIndexRefStorage == DeviceIndex::FsIndexRefStorage::UInt32
                ? "uint32"
                : "uint64")
            << '\n';

        out << "    directoryFsIndexRecordRefs32 size/capacity: "
            << device.directoryFsIndexRecordRefs32.size()
            << '/'
            << device.directoryFsIndexRecordRefs32.capacity()
            << " => "
            << formatBytes(directoryFsIndexRecordRefs32Bytes)
            << '\n';
        out << "    directoryFsIndexRecordRefs64 size/capacity: "
            << device.directoryFsIndexRecordRefs64.size()
            << '/'
            << device.directoryFsIndexRecordRefs64.capacity()
            << " => "
            << formatBytes(directoryFsIndexRecordRefs64Bytes)
            << '\n';
        out << "    liveDirectoryFsIndexRecordRefs32 size/capacity: "
            << device.liveDirectoryFsIndexRecordRefs32.size()
            << '/'
            << device.liveDirectoryFsIndexRecordRefs32.capacity()
            << " => "
            << formatBytes(liveDirectoryFsIndexRecordRefs32Bytes)
            << '\n';
        out << "    liveDirectoryFsIndexRecordRefs64 size/capacity: "
            << device.liveDirectoryFsIndexRecordRefs64.size()
            << '/'
            << device.liveDirectoryFsIndexRecordRefs64.capacity()
            << " => "
            << formatBytes(liveDirectoryFsIndexRecordRefs64Bytes)
            << '\n';

        out << "    fsIndexRecordRefs32 size/capacity: "
            << device.fsIndexRecordRefs32.size()
            << '/'
            << device.fsIndexRecordRefs32.capacity()
            << " => "
            << formatBytes(fsIndexRecordRefs32Bytes)
            << '\n';
        out << "    fsIndexRecordRefs64 size/capacity: "
            << device.fsIndexRecordRefs64.size()
            << '/'
            << device.fsIndexRecordRefs64.capacity()
            << " => "
            << formatBytes(fsIndexRecordRefs64Bytes)
            << '\n';
        out << "    liveFsIndexRecordRefs32 size/capacity: "
            << device.liveFsIndexRecordRefs32.size()
            << '/'
            << device.liveFsIndexRecordRefs32.capacity()
            << " => "
            << formatBytes(liveFsIndexRecordRefs32Bytes)
            << '\n';
        out << "    liveFsIndexRecordRefs64 size/capacity: "
            << device.liveFsIndexRecordRefs64.size()
            << '/'
            << device.liveFsIndexRecordRefs64.capacity()
            << " => "
            << formatBytes(liveFsIndexRecordRefs64Bytes)
            << '\n';
        out << "    namespacedDirectoryFsIndexRecordRefs size/capacity: "
            << device.namespacedDirectoryFsIndexRecordRefs.size()
            << '/'
            << device.namespacedDirectoryFsIndexRecordRefs.capacity()
            << " => "
            << formatBytes(namespacedDirectoryFsIndexRecordRefsBytes)
            << '\n';
        out << "    namespacedFsIndexRecordRefs size/capacity: "
            << device.namespacedFsIndexRecordRefs.size()
            << '/'
            << device.namespacedFsIndexRecordRefs.capacity()
            << " => "
            << formatBytes(namespacedFsIndexRecordRefsBytes)
            << '\n';
        out << "    childRecordOffsets size/capacity: "
            << device.childRecordOffsets.size()
            << '/'
            << device.childRecordOffsets.capacity()
            << " => "
            << formatBytes(childRecordOffsetsBytes)
            << '\n';
        out << "    childRecordRefs size/capacity: "
            << device.childRecordRefs.size()
            << '/'
            << device.childRecordRefs.capacity()
            << " => "
            << formatBytes(childRecordRefsBytes)
            << '\n';
        out << "    liveParentRecordRefs size/capacity: "
            << device.liveParentRecordRefs.size()
            << '/'
            << device.liveParentRecordRefs.capacity()
            << " => "
            << formatBytes(liveParentRecordRefsBytes)
            << '\n';
        out << "      child index built: "
            << (device.childRecordIndexBuilt ? "true" : "false")
            << '\n';
        out << "      child index live/stale delta entries: "
            << device.childRecordIndexLiveDeltaEntries
            << '\n';
        out << "      full refs: "
            << device.fsIndexFullRefCount()
            << '\n';
        out << "      live refs: "
            << device.fsIndexLiveRefCount()
            << '\n';
        out << "      stored record refs total: "
            << fsIndexStoredRecordRefs
            << '\n';
        out << "      records omitted because deleted: "
            << fsIndexRecordsOmittedBecauseDeleted
            << '\n';
        out << "      key width validation:\n";
        out << "        live records checked: "
            << fsIndexKeyWidthStats.liveRecordsChecked
            << '\n';
        out << "        deleted records skipped: "
            << fsIndexKeyWidthStats.deletedRecordsSkipped
            << '\n';
        out << "        max fsIndex: "
            << fsIndexKeyWidthStats.maxFsIndex
            << '\n';
        out << "        max parentFsIndex: "
            << fsIndexKeyWidthStats.maxParentFsIndex
            << '\n';
        out << "        records requiring uint64 refs: "
            << fsIndexKeyWidthStats.recordsRequiringUInt64Refs
            << '\n';
        out << "        all live refs fit uint32: "
            << (fsIndexKeyWidthStats.allLiveRefsFitUInt32 ? "true" : "false")
            << '\n';
        out << "        selected storage matches live records: "
            << (fsIndexKeyWidthStats.selectedStorageMatchesLiveRecords ? "true" : "false")
            << '\n';
        out << "      lookup scratch size/capacity: "
            << device.fsIndexLookupScratch.size()
            << '/'
            << device.fsIndexLookupScratch.capacity()
            << " => "
            << formatBytes(vectorCapacityBytes(device.fsIndexLookupScratch))
            << '\n';

        out << "    recordsByExtension entries/buckets: "
            << device.recordsByExtension.size()
            << '/'
            << device.recordsByExtension.bucket_count()
            << '\n';
        writeUnorderedMapOverheadEstimate(
            out,
            device.recordsByExtension,
            QStringLiteral("      ")
        );
        out << "      stored record refs: " << extensionStoredRecordRefs << '\n';
        out << "      extensionIndexEntryCount: " << device.extensionIndexEntryCount << '\n';
        out << "      extensionIndexLiveDeltaEntries: " << device.extensionIndexLiveDeltaEntries << '\n';
        out << "      vector object bytes: " << formatBytes(extensionVectorObjectBytes) << '\n';
        out << "      vector storage bytes: " << formatBytes(extensionVectorStorageBytes) << '\n';
        out << '\n';

        out << "  approximate subtotal:\n";
        out << "    vector capacity bytes: " << formatBytes(deviceVectorBytes) << '\n';
        out << "    hash payload bytes, excluding allocator/node overhead: "
            << formatBytes(deviceApproxHashPayloadBytes)
            << '\n';
        out << "    hash bucket bytes: " << formatBytes(deviceApproxHashBucketBytes) << '\n';
        out << "    estimated hash node overhead, assuming 24 bytes per node: "
            << formatBytes(deviceEstimatedHashNodeOverhead24Bytes)
            << '\n';
        out << "    rough accounted subtotal: "
            << formatBytes(deviceVectorBytes + deviceApproxHashPayloadBytes + deviceApproxHashBucketBytes)
            << '\n';
        out << "    rough subtotal including 24-byte/node hash overhead estimate: "
            << formatBytes(
                deviceVectorBytes +
                deviceApproxHashPayloadBytes +
                deviceApproxHashBucketBytes +
                deviceEstimatedHashNodeOverhead24Bytes
            )
            << "\n\n";
    }

    out << "Grand totals:\n";
    out << "  file records: " << grandRecords << '\n';
    out << "  fileRecordNamespace entries: "
        << grandFileRecordNamespaceEntries
        << '\n';
    out << "  indexed filesystem namespaces: "
        << grandIndexedFsNamespaces
        << '\n';
    out << "  indexes with namespace sidecars: "
        << grandIndexesWithNamespaceSidecars
        << '\n';
    out << "  indexes with invalid namespace sidecars: "
        << grandIndexesWithInvalidNamespaceSidecars
        << '\n';
    out << "  namespaced directory fs-index refs: "
        << grandNamespacedDirectoryRefs
        << '\n';
    out << "  namespaced fs-index refs: "
        << grandNamespacedFsIndexRefs
        << '\n';
    out << "  stringPool bytes used: " << grandStringBytes << '\n';
    out << "  lowercaseStringPool bytes used: " << grandLowercaseStringBytes << '\n';
    out << "  lowercaseNameOffsetByRecord entries: "
        << grandLowercaseNameOffsetEntries
        << '\n';
    out << "  trigram posting entries: " << grandFlatTrigrams << '\n';
    out << "  compressed trigram posting capacity bytes: "
        << formatBytes(grandTrigramPostingsCapacityBytes)
        << '\n';
    out << "  raw uint32 trigram posting bytes would be: "
        << formatBytes(grandRawUint32TrigramPostingBytes)
        << '\n';
    out << "  compressed trigram posting saving vs raw uint32: "
        << formatBytes(
            grandRawUint32TrigramPostingBytes > grandTrigramPostingsCapacityBytes
                ? grandRawUint32TrigramPostingBytes - grandTrigramPostingsCapacityBytes
                : 0
        )
        << '\n';
    out << "  compressed trigram validation:\n";
    out << "    ranges checked: "
        << grandCompressedTrigramRangesChecked
        << '\n';
    out << "    invalid offsets: "
        << grandCompressedTrigramInvalidOffsets
        << '\n';
    out << "    decode failures: "
        << grandCompressedTrigramDecodeFailures
        << '\n';
    out << "    non-monotonic lists: "
        << grandCompressedTrigramNonMonotonicLists
        << '\n';
    out << "    out-of-range record refs: "
        << grandCompressedTrigramOutOfRangeRecordRefs
        << '\n';
    out << "    trailing bytes in ranges: "
        << grandCompressedTrigramTrailingBytesInRanges
        << '\n';
    out << "  live delta trigram entries: " << grandLiveDeltaTrigrams << '\n';
    out << "  bigram posting entries: " << grandFlatBigrams << '\n';
    out << "  compressed bigram posting capacity bytes: "
        << formatBytes(grandBigramPostingsCapacityBytes)
        << '\n';
    out << "  raw uint32 bigram posting bytes would be: "
        << formatBytes(grandRawUint32BigramPostingBytes)
        << '\n';
    out << "  compressed bigram posting saving vs raw uint32: "
        << formatBytes(
            grandRawUint32BigramPostingBytes > grandBigramPostingsCapacityBytes
                ? grandRawUint32BigramPostingBytes - grandBigramPostingsCapacityBytes
                : 0
        )
        << '\n';
    out << "  live delta bigram entries: " << grandLiveDeltaBigrams << '\n';
    out << "  fs-index stored record refs: " << grandFsIndexStoredRecordRefs << '\n';
    out << "  fs-index full refs: " << grandFsIndexFullRecordRefs << '\n';
    out << "  fs-index live refs: " << grandFsIndexLiveRecordRefs << '\n';
    out << "  fs-index records omitted because deleted: "
        << grandFsIndexRecordsOmittedBecauseDeleted
        << '\n';
    out << "  fs-index key width validation:\n";
    out << "    live records checked: "
        << grandFsIndexLiveRecordsChecked
        << '\n';
    out << "    deleted records skipped: "
        << grandFsIndexDeletedRecordsSkippedForWidth
        << '\n';
    out << "    max fsIndex: "
        << grandMaxFsIndex
        << '\n';
    out << "    max parentFsIndex: "
        << grandMaxParentFsIndex
        << '\n';
    out << "    records requiring uint64 refs: "
        << grandFsIndexRecordsRequiringUInt64Refs
        << '\n';
    out << "    all live refs fit uint32: "
        << (grandFsIndexRecordsRequiringUInt64Refs == 0 ? "true" : "false")
        << '\n';
    out << "    selected storage matches live records: "
        << (grandFsIndexSelectedStorageMatchesLiveRecords ? "true" : "false")
        << '\n';
    out << "  extension stored record refs: " << grandExtensionStoredRecordRefs << '\n';
    out << "  vector capacity bytes: " << formatBytes(grandVectorBytes) << '\n';
    out << "  hash payload bytes, excluding allocator/node overhead: "
        << formatBytes(grandApproxHashPayloadBytes)
        << '\n';
    out << "  hash bucket bytes: " << formatBytes(grandApproxHashBucketBytes) << '\n';
    out << "  estimated hash node overhead, assuming 24 bytes per node: "
        << formatBytes(grandEstimatedHashNodeOverhead24Bytes)
        << '\n';
    out << "  rough accounted index subtotal: "
        << formatBytes(grandVectorBytes + grandApproxHashPayloadBytes + grandApproxHashBucketBytes)
        << '\n';
    out << "  rough index subtotal including 24-byte/node hash overhead estimate: "
        << formatBytes(
            grandVectorBytes +
            grandApproxHashPayloadBytes +
            grandApproxHashBucketBytes +
            grandEstimatedHashNodeOverhead24Bytes
        )
        << '\n';

    out << '\n';
    out << "  per-record averages:\n";
    out << "    stringPool used bytes per record: "
        << formatBytesPerItem(grandStringBytes, grandRecords)
        << '\n';
    out << "    lowercaseStringPool used bytes per record: "
        << formatBytesPerItem(grandLowercaseStringBytes, grandRecords)
        << '\n';
    out << "    trigram postings per record: ";

    if (grandRecords == 0) {
        out << "n/a\n";
    } else {
        out << QStringLiteral("%1")
            .arg(
                static_cast<double>(grandFlatTrigrams) /
                static_cast<double>(grandRecords),
                0,
                'f',
                2
            )
            << '\n';
    }

    out << "    bigram postings per record: ";

    if (grandRecords == 0) {
        out << "n/a\n";
    } else {
        out << QStringLiteral("%1")
            .arg(
                static_cast<double>(grandFlatBigrams) /
                static_cast<double>(grandRecords),
                0,
                'f',
                2
            )
            << '\n';
    }

    out << "    vector capacity bytes per record: "
        << formatBytesPerItem(grandVectorBytes, grandRecords)
        << '\n';
    out << "    rough accounted index bytes per record: "
        << formatBytesPerItem(
            grandVectorBytes + grandApproxHashPayloadBytes + grandApproxHashBucketBytes,
            grandRecords
        )
        << '\n';
    out << "    rough index bytes per record including 24-byte/node hash overhead estimate: "
        << formatBytesPerItem(
            grandVectorBytes +
            grandApproxHashPayloadBytes +
            grandApproxHashBucketBytes +
            grandEstimatedHashNodeOverhead24Bytes,
            grandRecords
        )
        << '\n';

    const quint64 grandSparseLowercasePoolBytes =
        static_cast<quint64>(grandNameBytesWithAsciiUppercase);

    const quint64 grandLowercasePoolCurrentBytes =
        static_cast<quint64>(grandLowercaseStringBytes);

    const quint64 grandOldFullLowercaseMirrorBytes =
        static_cast<quint64>(
            grandNameBytesWithAsciiUppercase +
            grandNameBytesWithoutAsciiUppercase
        );

    const quint64 grandLowercasePoolOnlySavingBytes =
        grandOldFullLowercaseMirrorBytes > grandLowercasePoolCurrentBytes
            ? grandOldFullLowercaseMirrorBytes - grandLowercasePoolCurrentBytes
            : 0;

    const quint64 grandPerRecordUint32MetadataBytes =
        static_cast<quint64>(grandRecords) * sizeof(uint32_t);

    const quint64 grandSparseLowercaseWithPerRecordUint32Bytes =
        grandLowercasePoolCurrentBytes + grandPerRecordUint32MetadataBytes;

    const quint64 grandLowercaseSavingWithPerRecordUint32Bytes =
        grandOldFullLowercaseMirrorBytes > grandSparseLowercaseWithPerRecordUint32Bytes
            ? grandOldFullLowercaseMirrorBytes - grandSparseLowercaseWithPerRecordUint32Bytes
            : 0;

    out << '\n';
    out << "  sparse lowercase pool opportunity:\n";
    out << "    valid records measured: "
        << grandLowercaseValidRecords
        << '\n';
    out << "    invalid string refs skipped: "
        << grandLowercaseInvalidStringRefs
        << '\n';
    out << "    records with ASCII uppercase: "
        << grandRecordsWithAsciiUppercase
        << '\n';
    out << "    records without ASCII uppercase: "
        << grandRecordsWithoutAsciiUppercase
        << '\n';
    out << "    ASCII uppercase bytes: "
        << grandAsciiUppercaseByteCount
        << '\n';
    out << "    name bytes needing lowercase copy: "
        << grandNameBytesWithAsciiUppercase
        << " => "
        << formatBytes(static_cast<quint64>(grandNameBytesWithAsciiUppercase))
        << '\n';
    out << "    name bytes reusable from original stringPool: "
        << grandNameBytesWithoutAsciiUppercase
        << " => "
        << formatBytes(static_cast<quint64>(grandNameBytesWithoutAsciiUppercase))
        << '\n';
    out << "    current sparse lowercaseStringPool used bytes: "
        << formatBytes(grandLowercasePoolCurrentBytes)
        << '\n';
    out << "    measured name bytes requiring lowercase copies: "
        << formatBytes(grandSparseLowercasePoolBytes)
        << '\n';
    out << "    old full lowercase mirror would have used: "
        << formatBytes(
            static_cast<quint64>(
                grandNameBytesWithAsciiUppercase +
                grandNameBytesWithoutAsciiUppercase
            )
        )
        << '\n';
    out << "    estimated saving vs old full lowercase mirror, pool only: "
        << formatBytes(grandLowercasePoolOnlySavingBytes)
        << '\n';
    out << "    estimated per-record uint32 metadata: "
        << formatBytes(grandPerRecordUint32MetadataBytes)
        << '\n';
    out << "    estimated saving, pool plus per-record uint32 metadata: "
        << formatBytes(grandLowercaseSavingWithPerRecordUint32Bytes)
        << '\n';

    out << '\n';
    out << "  search result handle what-if for ready/searchable indexes:\n";
    out << "    max result handles: " << maxSearchResultsFromReadySearchableDevices << '\n';
    out << "    at current sizeof(RecordHandle) "
        << sizeof(RecordHandle)
        << " bytes: "
        << formatBytes(
            static_cast<quint64>(maxSearchResultsFromReadySearchableDevices) *
            sizeof(RecordHandle)
        )
        << '\n';
    out << "    if handles were 16 bytes: "
        << formatBytes(static_cast<quint64>(maxSearchResultsFromReadySearchableDevices) * 16)
        << " (saving "
        << formatBytes(
            static_cast<quint64>(maxSearchResultsFromReadySearchableDevices) *
            (16 - sizeof(RecordHandle))
        )
        << " at current size)\n";
    out << "    if handles were 12 bytes: "
        << formatBytes(static_cast<quint64>(maxSearchResultsFromReadySearchableDevices) * 12)
        << " (saving "
        << formatBytes(
            sizeof(RecordHandle) < 12
                ? static_cast<quint64>(maxSearchResultsFromReadySearchableDevices) *
                  (12 - sizeof(RecordHandle))
                : 0
        )
        << " at current size)\n";

    return text;
}

std::vector<IndexSummary> IndexController::indexSummaries(bool includeSavedIndexInfo) const
{
    std::vector<IndexSummary> summaries;
    SavedIndexInfoProvider savedIndexInfoProvider;

    {
        std::shared_lock lock(indexMutex_);

        summaries.reserve(indexByIndexId_.size());

        for (const auto& [indexId, deviceIndexPtr] : indexByIndexId_) {
            Q_UNUSED(indexId);

            if (!deviceIndexPtr) {
                continue;
            }

            const DeviceIndex& device = *deviceIndexPtr;
            const qsizetype deletedRecordCount =
                static_cast<qsizetype>(device.deletedRecordCount);

            QString displayName = device.primaryMountPoint.trimmed();

            if (displayName.isEmpty()) {
                displayName = device.label.trimmed();
            }

            if (displayName.isEmpty()) {
                displayName = device.devNode.trimmed();
            }

            if (displayName.isEmpty()) {
                displayName = device.deviceId.trimmed();
            }

            summaries.push_back(IndexSummary{
                .indexId = device.indexId,
                .deviceId = device.deviceId,
                .displayName = displayName,
                .label = device.label,
                .devNode = device.devNode,
                .fsType = device.fsType,
                .primaryMountPoint = device.primaryMountPoint,
                .mountPoints = device.mountPoints,
                .lastIndexedTime = device.lastIndexedTime,
                .lastUpdatedTime = device.lastUpdatedTime,
                .recordCount = static_cast<qsizetype>(device.fileRecords.size()),
                .deletedRecordCount = deletedRecordCount,
                .ready = device.isReady,
                .mounted = device.mounted,
                .searchable = device.isSearchable(),
                .showOfflineResults = device.showOfflineResults,
                .staleReasons = device.staleReasons,
                .stale = hasAnyIndexStaleReason(device.staleReasons),
            });
        }

        if (includeSavedIndexInfo) {
            savedIndexInfoProvider = savedIndexInfoProvider_;
        }
    }

    if (includeSavedIndexInfo && savedIndexInfoProvider) {
        for (IndexSummary& summary : summaries) {
            if (summary.deviceId.isEmpty()) {
                continue;
            }

            const SavedIndexInfo savedInfo = savedIndexInfoProvider(summary.deviceId);

            summary.savedIndexAvailable = savedInfo.available;
            summary.savedIndexSizeBytes = savedInfo.sizeBytes;
            summary.savedIndexModifiedAt = savedInfo.modifiedAt;
        }
    }

    std::ranges::sort(
        summaries,
        [](const IndexSummary& lhs, const IndexSummary& rhs) {
            return lhs.displayName.localeAwareCompare(rhs.displayName) < 0;
        }
    );

    return summaries;
}

bool IndexController::isInodeDirectChildOfParentInode(
    const QString& deviceId,
    quint64 fsNamespace,
    quint64 inode,
    quint64 parentInode,
    quint64 parentFsNamespace
) const {
    if (deviceId.isEmpty() || inode == 0 || parentInode == 0) {
        return false;
    }

    std::shared_lock lock(indexMutex_);

    const DeviceIndex* targetIndex = nullptr;
    for (const auto& [indexId, deviceIndex] : indexByIndexId_) {
        Q_UNUSED(indexId);
        if (deviceIndex && deviceIndex->deviceId == deviceId) {
            targetIndex = deviceIndex.get();
            break;
        }
    }

    if (!targetIndex || !targetIndex->isReady) {
        return false;
    }

    if (targetIndex->hasFileRecordNamespaces()) {
        if (fsNamespace == 0) {
            return false;
        }

        const std::optional<uint32_t> recordIdx =
            targetIndex->recordIdxForNamespacedFsIndex(fsNamespace, inode);

        if (!recordIdx || *recordIdx >= targetIndex->fileRecords.size() ||
            *recordIdx >= targetIndex->fileRecordNamespaces.size()) {
            return false;
        }

        const quint64 expectedParentNs = parentFsNamespace != 0 ? parentFsNamespace : fsNamespace;
        return targetIndex->fileRecords[*recordIdx].parentFsIndex == parentInode &&
               targetIndex->fileRecordNamespaces[*recordIdx].parentFsNamespace == expectedParentNs;
    }

    const std::vector<uint32_t>* recordIndices =
        targetIndex->recordIndicesForFsIndex(inode);

    if (!recordIndices || recordIndices->empty()) {
        return false;
    }

    bool sawLiveRecord = false;
    for (const uint32_t recordIdx : *recordIndices) {
        if (recordIdx >= targetIndex->fileRecords.size() ||
            targetIndex->isDeletedRecord(recordIdx)) {
            continue;
        }

        sawLiveRecord = true;
        if (targetIndex->fileRecords[recordIdx].parentFsIndex != parentInode) {
            return false;
        }
    }

    return sawLiveRecord;
}

bool IndexController::contains(std::string_view haystack, std::string_view needle) {
    if (needle.empty()) {
        return true;
    }

    auto it = std::search(haystack.begin(), haystack.end(), needle.begin(), needle.end(),
        [](char ch1, char ch2) {
            return ch1 == ch2;
        }
    );

    return it != haystack.end();
}

std::string IndexController::normalizeExtensionToken(std::string_view extension)
{
    while (!extension.empty() && extension.front() == '.') {
        extension.remove_prefix(1);
    }

    std::string out;
    out.reserve(extension.size());

    for (const unsigned char c : extension) {
        if (std::isspace(c) || c == ';' || c == ',') {
            continue;
        }

        out.push_back(static_cast<char>(std::tolower(c)));
    }

    return out;
}

std::string_view IndexController::finalExtension(std::string_view lowercaseFileName)
{
    if (lowercaseFileName.empty()) {
        return {};
    }

    const std::size_t dotPos = lowercaseFileName.rfind('.');
    if (dotPos == std::string_view::npos) {
        return {};
    }

    // Treat ".bashrc" as extensionless.
    if (dotPos == 0) {
        return {};
    }

    // Treat "file." as extensionless.
    if (dotPos + 1 >= lowercaseFileName.size()) {
        return {};
    }

    return lowercaseFileName.substr(dotPos + 1);
}

bool IndexController::matchesFileExtensionFilter(
    const FileRecord& record,
    std::string_view lowercaseFileName,
    const ExtensionSet& extensions
) {
    if (extensions.empty()) {
        return true;
    }

    // Extension filters apply to files only. A directory named "Videos.mp4"
    // should not match ext:mp4.
    if ((record.flags & FileRecord_IsDir) != 0) {
        return false;
    }

    const std::string_view extension = finalExtension(lowercaseFileName);
    if (extension.empty()) {
        return false;
    }

    for (const std::string& requestedExtension : extensions) {
        if (requestedExtension.empty()) {
            continue;
        }

        if (!extensionTokenHasCompoundSuffix(requestedExtension)) {
            if (extension == requestedExtension) {
                return true;
            }

            continue;
        }

        const std::string_view indexedExtension =
            indexedExtensionForFilterToken(requestedExtension);

        if (indexedExtension.empty() || extension != indexedExtension) {
            continue;
        }

        // "tar.gz" should match "archive.tar.gz" and "backup.archive.tar.gz",
        // but should not match "archive.gz".
        if (lowercaseFileName.size() <= requestedExtension.size()) {
            continue;
        }

        const std::size_t suffixStart =
            lowercaseFileName.size() - requestedExtension.size();

        if (lowercaseFileName[suffixStart - 1] == '.' &&
            lowercaseFileName.substr(suffixStart) == requestedExtension) {
            return true;
        }
    }

    return false;
}

std::size_t IndexController::maxSearchResultCount() const
{
    std::shared_lock lock(indexMutex_);

    std::size_t total = 0;

    for (const auto& [indexId, indexPtr] : indexByIndexId_) {
        Q_UNUSED(indexId);

        if (!indexPtr || !indexPtr->isReady || !indexPtr->isSearchable()) {
            continue;
        }

        if (indexPtr->mountPoints.isEmpty()) {
            total += indexPtr->fileRecords.size();
            continue;
        }

        const std::size_t mountPointCount = static_cast<std::size_t>(
            std::min<int>(
                indexPtr->mountPoints.size(),
                std::numeric_limits<uint8_t>::max()
            )
        );

        if (!indexPtr->usesNamespaceAwareMountExpansion()) {
            total += indexPtr->fileRecords.size() * mountPointCount;
            continue;
        }

        for (uint32_t recordIdx = 0;
             recordIdx < static_cast<uint32_t>(indexPtr->fileRecords.size());
             ++recordIdx) {
            total += indexPtr->mountedResultMultiplicity(recordIdx);
        }
    }

    return total;
}

quint8 IndexController::fileRecordFlagsFromLiveUpdateOperation(
    const LiveUpdateOperation& operation)
{
    quint8 flags = 0;

    if (operation.isDirectory) {
        flags |= FileRecord_IsDir;
    }

    if (operation.isSymlink) {
        flags |= FileRecord_IsSymlink;
    }

    return flags;
}

void IndexController::updateFileRecordMetadataFromLiveUpdateOperation(
    FileRecord& record,
    const LiveUpdateOperation& operation)
{
    record.size = operation.size;
    record.modificationTime = operation.modificationTime;
    record.flags = fileRecordFlagsFromLiveUpdateOperation(operation);
}

uint32_t IndexController::appendSparseLowercaseName(
    DeviceIndex& deviceIndex,
    std::string_view name)
{
    bool hasAsciiUppercase = false;

    for (const unsigned char c : name) {
        if (c >= 'A' && c <= 'Z') {
            hasAsciiUppercase = true;
            break;
        }
    }

    if (!hasAsciiUppercase) {
        return DeviceIndex::NoLowercaseNameOverride;
    }

    const uint32_t lowercaseOffset =
        static_cast<uint32_t>(deviceIndex.lowercaseStringPool.size());

    deviceIndex.lowercaseStringPool.reserve(
        deviceIndex.lowercaseStringPool.size() + name.size()
    );

    for (const unsigned char c : name) {
        deviceIndex.lowercaseStringPool.push_back(
            (c >= 'A' && c <= 'Z')
                ? static_cast<char>(c | 32)
                : static_cast<char>(c)
        );
    }

    return lowercaseOffset;
}

bool IndexController::appendTrigramsForRecord(
    DeviceIndex& deviceIndex,
    uint32_t recordIdx,
    std::vector<TrigramEntry>& targetIndex)
{
    if (recordIdx >= deviceIndex.fileRecords.size()) {
        return false;
    }

    const FileRecord& record = deviceIndex.fileRecords[recordIdx];

    if (record.nameLen < 3) {
        return false;
    }

    const std::string_view name = deviceIndex.lowercaseRecordName(record, recordIdx);

    if (name.size() < 3) {
        return false;
    }

    std::vector<uint32_t> uniqueTrigrams;
    uniqueTrigrams.reserve(name.size() - 2);

    for (std::size_t i = 0; i <= name.size() - 3; ++i) {
        const uint32_t trigram =
            (static_cast<uint32_t>(static_cast<unsigned char>(name[i])) << 16) |
            (static_cast<uint32_t>(static_cast<unsigned char>(name[i + 1])) << 8) |
            static_cast<uint32_t>(static_cast<unsigned char>(name[i + 2]));

        uniqueTrigrams.push_back(trigram);
    }

    std::sort(uniqueTrigrams.begin(), uniqueTrigrams.end());

    uniqueTrigrams.erase(
        std::unique(uniqueTrigrams.begin(), uniqueTrigrams.end()),
        uniqueTrigrams.end()
    );

    if (uniqueTrigrams.empty()) {
        return false;
    }

    targetIndex.reserve(targetIndex.size() + uniqueTrigrams.size());

    for (const uint32_t trigram : uniqueTrigrams) {
        targetIndex.push_back({
            trigram,
            recordIdx
        });
    }

    return true;
}

bool IndexController::appendBigramsForRecord(
    DeviceIndex& deviceIndex,
    uint32_t recordIdx,
    std::vector<BigramEntry>& targetIndex)
{
    if (recordIdx >= deviceIndex.fileRecords.size()) {
        return false;
    }

    const FileRecord& record = deviceIndex.fileRecords[recordIdx];

    if (record.nameLen < 2) {
        return false;
    }

    const std::string_view name = deviceIndex.lowercaseRecordName(record, recordIdx);

    if (name.size() < 2) {
        return false;
    }

    std::vector<uint32_t> uniqueBigrams;
    uniqueBigrams.reserve(name.size() - 1);

    for (std::size_t i = 0; i <= name.size() - 2; ++i) {
        uniqueBigrams.push_back(makeBigram(name, i));
    }

    std::sort(uniqueBigrams.begin(), uniqueBigrams.end());

    uniqueBigrams.erase(
        std::unique(uniqueBigrams.begin(), uniqueBigrams.end()),
        uniqueBigrams.end()
    );

    if (uniqueBigrams.empty()) {
        return false;
    }

    targetIndex.reserve(targetIndex.size() + uniqueBigrams.size());

    for (const uint32_t bigram : uniqueBigrams) {
        targetIndex.push_back({
            bigram,
            recordIdx
        });
    }

    return true;
}

bool IndexController::shouldRebuildTrigramIndexAfterLiveUpdates(const DeviceIndex& deviceIndex)
{
    if (deviceIndex.liveDeltaFlatIndex.empty()) {
        return false;
    }

    static constexpr std::size_t LiveDeltaRebuildMinEntries = 100'000;
    static constexpr std::size_t LiveDeltaRebuildRatioDivisor = 10;

    if (deviceIndex.liveDeltaFlatIndex.size() < LiveDeltaRebuildMinEntries) {
        return false;
    }

    const std::size_t mainPostingCount =
        totalDecodedTrigramPostingCount(deviceIndex.trigramRanges);

    if (mainPostingCount == 0) {
        return true;
    }

    return deviceIndex.liveDeltaFlatIndex.size() >=
           mainPostingCount / LiveDeltaRebuildRatioDivisor;
}

bool IndexController::shouldRebuildBigramIndexAfterLiveUpdates(const DeviceIndex& deviceIndex)
{
    if (deviceIndex.liveDeltaBigramFlatIndex.empty()) {
        return false;
    }

    static constexpr std::size_t LiveDeltaRebuildMinEntries = 100'000;
    static constexpr std::size_t LiveDeltaRebuildRatioDivisor = 10;

    if (deviceIndex.liveDeltaBigramFlatIndex.size() < LiveDeltaRebuildMinEntries) {
        return false;
    }

    const std::size_t mainPostingCount =
        totalDecodedTrigramPostingCount(deviceIndex.bigramRanges);

    if (mainPostingCount == 0) {
        return true;
    }

    return deviceIndex.liveDeltaBigramFlatIndex.size() >=
           mainPostingCount / LiveDeltaRebuildRatioDivisor;
}

void IndexController::rebuildTrigramIndexAfterLiveUpdates(DeviceIndex& deviceIndex)
{
#ifdef KERYTHING_ENABLE_LOGGING
    std::cerr << "Rebuilding compact trigram index after live updates"
              << " deviceId=" << deviceIndex.deviceId.toStdString()
              << " ranges=" << deviceIndex.trigramRanges.size()
              << " compressedPostingBytes=" << deviceIndex.trigramPostings.size()
              << " liveDeltaFlatIndex=" << deviceIndex.liveDeltaFlatIndex.size()
              << "\n";
#endif

    std::vector<TrigramEntry> rebuiltIndex;

    std::size_t estimatedTrigrams = 0;
    for (uint32_t recordIdx = 0;
         recordIdx < static_cast<uint32_t>(deviceIndex.fileRecords.size());
         ++recordIdx) {
        if (deviceIndex.isDeletedRecord(recordIdx)) {
            continue;
        }

        const std::string_view name = deviceIndex.lowercaseRecordName(recordIdx);
        if (name.size() >= 3) {
            estimatedTrigrams += name.size() - 2;
        }
    }

    rebuiltIndex.reserve(estimatedTrigrams);

    for (uint32_t recordIdx = 0;
         recordIdx < static_cast<uint32_t>(deviceIndex.fileRecords.size());
         ++recordIdx) {
        if (deviceIndex.isDeletedRecord(recordIdx)) {
            continue;
        }

        appendTrigramsForRecord(deviceIndex, recordIdx, rebuiltIndex);
    }

    static constexpr std::size_t ParallelSortThreshold = 500;

    if (rebuiltIndex.size() >= ParallelSortThreshold) {
        std::sort(
            std::execution::par,
            rebuiltIndex.begin(),
            rebuiltIndex.end()
        );
    } else {
        std::sort(
            rebuiltIndex.begin(),
            rebuiltIndex.end()
        );
    }

    auto last = std::unique(
        rebuiltIndex.begin(),
        rebuiltIndex.end(),
        [](const auto& a, const auto& b) {
            return a.trigram == b.trigram && a.recordIdx == b.recordIdx;
        }
    );

    rebuiltIndex.erase(last, rebuiltIndex.end());

    buildCompactTrigramIndexFromSortedEntries(
        rebuiltIndex,
        deviceIndex.trigramRanges,
        deviceIndex.trigramPostings
    );

    deviceIndex.liveDeltaFlatIndex.clear();

#ifdef KERYTHING_ENABLE_LOGGING
    std::cerr << "Finished rebuilding compact trigram index after live updates"
              << " deviceId=" << deviceIndex.deviceId.toStdString()
              << " ranges=" << deviceIndex.trigramRanges.size()
              << " compressedPostingBytes=" << deviceIndex.trigramPostings.size()
              << "\n";
#endif
}

void IndexController::rebuildBigramIndexAfterLiveUpdates(DeviceIndex& deviceIndex)
{
#ifdef KERYTHING_ENABLE_LOGGING
    std::cerr << "Rebuilding compact bigram index after live updates"
              << " deviceId=" << deviceIndex.deviceId.toStdString()
              << " ranges=" << deviceIndex.bigramRanges.size()
              << " compressedPostingBytes=" << deviceIndex.bigramPostings.size()
              << " liveDeltaBigramFlatIndex=" << deviceIndex.liveDeltaBigramFlatIndex.size()
              << "\n";
#endif

    std::vector<BigramEntry> rebuiltIndex;

    std::size_t estimatedBigrams = 0;
    for (uint32_t recordIdx = 0;
         recordIdx < static_cast<uint32_t>(deviceIndex.fileRecords.size());
         ++recordIdx) {
        if (deviceIndex.isDeletedRecord(recordIdx)) {
            continue;
        }

        const std::string_view name = deviceIndex.lowercaseRecordName(recordIdx);
        if (name.size() >= 2) {
            estimatedBigrams += name.size() - 1;
        }
    }

    rebuiltIndex.reserve(estimatedBigrams);

    for (uint32_t recordIdx = 0;
         recordIdx < static_cast<uint32_t>(deviceIndex.fileRecords.size());
         ++recordIdx) {
        if (deviceIndex.isDeletedRecord(recordIdx)) {
            continue;
        }

        appendBigramsForRecord(deviceIndex, recordIdx, rebuiltIndex);
    }

    static constexpr std::size_t ParallelSortThreshold = 500;

    if (rebuiltIndex.size() >= ParallelSortThreshold) {
        std::sort(
            std::execution::par,
            rebuiltIndex.begin(),
            rebuiltIndex.end()
        );
    } else {
        std::sort(
            rebuiltIndex.begin(),
            rebuiltIndex.end()
        );
    }

    auto last = std::unique(
        rebuiltIndex.begin(),
        rebuiltIndex.end(),
        [](const auto& a, const auto& b) {
            return a.trigram == b.trigram && a.recordIdx == b.recordIdx;
        }
    );

    rebuiltIndex.erase(last, rebuiltIndex.end());

    buildCompactBigramIndexFromSortedEntries(
        rebuiltIndex,
        deviceIndex.bigramRanges,
        deviceIndex.bigramPostings
    );

    deviceIndex.liveDeltaBigramFlatIndex.clear();

#ifdef KERYTHING_ENABLE_LOGGING
    std::cerr << "Finished rebuilding compact bigram index after live updates"
              << " deviceId=" << deviceIndex.deviceId.toStdString()
              << " ranges=" << deviceIndex.bigramRanges.size()
              << " compressedPostingBytes=" << deviceIndex.bigramPostings.size()
              << "\n";
#endif
}

void IndexController::sortLiveUpdateTrigramIndex(DeviceIndex& deviceIndex)
{
    if (deviceIndex.liveDeltaFlatIndex.size() < 2) {
        return;
    }

    static constexpr std::size_t ParallelSortThreshold = 500;

    if (deviceIndex.liveDeltaFlatIndex.size() >= ParallelSortThreshold) {
        std::sort(
            std::execution::par,
            deviceIndex.liveDeltaFlatIndex.begin(),
            deviceIndex.liveDeltaFlatIndex.end()
        );
    } else {
        std::sort(
            deviceIndex.liveDeltaFlatIndex.begin(),
            deviceIndex.liveDeltaFlatIndex.end()
        );
    }

    auto last = std::unique(
        deviceIndex.liveDeltaFlatIndex.begin(),
        deviceIndex.liveDeltaFlatIndex.end(),
        [](const auto& a, const auto& b) {
            return a.trigram == b.trigram && a.recordIdx == b.recordIdx;
        }
    );

    deviceIndex.liveDeltaFlatIndex.erase(last, deviceIndex.liveDeltaFlatIndex.end());
}

void IndexController::sortLiveUpdateBigramIndex(DeviceIndex& deviceIndex)
{
    if (deviceIndex.liveDeltaBigramFlatIndex.size() < 2) {
        return;
    }

    static constexpr std::size_t ParallelSortThreshold = 500;

    if (deviceIndex.liveDeltaBigramFlatIndex.size() >= ParallelSortThreshold) {
        std::sort(
            std::execution::par,
            deviceIndex.liveDeltaBigramFlatIndex.begin(),
            deviceIndex.liveDeltaBigramFlatIndex.end()
        );
    } else {
        std::sort(
            deviceIndex.liveDeltaBigramFlatIndex.begin(),
            deviceIndex.liveDeltaBigramFlatIndex.end()
        );
    }

    auto last = std::unique(
        deviceIndex.liveDeltaBigramFlatIndex.begin(),
        deviceIndex.liveDeltaBigramFlatIndex.end(),
        [](const auto& a, const auto& b) {
            return a.trigram == b.trigram && a.recordIdx == b.recordIdx;
        }
    );

    deviceIndex.liveDeltaBigramFlatIndex.erase(
        last,
        deviceIndex.liveDeltaBigramFlatIndex.end()
    );
}

void IndexController::addRecordToExtensionIndexIfApplicable(
    DeviceIndex& deviceIndex,
    uint32_t recordIdx)
{
    if (deviceIndex.addRecordToExtensionIndex(recordIdx)) {
        ++deviceIndex.extensionIndexLiveDeltaEntries;
    }
}

bool IndexController::shouldRebuildExtensionIndexAfterLiveUpdates(const DeviceIndex& deviceIndex)
{
    if (deviceIndex.extensionIndexLiveDeltaEntries == 0) {
        return false;
    }

    static constexpr std::size_t ExtensionDeltaRebuildMinEntries = 25'000;
    static constexpr std::size_t ExtensionDeltaRebuildRatioDivisor = 5;

    if (deviceIndex.extensionIndexLiveDeltaEntries < ExtensionDeltaRebuildMinEntries) {
        return false;
    }

    const std::size_t indexedEntries = deviceIndex.extensionIndexEntryCount;

    if (indexedEntries == 0) {
        return true;
    }

    return deviceIndex.extensionIndexLiveDeltaEntries >=
           indexedEntries / ExtensionDeltaRebuildRatioDivisor;
}

void IndexController::rebuildExtensionIndexAfterLiveUpdates(DeviceIndex& deviceIndex)
{
#ifdef KERYTHING_ENABLE_LOGGING
    std::cerr << "Rebuilding extension index after live updates"
              << " deviceId=" << deviceIndex.deviceId.toStdString()
              << " extensions=" << deviceIndex.recordsByExtension.size()
              << " indexedEntries=" << deviceIndex.extensionIndexEntryCount
              << " liveDeltaEntries=" << deviceIndex.extensionIndexLiveDeltaEntries
              << "\n";
#endif

    deviceIndex.buildExtensionIndex();

#ifdef KERYTHING_ENABLE_LOGGING
    std::cerr << "Finished rebuilding extension index after live updates"
              << " deviceId=" << deviceIndex.deviceId.toStdString()
              << " extensions=" << deviceIndex.recordsByExtension.size()
              << " indexedEntries=" << deviceIndex.extensionIndexEntryCount
              << "\n";
#endif
}

void IndexController::sortLiveDirectoryFsIndexRecordRefs(DeviceIndex& deviceIndex)
{
    if (deviceIndex.fsIndexRefStorage == DeviceIndex::FsIndexRefStorage::UInt32) {
        if (deviceIndex.liveDirectoryFsIndexRecordRefs32.size() < 2) {
            return;
        }

        DeviceIndex::sortAndDeduplicateFsIndexRecordRefs(
            deviceIndex.liveDirectoryFsIndexRecordRefs32
        );
        return;
    }

    if (deviceIndex.liveDirectoryFsIndexRecordRefs64.size() < 2) {
        return;
    }

    DeviceIndex::sortAndDeduplicateFsIndexRecordRefs(
        deviceIndex.liveDirectoryFsIndexRecordRefs64
    );
}

void IndexController::sortLiveFsIndexRecordRefs(DeviceIndex& deviceIndex)
{
    if (deviceIndex.fsIndexRefStorage == DeviceIndex::FsIndexRefStorage::UInt32) {
        if (deviceIndex.liveFsIndexRecordRefs32.size() < 2) {
            return;
        }

        DeviceIndex::sortAndDeduplicateFsIndexRecordRefs(
            deviceIndex.liveFsIndexRecordRefs32
        );
        return;
    }

    if (deviceIndex.liveFsIndexRecordRefs64.size() < 2) {
        return;
    }

    DeviceIndex::sortAndDeduplicateFsIndexRecordRefs(
        deviceIndex.liveFsIndexRecordRefs64
    );
}

bool IndexController::shouldRebuildFsIndexAfterLiveUpdates(const DeviceIndex& deviceIndex)
{
    const std::size_t liveRefCount = deviceIndex.fsIndexLiveRefCount();

    if (liveRefCount == 0) {
        return false;
    }

    static constexpr std::size_t LiveFsIndexRebuildMinEntries = 25'000;
    static constexpr std::size_t LiveFsIndexRebuildRatioDivisor = 10;

    if (liveRefCount < LiveFsIndexRebuildMinEntries) {
        return false;
    }

    const std::size_t fullRefCount = deviceIndex.fsIndexFullRefCount();

    if (fullRefCount == 0) {
        return true;
    }

    return liveRefCount >= fullRefCount / LiveFsIndexRebuildRatioDivisor;
}

void IndexController::rebuildFsIndexAfterLiveUpdates(DeviceIndex& deviceIndex)
{
#ifdef KERYTHING_ENABLE_LOGGING
    std::cerr << "Rebuilding fs-index refs after live updates"
              << " deviceId=" << deviceIndex.deviceId.toStdString()
              << " storage="
              << (deviceIndex.fsIndexRefStorage == DeviceIndex::FsIndexRefStorage::UInt32
                  ? "uint32"
                  : "uint64")
              << " refs=" << deviceIndex.fsIndexFullRefCount()
              << " liveRefs=" << deviceIndex.fsIndexLiveRefCount()
              << "\n";
#endif

    deviceIndex.rebuildFsIndexMaps();

#ifdef KERYTHING_ENABLE_LOGGING
    std::cerr << "Finished rebuilding fs-index refs after live updates"
              << " deviceId=" << deviceIndex.deviceId.toStdString()
              << " storage="
              << (deviceIndex.fsIndexRefStorage == DeviceIndex::FsIndexRefStorage::UInt32
                  ? "uint32"
                  : "uint64")
              << " refs=" << deviceIndex.fsIndexFullRefCount()
              << " liveRefs=" << deviceIndex.fsIndexLiveRefCount()
              << "\n";
#endif
}

bool IndexController::appendRecordFromLiveUpdateOperation(
    DeviceIndex& deviceIndex,
    const LiveUpdateOperation& operation)
{
    const auto appendStart = Clock::now();

    const std::size_t oldFileRecordCapacity = deviceIndex.fileRecords.capacity();
    const std::size_t oldStringPoolCapacity = deviceIndex.stringPool.capacity();
    const std::size_t oldLowercaseStringPoolCapacity = deviceIndex.lowercaseStringPool.capacity();
    const std::size_t oldLowercaseNameOffsetCapacity = deviceIndex.lowercaseNameOffsetByRecord.capacity();
    const std::size_t oldDeletedBitsCapacity = deviceIndex.deletedRecordBits.capacity();
    const std::size_t oldLiveDeltaCapacity = deviceIndex.liveDeltaFlatIndex.capacity();
    const std::size_t oldLiveFsIndexCapacity =
        deviceIndex.fsIndexRefStorage == DeviceIndex::FsIndexRefStorage::UInt32
            ? deviceIndex.liveFsIndexRecordRefs32.capacity()
            : deviceIndex.liveFsIndexRecordRefs64.capacity();

    if (operation.inode == 0 || operation.name.isEmpty()) {
        return false;
    }

    if (operation.parentInode == 0) {
        return false;
    }

    const bool useNamespaces = deviceIndex.hasFileRecordNamespaces();

    if (useNamespaces &&
        (operation.fsNamespace == 0 || operation.parentFsNamespace == 0)) {
        return false;
    }

    deviceIndex.ensureFsIndexRefStorageCanStore(
        operation.inode,
        operation.parentInode
    );

    const QByteArray nameUtf8 = operation.name.toUtf8();
    if (nameUtf8.isEmpty()) {
        return false;
    }

    const uint32_t recordIdx = static_cast<uint32_t>(deviceIndex.fileRecords.size());
    const uint32_t nameOffset = static_cast<uint32_t>(deviceIndex.stringPool.size());
    const uint32_t nameLen = static_cast<uint32_t>(nameUtf8.size());

    FileRecord record{};
    record.fsIndex = operation.inode;
    record.parentFsIndex = operation.parentInode;
    record.parentRecordIdx = 0xFFFFFFFF;
    record.size = operation.size;
    record.modificationTime = operation.modificationTime;
    record.nameOffset = nameOffset;
    record.nameLen = nameLen;
    record.flags = fileRecordFlagsFromLiveUpdateOperation(operation);

    const bool isRootSelfParent =
        operation.inode == operation.parentInode &&
        (!useNamespaces || operation.fsNamespace == operation.parentFsNamespace);

    if (!isRootSelfParent) {
        const std::optional<uint32_t> parentRecordIdx =
            useNamespaces
                ? deviceIndex.directoryRecordIdxForNamespacedFsIndex(
                    operation.parentFsNamespace,
                    operation.parentInode
                )
                : deviceIndex.directoryRecordIdxForFsIndex(operation.parentInode);

        if (parentRecordIdx) {
            record.parentRecordIdx = *parentRecordIdx;
        }
    }

    deviceIndex.stringPool.insert(
        deviceIndex.stringPool.end(),
        nameUtf8.begin(),
        nameUtf8.end()
    );

    const std::string_view nameView(
        nameUtf8.constData(),
        static_cast<std::size_t>(nameUtf8.size())
    );

    const uint32_t lowercaseNameOffset =
        appendSparseLowercaseName(deviceIndex, nameView);

    deviceIndex.fileRecords.push_back(record);

    if (useNamespaces) {
        deviceIndex.fileRecordNamespaces.push_back({
            operation.fsNamespace,
            operation.parentFsNamespace
        });

        deviceIndex.addIndexedFsNamespaceIfMissing(operation.fsNamespace);
        deviceIndex.addIndexedFsNamespaceIfMissing(operation.parentFsNamespace);
    }

    deviceIndex.lowercaseNameOffsetByRecord.push_back(lowercaseNameOffset);
    deviceIndex.resizeDeletedRecordBitsForRecordCount(deviceIndex.fileRecords.size());

    deviceIndex.addLiveParentRecordRef(record.parentRecordIdx, recordIdx);

    if (deviceIndex.fsIndexRefStorage == DeviceIndex::FsIndexRefStorage::UInt32) {
        deviceIndex.liveFsIndexRecordRefs32.push_back({
            static_cast<uint32_t>(record.fsIndex),
            recordIdx
        });

        if ((record.flags & FileRecord_IsDir) != 0) {
            deviceIndex.liveDirectoryFsIndexRecordRefs32.push_back({
                static_cast<uint32_t>(record.fsIndex),
                recordIdx
            });
        }
    } else {
        deviceIndex.liveFsIndexRecordRefs64.push_back({
            record.fsIndex,
            recordIdx
        });

        if ((record.flags & FileRecord_IsDir) != 0) {
            deviceIndex.liveDirectoryFsIndexRecordRefs64.push_back({
                record.fsIndex,
                recordIdx
            });
        }
    }

    if (useNamespaces) {
        deviceIndex.namespacedFsIndexRecordRefs.push_back({
            operation.fsNamespace,
            operation.inode,
            recordIdx
        });

        if ((record.flags & FileRecord_IsDir) != 0) {
            deviceIndex.namespacedDirectoryFsIndexRecordRefs.push_back({
                operation.fsNamespace,
                operation.inode,
                recordIdx
            });
        }
    }

    appendTrigramsForRecord(deviceIndex, recordIdx, deviceIndex.liveDeltaFlatIndex);
    appendBigramsForRecord(deviceIndex, recordIdx, deviceIndex.liveDeltaBigramFlatIndex);
    addRecordToExtensionIndexIfApplicable(deviceIndex, recordIdx);

    const qint64 elapsedMs = elapsedMsSince(appendStart);

#ifdef KERYTHING_ENABLE_LOGGING
    const std::size_t newLiveFsIndexCapacity =
            deviceIndex.fsIndexRefStorage == DeviceIndex::FsIndexRefStorage::UInt32
                ? deviceIndex.liveFsIndexRecordRefs32.capacity()
                : deviceIndex.liveFsIndexRecordRefs64.capacity();

    if (elapsedMs >= 25 ||
    oldFileRecordCapacity != deviceIndex.fileRecords.capacity() ||
    oldStringPoolCapacity != deviceIndex.stringPool.capacity() ||
    oldLowercaseStringPoolCapacity != deviceIndex.lowercaseStringPool.capacity() ||
    oldLowercaseNameOffsetCapacity != deviceIndex.lowercaseNameOffsetByRecord.capacity() ||
    oldDeletedBitsCapacity != deviceIndex.deletedRecordBits.capacity() ||
    oldLiveDeltaCapacity != deviceIndex.liveDeltaFlatIndex.capacity() ||
    oldLiveFsIndexCapacity != newLiveFsIndexCapacity) {
        std::cerr << "appendRecordFromLiveUpdateOperation"
                  << " name=" << operation.name.toStdString()
                  << " elapsed=" << elapsedMs << "ms"
                  << " fileRecords capacity "
                  << oldFileRecordCapacity
                  << " -> "
                  << deviceIndex.fileRecords.capacity()
                  << " stringPool capacity "
                  << oldStringPoolCapacity
                  << " -> "
                  << deviceIndex.stringPool.capacity()
                  << " lowercaseStringPool capacity "
                  << oldLowercaseStringPoolCapacity
                  << " -> "
                  << deviceIndex.lowercaseStringPool.capacity()
                  << " lowercaseNameOffsetByRecord capacity "
                  << oldLowercaseNameOffsetCapacity
                  << " -> "
                  << deviceIndex.lowercaseNameOffsetByRecord.capacity()
                  << " deletedRecordBits capacity "
                  << oldDeletedBitsCapacity
                  << " -> "
                  << deviceIndex.deletedRecordBits.capacity()
                  << " liveDelta capacity "
                  << oldLiveDeltaCapacity
                  << " -> "
                  << deviceIndex.liveDeltaFlatIndex.capacity()
                  << " liveFsIndex capacity "
                  << oldLiveFsIndexCapacity
                  << " -> "
                  << newLiveFsIndexCapacity
                  << "\n";
    }
#endif

    return true;
}

std::optional<uint32_t> IndexController::findLiveEntryRecord(
    const DeviceIndex& deviceIndex,
    quint64 parentInode,
    const QByteArray& nameUtf8,
    quint64 inode)
{
    if (parentInode == 0 || nameUtf8.isEmpty()) {
        return std::nullopt;
    }

    const std::string_view name(
        nameUtf8.constData(),
        static_cast<std::size_t>(nameUtf8.size())
    );

    if (inode == 0) {
        if (const std::optional<uint32_t> recordIdx =
                deviceIndex.childRecordIdxForParentFsIndexAndName(
                    0,
                    parentInode,
                    name
                )) {
            return recordIdx;
        }

        return findLiveEntryRecordByParentFsIndexAndNameFallback(
            deviceIndex,
            0,
            parentInode,
            name
        );
    }

    auto matches = [&](uint32_t recordIdx) -> bool {
        if (recordIdx >= deviceIndex.fileRecords.size()) {
            return false;
        }

        if (deviceIndex.isDeletedRecord(recordIdx)) {
            return false;
        }

        const FileRecord& record = deviceIndex.fileRecords[recordIdx];

        if (record.parentFsIndex != parentInode) {
            return false;
        }

        if (inode != 0 && record.fsIndex != inode) {
            return false;
        }

        return deviceIndex.recordName(recordIdx) == name;
    };

    if (inode != 0) {
        const std::vector<uint32_t>* recordIndices =
            deviceIndex.recordIndicesForFsIndex(inode);

        if (!recordIndices) {
            return std::nullopt;
        }

        for (const uint32_t recordIdx : *recordIndices) {
            if (matches(recordIdx)) {
                return recordIdx;
            }
        }

        return std::nullopt;
    }

    for (uint32_t recordIdx = 0;
         recordIdx < static_cast<uint32_t>(deviceIndex.fileRecords.size());
         ++recordIdx) {
        if (matches(recordIdx)) {
            return recordIdx;
        }
    }

    return std::nullopt;
}

std::optional<uint32_t> IndexController::findLiveEntryRecordByParentFsIndexAndNameFallback(
    const DeviceIndex& deviceIndex,
    quint64 parentFsNamespace,
    quint64 parentInode,
    std::string_view name,
    quint64 fsNamespace,
    quint64 fsIndex
) {
    if (parentInode == 0 || name.empty()) {
        return std::nullopt;
    }

    const bool useNamespaces = deviceIndex.hasFileRecordNamespaces();

    /*
     * Callers reach this helper after a child-index lookup has missed.
     * With a built child index and a resolved parent, that miss is
     * authoritative: the CSR snapshot plus the live delta cover its children.
     *
     * Keep the full-record fallback only for unavailable child indexes or
     * unresolved parents, where records may have no usable parentRecordIdx.
     */
    if (deviceIndex.childRecordIndexBuilt) {
        const std::optional<uint32_t> parentRecordIdx =
            useNamespaces
                ? deviceIndex.directoryRecordIdxForNamespacedFsIndex(
                    parentFsNamespace,
                    parentInode
                )
                : deviceIndex.directoryRecordIdxForFsIndex(parentInode);

        if (parentRecordIdx) {
            return std::nullopt;
        }
    }

    for (uint32_t recordIdx = 0;
         recordIdx < static_cast<uint32_t>(deviceIndex.fileRecords.size());
         ++recordIdx) {
        if (deviceIndex.isDeletedRecord(recordIdx)) {
            continue;
        }

        const FileRecord& record = deviceIndex.fileRecords[recordIdx];

        if (record.parentFsIndex != parentInode) {
            continue;
        }

        if (fsIndex != 0 && record.fsIndex != fsIndex) {
            continue;
        }

        if (useNamespaces) {
            const FileRecordNamespace namespaceEntry =
                deviceIndex.namespaceForRecord(recordIdx);

            if (parentFsNamespace != 0 &&
                namespaceEntry.parentFsNamespace != parentFsNamespace) {
                continue;
            }

            if (fsNamespace != 0 &&
                namespaceEntry.fsNamespace != fsNamespace) {
                continue;
            }
        }

        if (deviceIndex.recordName(recordIdx) == name) {
            return recordIdx;
        }
    }

    return std::nullopt;
}

void IndexController::logChildLookupMissDiagnostic(
    const DeviceIndex& deviceIndex,
    quint64 parentFsNamespace,
    quint64 parentInode,
    std::string_view name,
    uint32_t fallbackRecordIdx
) {
#ifndef KERYTHING_ENABLE_LOGGING
    Q_UNUSED(deviceIndex);
    Q_UNUSED(parentFsNamespace);
    Q_UNUSED(parentInode);
    Q_UNUSED(name);
    Q_UNUSED(fallbackRecordIdx);
#else
    const bool useNamespaces = deviceIndex.hasFileRecordNamespaces();

    const std::optional<uint32_t> resolvedParent =
        useNamespaces
            ? deviceIndex.directoryRecordIdxForNamespacedFsIndex(
                parentFsNamespace,
                parentInode
            )
            : deviceIndex.directoryRecordIdxForFsIndex(parentInode);

    std::cerr << "child lookup miss diagnostic"
              << " deviceId=" << deviceIndex.deviceId.toStdString()
              << " parentFsNamespace=" << parentFsNamespace
              << " parentInode=" << parentInode
              << " name=" << std::string(name)
              << " fallbackRecordIdx=" << fallbackRecordIdx
              << " childRecordIndexBuilt="
              << (deviceIndex.childRecordIndexBuilt ? "true" : "false")
              << " childRecordOffsets=" << deviceIndex.childRecordOffsets.size()
              << " childRecordRefs=" << deviceIndex.childRecordRefs.size()
              << " liveParentRecordRefs=" << deviceIndex.liveParentRecordRefs.size()
              << " resolvedParent="
              << (resolvedParent ? std::to_string(*resolvedParent) : std::string("none"))
              << "\n";

    if (fallbackRecordIdx >= deviceIndex.fileRecords.size()) {
        std::cerr << "child lookup miss diagnostic fallback record out of range\n";
        return;
    }

    const FileRecord& fallbackRecord = deviceIndex.fileRecords[fallbackRecordIdx];

    std::cerr << "child lookup miss diagnostic fallback record"
              << " recordIdx=" << fallbackRecordIdx
              << " fsIndex=" << fallbackRecord.fsIndex
              << " parentFsIndex=" << fallbackRecord.parentFsIndex
              << " parentRecordIdx=" << fallbackRecord.parentRecordIdx
              << " flags=" << static_cast<unsigned>(fallbackRecord.flags)
              << " deleted="
              << (deviceIndex.isDeletedRecord(fallbackRecordIdx) ? "true" : "false")
              << "\n";

    if (useNamespaces) {
        const FileRecordNamespace namespaceEntry =
            deviceIndex.namespaceForRecord(fallbackRecordIdx);

        std::cerr << "child lookup miss diagnostic fallback namespace"
                  << " fsNamespace=" << namespaceEntry.fsNamespace
                  << " parentFsNamespace=" << namespaceEntry.parentFsNamespace
                  << "\n";
    }

    if (fallbackRecord.parentRecordIdx < deviceIndex.fileRecords.size()) {
        const FileRecord& actualParent =
            deviceIndex.fileRecords[fallbackRecord.parentRecordIdx];

        std::cerr << "child lookup miss diagnostic fallback actual parent"
                  << " parentRecordIdx=" << fallbackRecord.parentRecordIdx
                  << " parentFsIndex=" << actualParent.fsIndex
                  << " name=" << std::string(deviceIndex.recordName(fallbackRecord.parentRecordIdx))
                  << " deleted="
                  << (deviceIndex.isDeletedRecord(fallbackRecord.parentRecordIdx) ? "true" : "false")
                  << "\n";
    }

    if (resolvedParent) {
        const FileRecord& resolvedParentRecord =
            deviceIndex.fileRecords[*resolvedParent];

        std::cerr << "child lookup miss diagnostic resolved parent record"
                  << " recordIdx=" << *resolvedParent
                  << " fsIndex=" << resolvedParentRecord.fsIndex
                  << " parentFsIndex=" << resolvedParentRecord.parentFsIndex
                  << " name=" << std::string(deviceIndex.recordName(*resolvedParent))
                  << " deleted="
                  << (deviceIndex.isDeletedRecord(*resolvedParent) ? "true" : "false")
                  << "\n";

        qsizetype childCount = 0;
        bool foundFallbackInChildren = false;

        deviceIndex.forEachChildRecordIdx(
            *resolvedParent,
            [&](uint32_t childRecordIdx) {
                ++childCount;

                if (childRecordIdx == fallbackRecordIdx) {
                    foundFallbackInChildren = true;
                }
            }
        );

        std::cerr << "child lookup miss diagnostic resolved parent children"
                  << " childCount=" << childCount
                  << " foundFallbackInChildren="
                  << (foundFallbackInChildren ? "true" : "false")
                  << "\n";
    }

    qsizetype sameParentFsIndexSameNameRecords = 0;

    for (uint32_t recordIdx = 0;
         recordIdx < static_cast<uint32_t>(deviceIndex.fileRecords.size());
         ++recordIdx) {
        if (deviceIndex.isDeletedRecord(recordIdx)) {
            continue;
        }

        const FileRecord& record = deviceIndex.fileRecords[recordIdx];

        if (record.parentFsIndex != parentInode) {
            continue;
        }

        if (deviceIndex.recordName(recordIdx) != name) {
            continue;
        }

        ++sameParentFsIndexSameNameRecords;

        std::cerr << "child lookup miss diagnostic path-match record"
                  << " recordIdx=" << recordIdx
                  << " fsIndex=" << record.fsIndex
                  << " parentFsIndex=" << record.parentFsIndex
                  << " parentRecordIdx=" << record.parentRecordIdx
                  << " deleted="
                  << (deviceIndex.isDeletedRecord(recordIdx) ? "true" : "false")
                  << "\n";
    }

    std::cerr << "child lookup miss diagnostic path-match count="
              << sameParentFsIndexSameNameRecords
              << "\n";
#endif
}

bool IndexController::updateRecordIdentityFromLiveUpdateOperation(
    DeviceIndex& deviceIndex,
    uint32_t recordIdx,
    uint32_t parentRecordIdx,
    const LiveUpdateOperation& operation)
{
    if (recordIdx >= deviceIndex.fileRecords.size()) {
        return false;
    }

    if (operation.inode == 0 || operation.parentInode == 0 || operation.name.isEmpty()) {
        return false;
    }

    FileRecord& record = deviceIndex.fileRecords[recordIdx];

    if (record.fsIndex != operation.inode) {
        return false;
    }

    const bool useNamespaces = deviceIndex.hasFileRecordNamespaces();

    if (useNamespaces) {
        if (recordIdx >= deviceIndex.fileRecordNamespaces.size()) {
            return false;
        }

        const FileRecordNamespace existingNamespace =
            deviceIndex.fileRecordNamespaces[recordIdx];

        if (existingNamespace.fsNamespace != operation.fsNamespace) {
            return false;
        }
    }

    deviceIndex.ensureFsIndexRefStorageCanStore(
        operation.inode,
        operation.parentInode
    );

    const QByteArray nameUtf8 = operation.name.toUtf8();
    if (nameUtf8.isEmpty()) {
        return false;
    }

    const uint32_t nameOffset = static_cast<uint32_t>(deviceIndex.stringPool.size());
    const uint32_t nameLen = static_cast<uint32_t>(nameUtf8.size());

    deviceIndex.stringPool.insert(
        deviceIndex.stringPool.end(),
        nameUtf8.begin(),
        nameUtf8.end()
    );

    const std::string_view nameView(
        nameUtf8.constData(),
        static_cast<std::size_t>(nameUtf8.size())
    );

    const uint32_t lowercaseNameOffset =
        appendSparseLowercaseName(deviceIndex, nameView);

    if (recordIdx >= deviceIndex.lowercaseNameOffsetByRecord.size()) {
        deviceIndex.lowercaseNameOffsetByRecord.resize(
            deviceIndex.fileRecords.size(),
            DeviceIndex::NoLowercaseNameOverride
        );
    }

    deviceIndex.lowercaseNameOffsetByRecord[recordIdx] =
        lowercaseNameOffset;

    record.parentFsIndex = operation.parentInode;
    record.parentRecordIdx = parentRecordIdx;
    record.nameOffset = nameOffset;
    record.nameLen = nameLen;

    if (useNamespaces) {
        deviceIndex.fileRecordNamespaces[recordIdx] = {
            operation.fsNamespace,
            operation.parentFsNamespace
        };
    }

    updateFileRecordMetadataFromLiveUpdateOperation(record, operation);
    deviceIndex.addLiveParentRecordRef(record.parentRecordIdx, recordIdx);
    appendTrigramsForRecord(deviceIndex, recordIdx, deviceIndex.liveDeltaFlatIndex);
    appendBigramsForRecord(deviceIndex, recordIdx, deviceIndex.liveDeltaBigramFlatIndex);
    addRecordToExtensionIndexIfApplicable(deviceIndex, recordIdx);

    return true;
}

IndexController::UpsertApplyResult IndexController::applyUpsertOperation(
    DeviceIndex& deviceIndex,
    const LiveUpdateOperation& operation)
{
    const auto upsertStart = Clock::now();

    auto logSlowUpsert = [&](const char* outcome) {
        const qint64 elapsedMs = elapsedMsSince(upsertStart);

#ifdef KERYTHING_ENABLE_LOGGING
        if (elapsedMs >= 25) {
            std::cerr << "applyUpsertOperation"
                      << " outcome=" << outcome
                      << " kind=" << liveUpdateOperationKindToString(operation.kind).toStdString()
                      << " name=" << operation.name.toStdString()
                      << " inode=" << operation.inode
                      << " parentInode=" << operation.parentInode
                      << " elapsed=" << elapsedMs
                      << "ms\n";
        }
#endif
    };

    if (operation.kind != LiveUpdateOperationKind::Upsert) {
        logSlowUpsert("not-upsert");
        return UpsertApplyResult::NotUpsert;
    }

    if (operation.inode == 0 || operation.parentInode == 0 || operation.name.isEmpty()) {
        logSlowUpsert("invalid");
        return UpsertApplyResult::Invalid;
    }

    const QByteArray nameUtf8 = operation.name.toUtf8();
    if (nameUtf8.isEmpty()) {
        logSlowUpsert("invalid-empty-name");
        return UpsertApplyResult::Invalid;
    }

    const bool useNamespaces = deviceIndex.hasFileRecordNamespaces();

    /*
     * First match by directory entry identity.
     *
     * For ordinary filesystems this is:
     *
     *   (parent inode, name)
     *
     * For namespace-aware filesystems such as Btrfs this is:
     *
     *   (parent root/subvolume id, parent inode, name)
     *
     * A browser/download manager can replace an existing path by creating a
     * temp file and renaming it over the final path. In that case the visible
     * directory entry is the same, but the object inode can change. Keeping
     * both records live would create duplicate search results with the same
     * path/name.
     */
    std::optional<uint32_t> existingSamePath;

    if (useNamespaces) {
        existingSamePath =
            deviceIndex.findLiveEntryRecordByNamespacedParentAndName(
                operation.parentFsNamespace,
                operation.parentInode,
                std::string_view(
                    nameUtf8.constData(),
                    static_cast<std::size_t>(nameUtf8.size())
                )
            );
    } else {
        existingSamePath =
            findLiveEntryRecord(deviceIndex, operation.parentInode, nameUtf8, 0);
    }

    if (existingSamePath) {
        FileRecord& existingRecord = deviceIndex.fileRecords[*existingSamePath];

        if (existingRecord.fsIndex == operation.inode) {
            if (useNamespaces) {
                const FileRecordNamespace existingNamespace =
                    deviceIndex.namespaceForRecord(*existingSamePath);

                if (existingNamespace.fsNamespace != operation.fsNamespace) {
                    logSlowUpsert("same-path-namespace-mismatch");
                    return UpsertApplyResult::NeedsRescan;
                }
            }

            updateFileRecordMetadataFromLiveUpdateOperation(existingRecord, operation);
            logSlowUpsert("updated-existing");
            return UpsertApplyResult::Applied;
        }

        bool deletedDirectory = false;
        const qsizetype deletedCount =
            deviceIndex.markDeletedRecordTree(*existingSamePath, &deletedDirectory);

        if (deletedCount > 0) {
            deviceIndex.extensionIndexLiveDeltaEntries +=
                static_cast<std::size_t>(deletedCount);
            deviceIndex.childRecordIndexLiveDeltaEntries +=
                static_cast<std::size_t>(deletedCount);
        }

        if (!appendRecordFromLiveUpdateOperation(deviceIndex, operation)) {
            logSlowUpsert("replace-append-invalid");
            return UpsertApplyResult::Invalid;
        }

        logSlowUpsert("replaced-existing-path");

        return deletedDirectory
            ? UpsertApplyResult::AppliedNeedsFsIndexRebuild
            : UpsertApplyResult::Applied;
    }

    /*
     * If the filesystem object already exists but this exact directory-entry
     * identity does not, this is usually a new directory entry for the same
     * object, for example a hard link.
     *
     * For ordinary filesystems, object identity is the inode/MFT id.
     * For namespace-aware filesystems such as Btrfs, object identity is:
     *
     *   (root/subvolume id, inode)
     *
     * Paired renames/moves are handled earlier by DeleteEntry matching a
     * pending Upsert with the same object identity and updating that existing
     * record's directory-entry identity. Reaching this point means this Upsert
     * was not consumed by a matching delete, so appending another FileRecord is
     * the safest representation for hard links and avoids false stale-index
     * warnings.
     */

    /*
     * New non-root entries need their parent directory to exist in the index
     * before we append them, otherwise parentRecordIdx cannot be resolved.
     *
     * For Btrfs and other namespace-aware filesystems, parent lookup uses:
     *
     *   (parent root/subvolume id, parent inode)
     *
     * rather than parent inode alone.
     */
    const bool isRootSelfParent =
        operation.parentInode == operation.inode &&
        (!useNamespaces || operation.parentFsNamespace == operation.fsNamespace);

    if (!isRootSelfParent) {
        const std::optional<uint32_t> parentRecord =
            useNamespaces
                ? deviceIndex.directoryRecordIdxForNamespacedFsIndex(
                    operation.parentFsNamespace,
                    operation.parentInode
                )
                : deviceIndex.directoryRecordIdxForFsIndex(operation.parentInode);

        if (!parentRecord) {
            logSlowUpsert("missing-parent");
            return UpsertApplyResult::MissingParent;
        }
    }

    if (!appendRecordFromLiveUpdateOperation(deviceIndex, operation)) {
        logSlowUpsert("append-invalid");
        return UpsertApplyResult::Invalid;
    }

    logSlowUpsert("appended");

    return useNamespaces
        ? UpsertApplyResult::AppliedNeedsFsIndexRebuild
        : UpsertApplyResult::Applied;
}

IndexController::ParsedSearchQuery IndexController::parseSearchQuery(
    std::string_view query,
    SearchQueryParseMode mode
)
{
    ParsedSearchQuery parsed;

    std::string lowercaseQuery(query);
    std::transform(
        lowercaseQuery.begin(),
        lowercaseQuery.end(),
        lowercaseQuery.begin(),
        [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        }
    );

    auto consumeExtensionList = [&parsed](std::string_view extensionList) {
        const std::size_t estimatedTokenCount =
            1 + static_cast<std::size_t>(
                std::count_if(
                    extensionList.begin(),
                    extensionList.end(),
                    [](char c) {
                        return c == ';' || c == ',';
                    }
                )
            );

        parsed.extensions.reserve(parsed.extensions.size() + estimatedTokenCount);

        std::size_t start = 0;

        while (start <= extensionList.size()) {
            const std::size_t end = extensionList.find_first_of(";,", start);
            const std::string_view token = end == std::string_view::npos
                ? extensionList.substr(start)
                : extensionList.substr(start, end - start);

            std::string normalized = normalizeExtensionToken(token);
            if (!normalized.empty()) {
                parsed.extensions.insert(std::move(normalized));
            }

            if (end == std::string_view::npos) {
                break;
            }

            start = end + 1;
        }
    };

    auto consumeToken = [&](std::string_view token, std::string_view lowercaseToken) {
        if (token.empty()) {
            return;
        }

        if (lowercaseToken.starts_with("ext:")) {
            consumeExtensionList(lowercaseToken.substr(4));
        } else if (lowercaseToken.starts_with("extension:")) {
            consumeExtensionList(lowercaseToken.substr(10));
        } else if (lowercaseToken.starts_with("size:")) {
            ParsedSearchQuery::UInt64Range filter;
            if (parseSizeFilter(lowercaseToken.substr(5), filter)) {
                parsed.sizeFilters.push_back(filter);
            } else {
                parsed.invalidStructuredFilter = true;
            }
        } else if (lowercaseToken.starts_with("modified:")) {
            ParsedSearchQuery::Int64HalfOpenRange filter;
            if (parseModifiedFilter(lowercaseToken.substr(9), filter)) {
                parsed.modifiedTimeFilters.push_back(filter);
            } else {
                parsed.invalidStructuredFilter = true;
            }
        } else if (lowercaseToken.starts_with("datemodified:")) {
            ParsedSearchQuery::Int64HalfOpenRange filter;
            if (parseModifiedFilter(lowercaseToken.substr(13), filter)) {
                parsed.modifiedTimeFilters.push_back(filter);
            } else {
                parsed.invalidStructuredFilter = true;
            }
        } else if (lowercaseToken.starts_with("dm:")) {
            ParsedSearchQuery::Int64HalfOpenRange filter;
            if (parseModifiedFilter(lowercaseToken.substr(3), filter)) {
                parsed.modifiedTimeFilters.push_back(filter);
            } else {
                parsed.invalidStructuredFilter = true;
            }
        } else if (lowercaseToken == "file:" ||
                   lowercaseToken == "files:" ||
                   lowercaseToken == "type:file" ||
                   lowercaseToken == "type:files") {
            parsed.filesOnly = true;
        } else if (lowercaseToken == "folder:" ||
                   lowercaseToken == "folders:" ||
                   lowercaseToken == "type:folder" ||
                   lowercaseToken == "type:folders") {
            parsed.foldersOnly = true;
        } else {
            parsed.keywords.emplace_back(token);
        }
    };

    if (mode == SearchQueryParseMode::Regex) {
        std::size_t start = 0;
        while (start < query.size()) {
            while (start < query.size() &&
                   std::isspace(static_cast<unsigned char>(query[start]))) {
                ++start;
            }

            if (start >= query.size()) {
                break;
            }

            std::size_t end = start;
            while (end < query.size() &&
                   !std::isspace(static_cast<unsigned char>(query[end]))) {
                ++end;
            }

            consumeToken(
                std::string_view(query.data() + start, end - start),
                std::string_view(lowercaseQuery.data() + start, end - start)
            );

            start = end;
        }

        return parsed;
    }

    std::string token;
    std::string lowercaseToken;

    auto flushToken = [&]() {
        consumeToken(token, lowercaseToken);
        token.clear();
        lowercaseToken.clear();
    };

    auto appendByte = [&](char c) {
        token.push_back(c);
        lowercaseToken.push_back(
            static_cast<char>(std::tolower(static_cast<unsigned char>(c)))
        );
    };

    std::size_t pos = 0;

    while (pos < query.size()) {
        const char c = query[pos];

        if (std::isspace(static_cast<unsigned char>(c))) {
            flushToken();

            while (pos < query.size() &&
                   std::isspace(static_cast<unsigned char>(query[pos]))) {
                ++pos;
            }

            continue;
        }

        if (c == '\\') {
            if (pos + 1 < query.size() && query[pos + 1] == '"') {
                appendByte('"');
                pos += 2;
                continue;
            }

            appendByte(c);
            ++pos;
            continue;
        }

        if (c != '"') {
            appendByte(c);
            ++pos;
            continue;
        }

        flushToken();
        ++pos;

        std::string phrase;

        while (pos < query.size()) {
            const char phraseChar = query[pos];

            if (phraseChar == '\\' && pos + 1 < query.size()) {
                const char escaped = query[pos + 1];

                if (escaped == '"' || escaped == '\\') {
                    phrase.push_back(escaped);
                    pos += 2;
                    continue;
                }
            }

            if (phraseChar == '"') {
                ++pos;
                break;
            }

            phrase.push_back(phraseChar);
            ++pos;
        }

        if (!phrase.empty()) {
            parsed.phrases.push_back(std::move(phrase));
        }
    }

    flushToken();

    return parsed;
}

std::vector<IndexController::RecordHandle> IndexController::performTrigramSearch(
    const std::string& query,
    SearchOptions options,
    SearchDiagnostics* diagnostics
) {
    const auto searchStart = Clock::now();

    if (diagnostics) {
        *diagnostics = {};
    }

    qint64 parseAndSetupMs = 0;
    qint64 emptyQueryReserveMs = 0;
    qint64 candidateSourceMs = 0;
    qint64 refinementMs = 0;
    qint64 emptyQueryCollectMs = 0;

    std::size_t debugKeywordCount = 0;
    std::size_t debugResultCount = 0;
    std::size_t debugCandidateCountBeforeRefine = 0;
    std::size_t debugRefinementChecks = 0;
    std::size_t debugDevicesSearched = 0;

    std::shared_lock lock(indexMutex_);

    /*
     * Search pipeline:
     *
     * 1. Parse the query into keyword and non-keyword filters.
     * 2. Build ranked candidate sources from available indexes:
     *      - bigrams for 2-byte keywords,
     *      - trigrams for longer keywords,
     *      - extension buckets when they are estimated to be worthwhile.
     * 3. Intersect candidate sources from smallest estimated source upward.
     * 4. Refine remaining candidates with the full query semantics.
     *
     * The indexed candidate phase is only a prefilter. Correctness comes from
     * refinement, which checks keywords, match-case, whole-word, file/folder
     * filters, extension filters, deleted records, and mount visibility.
     */

    std::vector<RecordHandle> results;

    auto appendResult = [&results](const DeviceIndex& index, uint32_t recordIdx) {
        if (index.indexId > RecordHandle::MaxIndexId) {
            return;
        }

        if (index.isDeletedRecord(recordIdx)) {
            return;
        }

        const auto indexId = static_cast<uint16_t>(index.indexId);
        const auto generation = static_cast<uint8_t>(index.generation);

        if (index.mountPoints.isEmpty()) {
            results.push_back({
                recordIdx,
                indexId,
                generation,
                RecordHandle::NoMountPoint
            });
            return;
        }

        if (!index.usesNamespaceAwareMountExpansion()) {
            const int mountPointCount = std::min<int>(
                index.mountPoints.size(),
                RecordHandle::MaxMountPointIdx + 1
            );

            for (int mountPointIdx = 0; mountPointIdx < mountPointCount; ++mountPointIdx) {
                results.push_back({
                    recordIdx,
                    indexId,
                    generation,
                    static_cast<uint8_t>(mountPointIdx)
                });
            }

            return;
        }

        index.forEachVisibleMountPointForRecord(
            recordIdx,
            [&](int mountPointIdx) {
                results.push_back({
                    recordIdx,
                    indexId,
                    generation,
                    static_cast<uint8_t>(mountPointIdx)
                });
            }
        );
    };

    auto appendAllVisibleResultsNoFilter = [&results](const DeviceIndex& index) {
        if (index.indexId > RecordHandle::MaxIndexId) {
            return;
        }

        const auto indexId = static_cast<uint16_t>(index.indexId);
        const auto generation = static_cast<uint8_t>(index.generation);
        const uint32_t recordCount = static_cast<uint32_t>(index.fileRecords.size());

        if (index.mountPoints.isEmpty()) {
            for (uint32_t recordIdx = 0; recordIdx < recordCount; ++recordIdx) {
                if (index.isDeletedRecord(recordIdx)) {
                    continue;
                }

                results.push_back({
                    recordIdx,
                    indexId,
                    generation,
                    RecordHandle::NoMountPoint
                });
            }

            return;
        }

        if (!index.usesNamespaceAwareMountExpansion()) {
            const int mountPointCount = std::min<int>(
                index.mountPoints.size(),
                RecordHandle::MaxMountPointIdx + 1
            );

            for (uint32_t recordIdx = 0; recordIdx < recordCount; ++recordIdx) {
                if (index.isDeletedRecord(recordIdx)) {
                    continue;
                }

                for (int mountPointIdx = 0; mountPointIdx < mountPointCount; ++mountPointIdx) {
                    results.push_back({
                        recordIdx,
                        indexId,
                        generation,
                        static_cast<uint8_t>(mountPointIdx)
                    });
                }
            }

            return;
        }

        for (uint32_t recordIdx = 0; recordIdx < recordCount; ++recordIdx) {
            if (index.isDeletedRecord(recordIdx)) {
                continue;
            }

            index.forEachVisibleMountPointForRecord(
                recordIdx,
                [&](int mountPointIdx) {
                    results.push_back({
                        recordIdx,
                        indexId,
                        generation,
                        static_cast<uint8_t>(mountPointIdx)
                    });
                }
            );
        }
    };

    if (indexByIndexId_.empty()) {
        return results;
    }

    const auto parseAndSetupStart = Clock::now();

    const ParsedSearchQuery parsedQuery =
        parseSearchQuery(query, SearchQueryParseMode::Normal);
    const std::vector<std::string>& keywords = parsedQuery.keywords;
    const std::vector<std::string>& phrases = parsedQuery.phrases;
    const ExtensionSet& extensionFilter = parsedQuery.extensions;
    const bool hasExtensionFilter = !extensionFilter.empty();
    const bool foldersOnly = parsedQuery.foldersOnly;
    const bool filesOnly = parsedQuery.filesOnly;

    debugKeywordCount = keywords.size() + phrases.size();

    if (parsedQuery.invalidStructuredFilter) {
        return results;
    }

    // No indexed item can be both a file and a folder.
    if (filesOnly && foldersOnly) {
        return results;
    }

    // Extension filters are file-only, so this combination can never match.
    if (foldersOnly && hasExtensionFilter) {
        return results;
    }

    if (diagnostics && hasExtensionFilter) {
        diagnostics->hasExtensionFilter = true;
    }

    std::vector<QueryKeyword> queryKeywords;
    queryKeywords.reserve(keywords.size());

    for (const std::string& keyword : keywords) {
        QueryKeyword queryKeyword;
        queryKeyword.text = keyword;
        queryKeyword.lowercaseText = keyword;

        std::transform(
            queryKeyword.lowercaseText.begin(),
            queryKeyword.lowercaseText.end(),
            queryKeyword.lowercaseText.begin(),
            [](unsigned char c) {
                return static_cast<char>(std::tolower(c));
            }
        );

        queryKeywords.push_back(std::move(queryKeyword));
    }

    std::vector<QueryPhrase> queryPhrases;
    queryPhrases.reserve(phrases.size());

    for (const std::string& phrase : phrases) {
        QueryPhrase queryPhrase;
        queryPhrase.text = phrase;
        queryPhrase.lowercaseText = phrase;

        std::transform(
            queryPhrase.lowercaseText.begin(),
            queryPhrase.lowercaseText.end(),
            queryPhrase.lowercaseText.begin(),
            [](unsigned char c) {
                return static_cast<char>(std::tolower(c));
            }
        );

        queryPhrases.push_back(std::move(queryPhrase));
    }

    parseAndSetupMs = elapsedMsSince(parseAndSetupStart);

    // IF EMPTY: Return everything matching non-trigram filters.
    if (keywords.empty() && phrases.empty()) {
        const auto emptyQueryReserveStart = Clock::now();

        std::size_t totalSize = 0;

        for (const auto& [indexId, indexPtr] : indexByIndexId_) {
            Q_UNUSED(indexId);

            if (!indexPtr || !indexPtr->isReady || !indexPtr->isSearchable()) {
                continue;
            }

            if (hasExtensionFilter) {
                const std::vector<uint32_t> extensionCandidates =
                    collectExtensionCandidates(*indexPtr, extensionFilter);

                if (indexPtr->mountPoints.isEmpty()) {
                    totalSize += extensionCandidates.size();
                } else if (!indexPtr->usesNamespaceAwareMountExpansion()) {
                    const std::size_t mountPointCount = static_cast<std::size_t>(
                        std::min<int>(
                            indexPtr->mountPoints.size(),
                            std::numeric_limits<uint8_t>::max()
                        )
                    );

                    totalSize += extensionCandidates.size() * mountPointCount;
                } else {
                    for (const uint32_t recordIdx : extensionCandidates) {
                        totalSize += indexPtr->mountedResultMultiplicity(recordIdx);
                    }
                }
            } else {
                if (indexPtr->mountPoints.isEmpty()) {
                    totalSize += indexPtr->fileRecords.size();
                } else if (!indexPtr->usesNamespaceAwareMountExpansion()) {
                    const std::size_t mountPointCount = static_cast<std::size_t>(
                        std::min<int>(
                            indexPtr->mountPoints.size(),
                            std::numeric_limits<uint8_t>::max()
                        )
                    );

                    totalSize += indexPtr->fileRecords.size() * mountPointCount;
                } else {
                    for (uint32_t recordIdx = 0;
                         recordIdx < static_cast<uint32_t>(indexPtr->fileRecords.size());
                         ++recordIdx) {
                        totalSize += indexPtr->mountedResultMultiplicity(recordIdx);
                    }
                }
            }
        }

        results.reserve(totalSize);

        emptyQueryReserveMs = elapsedMsSince(emptyQueryReserveStart);

        const auto emptyQueryCollectStart = Clock::now();

        for (const auto& [indexId, indexPtr] : indexByIndexId_) {
            Q_UNUSED(indexId);

            if (!indexPtr || !indexPtr->isReady || !indexPtr->isSearchable()) {
                continue;
            }

            ++debugDevicesSearched;

            if (diagnostics) {
                ++diagnostics->devicesSearched;
            }

            if (!hasExtensionFilter && !foldersOnly && !filesOnly &&
                parsedQuery.sizeFilters.empty() &&
                parsedQuery.modifiedTimeFilters.empty()) {
                appendAllVisibleResultsNoFilter(*indexPtr);
                continue;
            }

            collectRecordsMatchingNonKeywordFilters(
                *indexPtr,
                extensionFilter,
                parsedQuery,
                foldersOnly,
                filesOnly,
                appendResult
            );
        }

        emptyQueryCollectMs = elapsedMsSince(emptyQueryCollectStart);
        debugResultCount = results.size();

        if (diagnostics) {
            diagnostics->resultCount = results.size();
            diagnostics->refinementChecks = debugRefinementChecks;
        }

#ifdef KERYTHING_ENABLE_LOGGING
        const qint64 totalMs = elapsedMsSince(searchStart);
        if (totalMs >= 1) {
            std::cerr << "performTrigramSearch timing"
                      << " query=\"" << query << "\""
                      << " keywords=" << debugKeywordCount
                      << " devices=" << debugDevicesSearched
                      << " results=" << debugResultCount
                      << " total=" << totalMs << "ms"
                      << " parseAndSetup=" << parseAndSetupMs << "ms"
                      << " emptyReserve=" << emptyQueryReserveMs << "ms"
                      << " emptyCollect=" << emptyQueryCollectMs << "ms"
                      << "\n";
        }
#endif

        return results;
    }

    for (const auto& [indexId, indexPtr] : indexByIndexId_) {
        if (!indexPtr || !indexPtr->isReady || !indexPtr->isSearchable()) {
            continue;
        }

        ++debugDevicesSearched;

        if (diagnostics) {
            ++diagnostics->devicesSearched;
        }

        const auto candidateSourceStart = Clock::now();

        /*
         * Candidate filtering via ranked sources.
         *
         * Candidate sources include:
         *   - bigram postings for 2-byte keywords,
         *   - trigram postings for >=3-byte keywords,
         *   - extension index candidates for ext:/extension: filters.
         *
         * Process the smallest useful source first to keep the refinement set
         * small. Extension sources are added only when their estimated cost is
         * low enough; otherwise extension filtering is deferred to refinement.
         * Correctness is unchanged because every result is still checked against
         * the full query before it is returned.
         */
        std::vector<uint32_t> candidates;
        bool firstSource = true;
        bool indexedSourcesUsed = false;
        bool skipDevice = false;

        const std::vector<CandidateSource> candidateSources =
            candidateSourcesForDevice(
                *indexPtr,
                queryKeywords,
                queryPhrases,
                extensionFilter,
                diagnostics
            );

        for (const CandidateSource& source : candidateSources) {
            indexedSourcesUsed = true;

            if (!intersectCandidateSetWithSource(
                    *indexPtr,
                    source,
                    extensionFilter,
                    candidates,
                    firstSource,
                    diagnostics
            )) {
                skipDevice = true;

                if (diagnostics && source.estimatedCount == 0) {
                    ++diagnostics->emptyPostingListSkips;
                }

                break;
            }

            if (candidates.empty()) {
                skipDevice = true;
                break;
            }
        }

        if (skipDevice) {
            candidateSourceMs += elapsedMsSince(candidateSourceStart);
            continue;
        }

        candidateSourceMs += elapsedMsSince(candidateSourceStart);
        debugCandidateCountBeforeRefine += candidates.size();

        if (diagnostics) {
            diagnostics->candidateCountBeforeRefine += candidates.size();
        }

        const auto refinementStart = Clock::now();

        /*
         * Refinement phase.
         *
         * If no indexed candidate source was available for this device, scan
         * either extension candidates or all records. Otherwise, refine only the
         * records that survived candidate-source intersection.
         */
        auto resultCallback = [&](uint32_t recordIdx) {
            ++debugRefinementChecks;

            if (diagnostics) {
                ++diagnostics->refinementChecks;
            }

            if (indexPtr->isDeletedRecord(recordIdx)) {
                return;
            }

            const auto& rec = indexPtr->fileRecords[recordIdx];
            const bool isDirectory = (rec.flags & FileRecord_IsDir) != 0;

            if (foldersOnly && !isDirectory) {
                return;
            }

            if (filesOnly && isDirectory) {
                return;
            }

            if (!recordMatchesStructuredFilters(rec, parsedQuery)) {
                return;
            }

            // Extension filters apply to files only. Reject directories before
            // touching the string pool or scanning the name for a final extension.
            if (hasExtensionFilter && isDirectory) {
                return;
            }

            const std::string_view lowercaseName =
                indexPtr->lowercaseRecordName(rec, recordIdx);

            if (lowercaseName.empty()) {
                return;
            }

            if (hasExtensionFilter &&
                !matchesFileExtensionFilter(rec, lowercaseName, extensionFilter)) {
                return;
            }

            std::string_view name;

            if (options.matchCase) {
                if (rec.nameOffset + rec.nameLen > indexPtr->stringPool.size()) {
                    return;
                }

                name = std::string_view(
                    &indexPtr->stringPool[rec.nameOffset],
                    rec.nameLen
                );
            } else {
                name = lowercaseName;
            }

            for (const auto& queryKeyword : queryKeywords) {
                const std::string& kw = options.matchCase
                    ? queryKeyword.text
                    : queryKeyword.lowercaseText;

                if (!matchesKeyword(name, kw, options)) {
                    return;
                }
            }

            for (const auto& queryPhrase : queryPhrases) {
                const std::string& phrase = options.matchCase
                    ? queryPhrase.text
                    : queryPhrase.lowercaseText;

                if (!matchesPhrase(name, phrase, options)) {
                    return;
                }
            }

            appendResult(*indexPtr, recordIdx);
        };

        if (!indexedSourcesUsed) {
            /*
             * No ranked candidate source was available for this device.
             *
             * This usually means every keyword is shorter than the indexed
             * n-gram widths currently available, for example a one-character
             * query, or that no useful indexed source survived planning. If an
             * extension filter exists but was not added as a ranked source,
             * collect extension candidates here; otherwise scan the device
             * records linearly and let refinement apply the query.
             *
             * Correctness does not depend on whether a filter was used as a
             * candidate source. All query terms, type filters, and extension
             * filters are still checked during refinement.
             */
            if (hasExtensionFilter) {
                const auto extensionCandidates =
                    collectExtensionCandidates(*indexPtr, extensionFilter);

                if (diagnostics) {
                    ++diagnostics->extensionSourcesUsed;
                    diagnostics->extensionSourceDedupCandidateCount += extensionCandidates.size();
                }

                for (const uint32_t recordIdx : extensionCandidates) {
                    resultCallback(recordIdx);
                }
            } else {
                if (diagnostics) {
                    ++diagnostics->linearScanDevices;
                }

                // Last-resort linear scan when no indexed candidate source applies.
                for (uint32_t i = 0; i < static_cast<uint32_t>(indexPtr->fileRecords.size()); ++i) {
                    resultCallback(i);
                }
            }
        } else {
            /*
             * Refine only the records that survived candidate-source intersection.
             * The candidate set may come from bigrams, trigrams, extension buckets,
             * or a combination of those sources.
             */
            for (uint32_t idx : candidates) {
                resultCallback(idx);
            }
        }

        refinementMs += elapsedMsSince(refinementStart);
    }

    debugResultCount = results.size();

    if (diagnostics) {
        diagnostics->resultCount = results.size();
        diagnostics->candidateCountBeforeRefine = debugCandidateCountBeforeRefine;
    }

#ifdef KERYTHING_ENABLE_LOGGING
    const qint64 totalMs = elapsedMsSince(searchStart);
    if (totalMs >= 10) {
        std::cerr << "performTrigramSearch timing"
                  << " query=\"" << query << "\""
                  << " keywords=" << debugKeywordCount
                  << " devices=" << debugDevicesSearched
                  << " candidatesBeforeRefine=" << debugCandidateCountBeforeRefine
                  << " refinementChecks=" << debugRefinementChecks
                  << " results=" << debugResultCount
                  << " total=" << totalMs << "ms"
                  << " parseAndSetup=" << parseAndSetupMs << "ms"
                  << " candidateSource=" << candidateSourceMs << "ms"
                  << " refinement=" << refinementMs << "ms"
                  << "\n";
    }
#endif

    return results;
}

IndexController::RegexSearchResult IndexController::performRegexSearchWithError(
    const std::string& query,
    SearchOptions options,
    SearchDiagnostics* diagnostics
) {
#ifdef KERYTHING_ENABLE_LOGGING
    const auto regexSearchStart = Clock::now();
#endif

    if (diagnostics) {
        *diagnostics = {};
    }

    std::shared_lock lock(indexMutex_);

    RegexSearchResult searchResult;
    std::vector<RecordHandle>& results = searchResult.records;

    const ParsedSearchQuery parsedQuery =
        parseSearchQuery(query, SearchQueryParseMode::Regex);
    const std::vector<std::string>& regexTokens = parsedQuery.keywords;
    const ExtensionSet& extensionFilter = parsedQuery.extensions;
    const bool hasExtensionFilter = !extensionFilter.empty();
    const bool foldersOnly = parsedQuery.foldersOnly;
    const bool filesOnly = parsedQuery.filesOnly;

    if (parsedQuery.invalidStructuredFilter) {
        return searchResult;
    }

    // No indexed item can be both a file and a folder.
    if (filesOnly && foldersOnly) {
        return searchResult;
    }

    // Extension filters are file-only, so this combination can never match.
    if (foldersOnly && hasExtensionFilter) {
        return searchResult;
    }

    auto appendResult = [&results](const DeviceIndex& index, uint32_t recordIdx) {
        if (index.indexId > RecordHandle::MaxIndexId) {
            return;
        }

        if (index.isDeletedRecord(recordIdx)) {
            return;
        }

        const auto indexId = static_cast<uint16_t>(index.indexId);
        const auto generation = static_cast<uint8_t>(index.generation);

        if (index.mountPoints.isEmpty()) {
            results.push_back({
                recordIdx,
                indexId,
                generation,
                RecordHandle::NoMountPoint
            });
            return;
        }

        if (!index.usesNamespaceAwareMountExpansion()) {
            const int mountPointCount = std::min<int>(
                index.mountPoints.size(),
                RecordHandle::MaxMountPointIdx + 1
            );

            for (int mountPointIdx = 0; mountPointIdx < mountPointCount; ++mountPointIdx) {
                results.push_back({
                    recordIdx,
                    indexId,
                    generation,
                    static_cast<uint8_t>(mountPointIdx)
                });
            }

            return;
        }

        index.forEachVisibleMountPointForRecord(
            recordIdx,
            [&](int mountPointIdx) {
                results.push_back({
                    recordIdx,
                    indexId,
                    generation,
                    static_cast<uint8_t>(mountPointIdx)
                });
            }
        );
    };

    if (regexTokens.empty()) {
        for (const auto& [indexId, indexPtr] : indexByIndexId_) {
            Q_UNUSED(indexId);

            if (!indexPtr || !indexPtr->isReady || !indexPtr->isSearchable()) {
                continue;
            }

            collectRecordsMatchingNonKeywordFilters(
                *indexPtr,
                extensionFilter,
                parsedQuery,
                foldersOnly,
                filesOnly,
                appendResult
            );
        }

        return searchResult;
    }

    const std::string regexPattern = regexPatternFromParsedQuery(parsedQuery);

    /*
     * Fast path for the common interactive case where regex mode is enabled but
     * the user has only typed a plain literal fragment so far, e.g. "holiday".
     *
     * Restrict this to a single regex token for now. Regex "foo bar" means a
     * literal space between foo and bar, while normal search would mean
     * "foo AND bar", so routing multi-token regex patterns through normal search
     * would change semantics.
     */
    if (regexTokens.size() == 1) {
        if (const std::optional<std::string> literal =
                plainRegexLiteralText(regexPattern)) {
            SearchOptions literalOptions = options;

            /*
             * Regex search does not apply normal whole-word semantics. Keep the
             * fast path behavior aligned with regex PartialMatch by disabling
             * whole-word refinement here.
             */
            literalOptions.matchWholeWord = false;

            const std::string fastPathQuery =
                searchQueryForPlainRegexLiteralFastPath(
                    parsedQuery,
                    *literal
                );

#ifdef KERYTHING_ENABLE_LOGGING
            std::cerr << "performRegexSearchWithError"
                      << " plain literal fast path"
                      << " query=" << query
                      << " literal=" << *literal
                      << "\n";
#endif

            searchResult.records =
                performTrigramSearch(
                    fastPathQuery,
                    literalOptions,
                    diagnostics
                );

            return searchResult;
        }
    }

    const std::string prefilterPattern = asciiLowercaseCopy(regexPattern);

    re2::RE2 regex(regexPattern, kerythingRegexOptions(options));

    if (!regex.ok()) {
        searchResult.errorText = QString::fromStdString(regex.error());

#ifdef KERYTHING_ENABLE_LOGGING
        std::cerr << "performRegexSearchWithError"
                  << " invalid regex"
                  << " query=" << query
                  << " error=" << regex.error()
                  << " elapsed=" << elapsedMsSince(regexSearchStart)
                  << "ms\n";
#endif

        return searchResult;
    }

    /*
     * Regex prefilters are correctness-sensitive optimizations. They may only
     * restrict candidates using facts that are mandatory for every possible
     * match. If a safe mandatory literal or extension cannot be proven, the
     * corresponding prefilter is omitted and RE2 remains the source of truth
     * during refinement.
     */
    const RegexPrefilterPlan regexPrefilterPlan =
        buildRegexPrefilterPlan(regexPattern, prefilterPattern);

    const EffectiveExtensionFilter effectiveExtensionFilter =
        combineExplicitAndRegexExtensionFilters(
            extensionFilter,
            regexPrefilterPlan.requiredExtensions
        );

    if (foldersOnly && effectiveExtensionFilter.hasFilter()) {
        return searchResult;
    }

    if (effectiveExtensionFilter.impossible) {
        if (diagnostics) {
            diagnostics->hasExtensionFilter = true;
            diagnostics->resultCount = 0;
        }

#ifdef KERYTHING_ENABLE_LOGGING
        std::cerr << "regex search prefilter"
                  << " pattern=" << regexPattern
                  << " impossible extension intersection"
                  << " elapsed=" << elapsedMsSince(regexSearchStart)
                  << "ms\n";
#endif

        return searchResult;
    }

#ifdef KERYTHING_ENABLE_LOGGING
    std::cerr << "regex search prefilter"
              << " pattern=" << regexPattern
              << " requiredLiterals=" << regexPrefilterPlan.requiredLiterals.size()
              << " requiredExtensions="
              << (regexPrefilterPlan.requiredExtensions
                  ? regexPrefilterPlan.requiredExtensions->size()
                  : 0)
              << " effectiveExtensions=" << effectiveExtensionFilter.extensions.size()
              << "\n";
#endif

    for (const auto& [indexId, indexPtr] : indexByIndexId_) {
        Q_UNUSED(indexId);

        if (!indexPtr || !indexPtr->isReady || !indexPtr->isSearchable()) {
            continue;
        }

        if (diagnostics) {
            ++diagnostics->devicesSearched;
        }

        const DeviceIndex& index = *indexPtr;

        std::vector<uint32_t> candidates;
        bool firstSource = true;
        bool indexedSourcesUsed = false;
        bool skipDevice = false;

        const std::vector<RankedRegexSource> rankedSources =
            rankedRegexSourcesForDevice(
                index,
                regexPrefilterPlan,
                effectiveExtensionFilter
            );

        for (const RankedRegexSource& rankedSource : rankedSources) {
            indexedSourcesUsed = true;

            if (!intersectCandidateSetWithRegexSource(
                    index,
                    rankedSource,
                    effectiveExtensionFilter,
                    candidates,
                    firstSource,
                    diagnostics
            )) {
                skipDevice = true;

                if (diagnostics && rankedSource.source.estimatedCount == 0) {
                    ++diagnostics->emptyPostingListSkips;
                }

                break;
            }

            if (candidates.empty()) {
                skipDevice = true;
                break;
            }

            /*
             * Once the candidate set is reasonably small, RE2 refinement is usually
             * cheaper than intersecting more posting lists. This is only a performance
             * heuristic; correctness is unchanged because RE2 still checks every
             * surviving candidate.
             */
            static constexpr std::size_t RegexCandidateEarlyRefineLimit = 50'000;
            if (candidates.size() <= RegexCandidateEarlyRefineLimit) {
                break;
            }
        }

        if (skipDevice) {
            continue;
        }

        auto resultCallback = [&](uint32_t recordIdx) {
            if (diagnostics) {
                ++diagnostics->refinementChecks;
            }

            if (recordIdx >= index.fileRecords.size()) {
                return;
            }

            if (index.isDeletedRecord(recordIdx)) {
                return;
            }

            const FileRecord& rec = index.fileRecords[recordIdx];
            const bool isDirectory = (rec.flags & FileRecord_IsDir) != 0;

            if (foldersOnly && !isDirectory) {
                return;
            }

            if (filesOnly && isDirectory) {
                return;
            }

            if (!recordMatchesStructuredFilters(rec, parsedQuery)) {
                return;
            }

            if (effectiveExtensionFilter.hasFilter() && isDirectory) {
                return;
            }

            const std::string_view lowercaseName =
                index.lowercaseRecordName(rec, recordIdx);

            if (lowercaseName.empty()) {
                return;
            }

            if (effectiveExtensionFilter.hasFilter() &&
                !matchesFileExtensionFilter(
                    rec,
                    lowercaseName,
                    effectiveExtensionFilter.extensions
                )) {
                return;
            }

            if (rec.nameOffset + rec.nameLen > index.stringPool.size()) {
                return;
            }

            const std::string_view name(
                &index.stringPool[rec.nameOffset],
                rec.nameLen
            );

            /*
             * Candidate sources may use only the rarest few grams from each
             * mandatory literal. Before invoking RE2, cheaply verify that the
             * full mandatory literal runs are actually present.
             *
             * For case-insensitive regex searches, check lowercased literals
             * against the lowercased filename. For case-sensitive regex searches,
             * check the original-case literals against the original filename.
             */
            if (options.matchCase) {
                if (!containsAllRequiredRegexLiterals(
                        name,
                        regexPrefilterPlan.caseSensitiveRequiredLiterals
                    )) {
                    return;
                }
            } else {
                if (!containsAllRequiredRegexLiterals(
                        lowercaseName,
                        regexPrefilterPlan.requiredLiterals
                    )) {
                    return;
                }
            }

            const re2::StringPiece input(name.data(), static_cast<int>(name.size()));
            if (!re2::RE2::PartialMatch(input, regex)) {
                return;
            }

            appendResult(index, recordIdx);
        };

        if (indexedSourcesUsed) {
            if (diagnostics) {
                diagnostics->candidateCountBeforeRefine += candidates.size();
            }

            for (const uint32_t recordIdx : candidates) {
                resultCallback(recordIdx);
            }
            continue;
        }

        const std::vector<uint32_t> fallbackCandidates =
            collectBestFallbackRegexCandidates(
                index,
                effectiveExtensionFilter,
                diagnostics
            );

        if (!fallbackCandidates.empty()) {
            for (const uint32_t recordIdx : fallbackCandidates) {
                resultCallback(recordIdx);
            }
            continue;
        }

        if (diagnostics) {
            ++diagnostics->linearScanDevices;
        }

        for (uint32_t recordIdx = 0;
             recordIdx < static_cast<uint32_t>(index.fileRecords.size());
             ++recordIdx) {
            resultCallback(recordIdx);
        }
    }

    if (diagnostics) {
        diagnostics->resultCount = results.size();
    }

#ifdef KERYTHING_ENABLE_LOGGING
    std::cerr << "performRegexSearchWithError"
              << " query=" << query
              << " results=" << results.size()
              << " elapsed=" << elapsedMsSince(regexSearchStart)
              << "ms\n";
#endif

    return searchResult;
}

std::optional<QString> IndexController::validateRegexSearchQuery(
    const std::string& query,
    SearchOptions options
) const {
    const ParsedSearchQuery parsedQuery =
        parseSearchQuery(query, SearchQueryParseMode::Regex);

    if (parsedQuery.keywords.empty()) {
        return std::nullopt;
    }

    const std::string regexPattern = regexPatternFromParsedQuery(parsedQuery);

    re2::RE2 regex(regexPattern, kerythingRegexOptions(options));

    if (regex.ok()) {
        return std::nullopt;
    }

    return QString::fromStdString(regex.error());
}

std::vector<IndexController::RecordHandle> IndexController::sortSearchResults(
    std::vector<RecordHandle> results,
    int column,
    Qt::SortOrder sortOrder
) const {
    SortScratch scratch;
    return sortSearchResults(std::move(results), column, sortOrder, scratch);
}

std::vector<IndexController::RecordHandle> IndexController::sortSearchResults(
    std::vector<RecordHandle> results,
    int column,
    Qt::SortOrder sortOrder,
    SortScratch& scratch
) const {
    if (results.size() < 2) {
        return results;
    }

#ifdef KERYTHING_ENABLE_LOGGING
    const auto sortStart = Clock::now();
    qint64 setupOrderMs = 0;
    qint64 keyBuildMs = 0;
    qint64 sortOnlyMs = 0;
#endif

    static constexpr std::size_t ParallelSortThreshold = 500;

    auto handleLess = [](const RecordHandle& a, const RecordHandle& b) {
        if (a.indexId != b.indexId) {
            return a.indexId < b.indexId;
        }
        if (a.generation != b.generation) {
            return a.generation < b.generation;
        }
        if (a.recordIdx != b.recordIdx) {
            return a.recordIdx < b.recordIdx;
        }
        return a.mountPointIdx < b.mountPointIdx;
    };

#ifdef KERYTHING_ENABLE_LOGGING
    const auto setupOrderStart = Clock::now();
#endif

    scratch.resultsOrder.resize(results.size());
    std::iota(scratch.resultsOrder.begin(), scratch.resultsOrder.end(), uint32_t{0});

#ifdef KERYTHING_ENABLE_LOGGING
    setupOrderMs = elapsedMsSince(setupOrderStart);
#endif

    auto& resultsOrder = scratch.resultsOrder;

    auto sortOrderIndices = [&](auto&& comparator) {
#ifdef KERYTHING_ENABLE_LOGGING
        const auto sortOnlyStart = Clock::now();
#endif

        if (resultsOrder.size() >= ParallelSortThreshold) {
            std::sort(
                std::execution::par,
                resultsOrder.begin(),
                resultsOrder.end(),
                std::forward<decltype(comparator)>(comparator)
            );
        } else {
            std::sort(
                resultsOrder.begin(),
                resultsOrder.end(),
                std::forward<decltype(comparator)>(comparator)
            );
        }

#ifdef KERYTHING_ENABLE_LOGGING
        sortOnlyMs += elapsedMsSince(sortOnlyStart);
#endif
    };

    if (column == SearchResultColumn::Name) {
        struct NameKey {
            std::string_view nameKey;
            bool valid = false;
        };

#ifdef KERYTHING_ENABLE_LOGGING
        const auto keyBuildStart = Clock::now();
#endif

        std::vector<NameKey> keys(results.size());

        // Keep the backing name pools alive and unchanged until sorting finishes.
        std::shared_lock lock(indexMutex_);

        for (size_t i = 0; i < results.size(); ++i) {
            const auto& handle = results[i];
            auto& key = keys[i];

            const auto* device = deviceIndexUnlocked(handle.indexId);
            if (!device ||
                !device->isReady ||
                static_cast<uint8_t>(device->generation) != handle.generation ||
                handle.recordIdx >= device->fileRecords.size() ||
                device->isDeletedRecord(handle.recordIdx)) {
                continue;
            }

            const auto& record = device->fileRecords[handle.recordIdx];

            const std::size_t offset = record.nameOffset;
            if (offset > device->stringPool.size() ||
                record.nameLen > device->stringPool.size() - offset) {
                continue;
            }

            key.nameKey = device->lowercaseRecordName(record, handle.recordIdx);
            key.valid = true;
        }

#ifdef KERYTHING_ENABLE_LOGGING
        keyBuildMs = elapsedMsSince(keyBuildStart);
#endif

        const bool descending = (sortOrder != Qt::AscendingOrder);

        sortOrderIndices([&](uint32_t lhs, uint32_t rhs) {
            const auto& a = keys[lhs];
            const auto& b = keys[rhs];

            if (a.valid != b.valid) {
                return a.valid;
            }

            if (a.nameKey != b.nameKey) {
                return descending ? (b.nameKey < a.nameKey) : (a.nameKey < b.nameKey);
            }

            return descending
                ? handleLess(results[rhs], results[lhs])
                : handleLess(results[lhs], results[rhs]);
        });
    } else if (column == SearchResultColumn::Path) {
        struct PathKey {
            std::string pathKey;
            bool valid = false;
        };

        std::vector<PathKey> keys(results.size());

        {
            std::shared_lock lock(indexMutex_);

            for (size_t i = 0; i < results.size(); ++i) {
                const auto& handle = results[i];
                auto& key = keys[i];

                const auto* device = deviceIndexUnlocked(handle.indexId);
                if (!device ||
                    !device->isReady ||
                    static_cast<uint8_t>(device->generation) != handle.generation ||
                    handle.recordIdx >= device->fileRecords.size() ||
                    device->isDeletedRecord(handle.recordIdx)) {
                    continue;
                }

                const auto& record = device->fileRecords[handle.recordIdx];
                const auto parentPath = device->getFullPath(record.parentRecordIdx);
                if (!parentPath) {
                    continue;
                }

                if (handle.mountPointIdx != RecordHandle::NoMountPoint &&
                    handle.mountPointIdx < static_cast<uint8_t>(device->mountPoints.size())) {
                    key.pathKey = device->mountedPathForMountPointIndex(
                        static_cast<int>(handle.mountPointIdx),
                        *parentPath
                    ).toStdString();
                } else {
                    key.pathKey = *parentPath;
                }

                key.valid = true;
            }
        }

        const bool descending = (sortOrder != Qt::AscendingOrder);

        sortOrderIndices([&](uint32_t lhs, uint32_t rhs) {
            const auto& a = keys[lhs];
            const auto& b = keys[rhs];

            if (a.valid != b.valid) {
                return a.valid;
            }

            if (a.pathKey != b.pathKey) {
                return descending ? (b.pathKey < a.pathKey) : (a.pathKey < b.pathKey);
            }

            return descending
                ? handleLess(results[rhs], results[lhs])
                : handleLess(results[lhs], results[rhs]);
        });
    } else if (column == SearchResultColumn::Size ||
               column == SearchResultColumn::DateModified) {
        scratch.numericKeys.clear();
        scratch.numericKeys.resize(results.size());

        auto& numericKeys = scratch.numericKeys;

        {
            std::shared_lock lock(indexMutex_);

            for (size_t i = 0; i < results.size(); ++i) {
                const auto& handle = results[i];

                const auto* device = deviceIndexUnlocked(handle.indexId);
                if (!device ||
                    !device->isReady ||
                    static_cast<uint8_t>(device->generation) != handle.generation ||
                    handle.recordIdx >= device->fileRecords.size() ||
                    device->isDeletedRecord(handle.recordIdx)) {
                    continue;
                }

                const auto& record = device->fileRecords[handle.recordIdx];
                numericKeys[i] = column == SearchResultColumn::Size
                    ? record.size
                    : record.modificationTime;
            }
        }

        auto lessByIndex = [&](uint32_t lhs, uint32_t rhs) {
            const auto aKey = numericKeys[lhs];
            const auto bKey = numericKeys[rhs];

            if (aKey != bKey) {
                return sortOrder == Qt::AscendingOrder
                    ? aKey < bKey
                    : aKey > bKey;
            }

            return handleLess(results[lhs], results[rhs]);
        };

        sortOrderIndices(lessByIndex);
    } else {
        return results;
    }

#ifdef KERYTHING_ENABLE_LOGGING
    const auto applyStart = Clock::now();
#endif

    scratch.sortedResults.resize(results.size());

    for (std::size_t i = 0; i < resultsOrder.size(); ++i) {
        scratch.sortedResults[i] = std::move(results[resultsOrder[i]]);
    }

    results.swap(scratch.sortedResults);

    // After the swap, scratch.sortedResults owns the old unsorted result buffer.
    // Release it so we keep the fast linear gather path without retaining a
    // second full RecordHandle vector between sorts.
    std::vector<RecordHandle>{}.swap(scratch.sortedResults);

    // Numeric sort keys are only needed while sorting by size/date. Release them
    // after the sorted order has been applied so sorting by date does not retain
    // another full-result-sized scratch buffer.
    std::vector<quint64>{}.swap(scratch.numericKeys);

#ifdef KERYTHING_ENABLE_LOGGING
    std::cerr << "sortSearchResults"
              << " results=" << results.size()
              << " column=" << column
              << " setupOrderMs=" << setupOrderMs
              << " keyBuildMs=" << keyBuildMs
              << " sortOnlyMs=" << sortOnlyMs
              << " applyOrderMs=" << elapsedMsSince(applyStart)
              << " totalMs=" << elapsedMsSince(sortStart)
              << "\n";
#endif

    return results;
}

void IndexController::resolveParentPointersByRequestId(quint32 requestId) {
    std::unique_lock lock(indexMutex_);

    const auto existingIndexIdIt = indexIdByRequestId_.find(requestId);
    if (existingIndexIdIt == indexIdByRequestId_.end()) {
        std::cerr << "IndexController: resolveParentPointersByRequestId: No device index for requestId=" << requestId << "\n";
        return;
    }

    const quint64 existingIndexId = existingIndexIdIt->second;

    const auto existingDeviceIndexIt = indexByIndexId_.find(existingIndexId);
    if (existingDeviceIndexIt == indexByIndexId_.end()) {
        std::cerr << "IndexController: resolveParentPointersByRequestId: No device index for indexId=" << existingIndexId
                  << " requestId=" << requestId << "\n";
        return;
    }

    DeviceIndex& deviceIndex = *existingDeviceIndexIt->second;
    deviceIndex.resolveParentPointers();
}

void IndexController::buildLowercaseStringPoolByRequestId(quint32 requestId) {
    std::unique_lock lock(indexMutex_);

    const auto existingIndexIdIt = indexIdByRequestId_.find(requestId);
    if (existingIndexIdIt == indexIdByRequestId_.end()) {
        std::cerr << "IndexController: buildLowercaseStringPoolByRequestId: No device index for requestId=" << requestId << "\n";
        return;
    }

    const quint64 existingIndexId = existingIndexIdIt->second;

    const auto existingDeviceIndexIt = indexByIndexId_.find(existingIndexId);
    if (existingDeviceIndexIt == indexByIndexId_.end()) {
        std::cerr << "IndexController: buildLowercaseStringPoolByRequestId: No device index for indexId=" << existingIndexId
                  << " requestId=" << requestId << "\n";
        return;
    }

    DeviceIndex& deviceIndex = *existingDeviceIndexIt->second;
    deviceIndex.buildLowercaseStringPool();
}

void IndexController::sortByNameAscendingParallelByRequestId(quint32 requestId) {
    std::unique_lock lock(indexMutex_);

    const auto existingIndexIdIt = indexIdByRequestId_.find(requestId);
    if (existingIndexIdIt == indexIdByRequestId_.end()) {
        std::cerr << "IndexController: sortByNameAscendingParallelByRequestId: No device index for requestId=" << requestId << "\n";
        return;
    }

    const quint64 existingIndexId = existingIndexIdIt->second;

    const auto existingDeviceIndexIt = indexByIndexId_.find(existingIndexId);
    if (existingDeviceIndexIt == indexByIndexId_.end()) {
        std::cerr << "IndexController: sortByNameAscendingParallelByRequestId: No device index for indexId=" << existingIndexId
                  << " requestId=" << requestId << "\n";
        return;
    }

    DeviceIndex& deviceIndex = *existingDeviceIndexIt->second;
    deviceIndex.sortByNameAscendingParallel();
}

void IndexController::buildTrigramIndexParallelByRequestId(quint32 requestId) {
    std::unique_lock lock(indexMutex_);

    const auto existingIndexIdIt = indexIdByRequestId_.find(requestId);
    if (existingIndexIdIt == indexIdByRequestId_.end()) {
        std::cerr << "IndexController: buildTrigramIndexParallelByRequestId: No device index for requestId=" << requestId << "\n";
        return;
    }

    const quint64 existingIndexId = existingIndexIdIt->second;

    const auto existingDeviceIndexIt = indexByIndexId_.find(existingIndexId);
    if (existingDeviceIndexIt == indexByIndexId_.end()) {
        std::cerr << "IndexController: buildTrigramIndexParallelByRequestId: No device index for indexId=" << existingIndexId
                  << " requestId=" << requestId << "\n";
        return;
    }

    DeviceIndex& deviceIndex = *existingDeviceIndexIt->second;
    deviceIndex.buildTrigramIndexParallel();
}

void IndexController::buildBigramIndexParallelByRequestId(quint32 requestId) {
    std::unique_lock lock(indexMutex_);

    const auto existingIndexIdIt = indexIdByRequestId_.find(requestId);
    if (existingIndexIdIt == indexIdByRequestId_.end()) {
        std::cerr << "IndexController: buildBigramIndexParallelByRequestId: No device index for requestId=" << requestId << "\n";
        return;
    }

    const quint64 existingIndexId = existingIndexIdIt->second;

    const auto existingDeviceIndexIt = indexByIndexId_.find(existingIndexId);
    if (existingDeviceIndexIt == indexByIndexId_.end()) {
        std::cerr << "IndexController: buildBigramIndexParallelByRequestId: No device index for indexId=" << existingIndexId
                  << " requestId=" << requestId << "\n";
        return;
    }

    DeviceIndex& deviceIndex = *existingDeviceIndexIt->second;
    deviceIndex.buildBigramIndexParallel();
}

void IndexController::buildExtensionIndexByRequestId(quint32 requestId) {
    std::unique_lock lock(indexMutex_);

    const auto existingIndexIdIt = indexIdByRequestId_.find(requestId);
    if (existingIndexIdIt == indexIdByRequestId_.end()) {
        std::cerr << "IndexController: buildExtensionIndexByRequestId: No device index for requestId=" << requestId << "\n";
        return;
    }

    const quint64 existingIndexId = existingIndexIdIt->second;

    const auto existingDeviceIndexIt = indexByIndexId_.find(existingIndexId);
    if (existingDeviceIndexIt == indexByIndexId_.end()) {
        std::cerr << "IndexController: buildExtensionIndexByRequestId: No device index for indexId=" << existingIndexId
                  << " requestId=" << requestId << "\n";
        return;
    }

    DeviceIndex& deviceIndex = *existingDeviceIndexIt->second;
    deviceIndex.buildExtensionIndex();
}