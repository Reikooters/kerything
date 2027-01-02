// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026  Reikooters <https://github.com/Reikooters>

#include "MainWindow.h"
#include "SearchResultTableView.h"
#include "PreviewPane.h"
#include "SaveSearchFilterDialog.h"

#include <algorithm>
#include <iostream>
#include <QApplication>
#include <QClipboard>
#include <QCloseEvent>
#include <QComboBox>
#include <QContextMenuEvent>
#include <QDesktopServices>
#include <QDir>
#include <QEvent>
#include <QFileInfo>
#include <QFont>
#include <QHeaderView>
#include <QItemSelection>
#include <QLabel>
#include <QLocale>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QMimeData>
#include <QPushButton>
#include <QRegularExpression>
#include <QScrollBar>
#include <QSet>
#include <QShortcut>
#include <QSplitter>
#include <QActionGroup>
#include <QSignalBlocker>
#include <QStatusBar>
#include <QToolButton>
#include <QUrl>
#include <QVBoxLayout>
#include <QWidget>
#include <QWindow>

#ifdef KERYTHING_WITH_KF6
#include <QMimeDatabase>
#include <QMimeType>

#include <KAboutApplicationDialog>
#include <KAboutData>
#include <KApplicationTrader>
#include <KFileItem>
#include <KFileItemActions>
#include <KFileItemListProperties>
#include <KIO/ApplicationLauncherJob>
#include <KIO/JobUiDelegateFactory>
#include <KIO/OpenFileManagerWindowJob>
#include <KService>
#include <KTerminalLauncherJob>
#else
#include <QProcess>
#endif

#ifdef KERYTHING_ENABLE_MEMORY_STATS
#include <QDialog>
#include <QElapsedTimer>
#include <QFontDatabase>
#include <QMimeData>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QTextStream>

#include <cmath>
#endif

#include "AppController.h"
#include "HoverRowHighlight.h"
#include "Version.h"
#include "SearchResultColumns.h"

namespace {
    constexpr qsizetype OpenManyFilesConfirmationThreshold = 10;
    constexpr int FilterDropdownIdRole = Qt::UserRole + 1;
    constexpr int FilterDropdownNameRole = Qt::UserRole + 2;
    constexpr int FilterDropdownQueryRole = Qt::UserRole + 3;
    constexpr int FilterDropdownKindRole = Qt::UserRole + 4;

    struct AboutContributor {
        const char* name;
        const char* task;
        const char* homepage;
    };

    constexpr AboutContributor AboutContributors[] = {
        {
            "derickso",
            "Preview pane and search-query window title",
            "https://github.com/derickso"
        },
        {
            "VitroidFPV",
            "Added RPM builds for Fedora",
            "https://github.com/VitroidFPV"
        }
    };

    QString contributorsHtml()
    {
        QStringList lines;

        for (const AboutContributor& contributor : AboutContributors) {
            lines << QStringLiteral(
                "<p><a href=\"%1\">%2</a> &mdash; %3</p>"
            ).arg(
                QString::fromUtf8(contributor.homepage).toHtmlEscaped(),
                QString::fromUtf8(contributor.name).toHtmlEscaped(),
                QString::fromUtf8(contributor.task).toHtmlEscaped()
            );
        }

        if (lines.isEmpty()) {
            return {};
        }

        return QStringLiteral("<h4>Thanks To</h4>") + lines.join(QString());
    }

#ifdef KERYTHING_WITH_KF6
    void addContributorCredits(KAboutData& aboutData)
    {
        for (const AboutContributor& contributor : AboutContributors) {
            aboutData.addCredit(
                QString::fromUtf8(contributor.name),
                QString::fromUtf8(contributor.task),
                QString(),
                QString::fromUtf8(contributor.homepage)
            );
        }
    }
#endif

    enum FilterDropdownKind {
        FilterDropdownKindFilter = 0,
        FilterDropdownKindManageFilters = 1,
    };

    QString quotePosixShellArgument(QString argument)
    {
        // Close the single-quoted string, quote the apostrophe using double
        // quotes, then reopen the single-quoted string.
        argument.replace(QLatin1Char('\''), QStringLiteral("'\"'\"'"));
        return QStringLiteral("'") + argument + QStringLiteral("'");
    }

    QString menuTextFromUserText(QString text)
    {
        text.replace(QLatin1Char('&'), QStringLiteral("&&"));
        return text;
    }

    QString staleMenuSuffix(const IndexSummary& summary)
    {
        switch (primaryIndexStaleReason(summary.staleReasons)) {
            case IndexStaleReason::LoadedFromDiskNeedsRefresh:
                return QStringLiteral("needs refresh");

            case IndexStaleReason::LiveUpdatesDisabled:
                return QStringLiteral("live updates not continuous");

            case IndexStaleReason::DaemonDisconnected:
                return QStringLiteral("daemon disconnected");

            case IndexStaleReason::LiveUpdateFailure:
                return QStringLiteral("live update problem");

            case IndexStaleReason::None:
            default:
                return QStringLiteral("stale");
        }
    }

    bool isBuiltInSearchFilterToken(const QString& token)
    {
        const QString foldedToken = token.trimmed().toCaseFolded();

        return foldedToken.startsWith(QStringLiteral("ext:")) ||
               foldedToken.startsWith(QStringLiteral("extension:")) ||
               foldedToken == QStringLiteral("file:") ||
               foldedToken == QStringLiteral("files:") ||
               foldedToken == QStringLiteral("folder:") ||
               foldedToken == QStringLiteral("folders:") ||
               foldedToken == QStringLiteral("type:file") ||
               foldedToken == QStringLiteral("type:files") ||
               foldedToken == QStringLiteral("type:folder") ||
               foldedToken == QStringLiteral("type:folders");
    }

    QStringList highlightTermsForSearchText(const QString& text)
    {
        QStringList terms;

        const IndexController::ParsedSearchQuery parsed =
            IndexController::parseSearchQuery(text.toStdString());

        for (const std::string& keyword : parsed.keywords) {
            const QString term = QString::fromStdString(keyword);

            if (!term.isEmpty()) {
                terms << term;
            }
        }

        for (const std::string& phrase : parsed.phrases) {
            const QString term = QString::fromStdString(phrase);

            if (!term.isEmpty()) {
                terms << term;
            }
        }

        terms.removeDuplicates();
        return terms;
    }

    QString effectiveSearchQueryWithFilterMacros(
        const QString& text,
        const std::vector<SearchFilterPreference>& filters
    ) {
        if (filters.empty()) {
            return text;
        }

        QHash<QString, QString> queryByMacro;

        for (const SearchFilterPreference& filter : filters) {
            QString macro = filter.macro.trimmed();

            while (macro.endsWith(QLatin1Char(':'))) {
                macro.chop(1);
                macro = macro.trimmed();
            }

            if (macro.isEmpty() || filter.query.trimmed().isEmpty()) {
                continue;
            }

            queryByMacro.insert(macro.toCaseFolded(), filter.query.trimmed());
        }

        if (queryByMacro.isEmpty()) {
            return text;
        }

        static constexpr int MaxFilterMacroExpansionDepth = 32;

        auto expandText = [&](const QString& input, QSet<QString>& expandingMacros, int depth, auto&& expandTextRef) -> QString {
            if (depth >= MaxFilterMacroExpansionDepth) {
                return input;
            }

            QStringList expandedTokens;
            const QStringList parts = input.split(
                QRegularExpression(QStringLiteral("\\s+")),
                Qt::SkipEmptyParts
            );

            expandedTokens.reserve(parts.size());

            for (const QString& part : parts) {
                const QString token = part.trimmed();

                if (token.size() > 1 && token.endsWith(QLatin1Char(':'))) {
                    const QString macro = token.left(token.size() - 1).trimmed().toCaseFolded();

                    if (const auto it = queryByMacro.constFind(macro); it != queryByMacro.constEnd()) {
                        if (expandingMacros.contains(macro)) {
                            // Preferences validation should prevent circular macro references.
                            // If a cycle still appears at runtime, keep the original token rather
                            // than dropping it: dropping would silently broaden the search.
                            expandedTokens << token;
                            continue;
                        }

                        expandingMacros.insert(macro);
                        expandedTokens << expandTextRef(
                            it.value(),
                            expandingMacros,
                            depth + 1,
                            expandTextRef
                        );
                        expandingMacros.remove(macro);
                        continue;
                    }
                }

                expandedTokens << token;
            }

            return expandedTokens.join(QLatin1Char(' '));
        };

        QSet<QString> expandingMacros;
        return expandText(text, expandingMacros, 0, expandText);
    }

    QString regexHighlightPatternForSearchText(
        const QString& text,
        const std::vector<SearchFilterPreference>& filters
    ) {
        const QString expandedText = effectiveSearchQueryWithFilterMacros(text, filters);

        QStringList regexTokens;
        const QStringList parts = expandedText.split(
            QRegularExpression(QStringLiteral("\\s+")),
            Qt::SkipEmptyParts
        );

        regexTokens.reserve(parts.size());

        for (const QString& part : parts) {
            const QString token = part.trimmed();

            if (token.isEmpty() || isBuiltInSearchFilterToken(token)) {
                continue;
            }

            regexTokens << token;
        }

        return regexTokens.join(QLatin1Char(' ')).trimmed();
    }

#ifdef KERYTHING_ENABLE_MEMORY_STATS
    struct SearchBenchmarkCase {
        QString query;
        IndexController::SearchOptions options;
        QString label;
    };

    struct SearchBenchmarkResult {
        QString query;
        QString label;
        qsizetype resultCount = 0;
        bool valid = true;
        QString errorText;

        double minMs = 0.0;
        double p50Ms = 0.0;
        double p90Ms = 0.0;
        double p95Ms = 0.0;
        double maxMs = 0.0;
        double meanMs = 0.0;

        IndexController::SearchDiagnostics diagnostics;
    };

    double percentileValue(const std::vector<double>& sortedValues, double percentile)
    {
        if (sortedValues.empty()) {
            return 0.0;
        }

        const double clampedPercentile = std::clamp(percentile, 0.0, 1.0);
        const double rawIndex =
            clampedPercentile * static_cast<double>(sortedValues.size() - 1);

        const auto lowerIndex = static_cast<std::size_t>(std::floor(rawIndex));
        const auto upperIndex = static_cast<std::size_t>(std::ceil(rawIndex));

        if (lowerIndex == upperIndex) {
            return sortedValues[lowerIndex];
        }

        const double fraction = rawIndex - static_cast<double>(lowerIndex);

        return sortedValues[lowerIndex] +
               (sortedValues[upperIndex] - sortedValues[lowerIndex]) * fraction;
    }

    SearchBenchmarkResult summarizeSearchBenchmarkRun(
        const SearchBenchmarkCase& benchmarkCase,
        std::vector<double> timingsMs,
        qsizetype resultCount,
        bool valid,
        const QString& errorText,
        const IndexController::SearchDiagnostics& diagnostics
    ) {
        SearchBenchmarkResult result;
        result.query = benchmarkCase.query;
        result.label = benchmarkCase.label;
        result.resultCount = resultCount;
        result.valid = valid;
        result.errorText = errorText;
        result.diagnostics = diagnostics;

        if (timingsMs.empty()) {
            return result;
        }

        std::sort(timingsMs.begin(), timingsMs.end());

        result.minMs = timingsMs.front();
        result.p50Ms = percentileValue(timingsMs, 0.50);
        result.p90Ms = percentileValue(timingsMs, 0.90);
        result.p95Ms = percentileValue(timingsMs, 0.95);
        result.maxMs = timingsMs.back();

        const double totalMs = std::accumulate(
            timingsMs.begin(),
            timingsMs.end(),
            0.0
        );

        result.meanMs = totalMs / static_cast<double>(timingsMs.size());

        return result;
    }

    std::vector<SearchBenchmarkCase> defaultSearchBenchmarkCases()
    {
        const IndexController::SearchOptions normalOptions{
            .matchCase = false,
            .matchWholeWord = false,
            .useRegex = false
        };

        const IndexController::SearchOptions wholeWordOptions{
            .matchCase = false,
            .matchWholeWord = true,
            .useRegex = false
        };

        const IndexController::SearchOptions regexOptions{
            .matchCase = false,
            .matchWholeWord = false,
            .useRegex = true
        };

        std::vector<SearchBenchmarkCase> cases;

        auto addNormal = [&](QString query, QString label = QStringLiteral("normal")) {
            cases.push_back({
                .query = std::move(query),
                .options = normalOptions,
                .label = std::move(label),
            });
        };

        auto addWholeWord = [&](QString query) {
            cases.push_back({
                .query = std::move(query),
                .options = wholeWordOptions,
                .label = QStringLiteral("whole-word"),
            });
        };

        auto addRegex = [&](QString query) {
            cases.push_back({
                .query = std::move(query),
                .options = regexOptions,
                .label = QStringLiteral("regex"),
            });
        };

        // Rare 2-character terms.
        addNormal(QStringLiteral("zx"));
        addNormal(QStringLiteral("xz"));
        addNormal(QStringLiteral("qz"));
        addNormal(QStringLiteral("jq"));

        // Useful/common 2-character terms.
        addNormal(QStringLiteral("qt"));
        addNormal(QStringLiteral("py"));
        addNormal(QStringLiteral("rs"));
        addNormal(QStringLiteral("go"));
        addNormal(QStringLiteral("so"));
        addNormal(QStringLiteral("as"));
        addNormal(QStringLiteral("er"));
        addNormal(QStringLiteral("in"));
        addNormal(QStringLiteral("on"));
        addNormal(QStringLiteral("re"));
        addNormal(QStringLiteral("st"));
        addNormal(QStringLiteral("th"));
        addNormal(QStringLiteral("li"));

        // Multiple short terms.
        addNormal(QStringLiteral("nu mk"));
        addNormal(QStringLiteral("so py"));
        addNormal(QStringLiteral("as rs"));
        addNormal(QStringLiteral("qt ui"));
        addNormal(QStringLiteral("go mod"));
        addNormal(QStringLiteral("js on"));
        addNormal(QStringLiteral("li bc"));
        addNormal(QStringLiteral("st re"));
        addNormal(QStringLiteral("in er"));
        addNormal(QStringLiteral("re st"));
        addNormal(QStringLiteral("on th"));

        // Mixed 2-character + longer-token searches.
        addNormal(QStringLiteral("so png"));
        addNormal(QStringLiteral("as cache"));
        addNormal(QStringLiteral("ui theme"));
        addNormal(QStringLiteral("qt plugin"));
        addNormal(QStringLiteral("py test"));
        addNormal(QStringLiteral("js package"));
        addNormal(QStringLiteral("rs cargo"));
        addNormal(QStringLiteral("go vendor"));
        addNormal(QStringLiteral("sh config"));

        // Extension filters.
        addNormal(QStringLiteral("as ext:png"));
        addNormal(QStringLiteral("so ext:png"));
        addNormal(QStringLiteral("ui ext:cpp"));
        addNormal(QStringLiteral("qt ext:h"));
        addNormal(QStringLiteral("py ext:py"));
        addNormal(QStringLiteral("js ext:json"));
        addNormal(QStringLiteral("rs ext:rs"));
        addNormal(QStringLiteral("as ext:png;jpg;jpeg"));
        addNormal(QStringLiteral("so ext:cpp;h;hpp"));
        addNormal(QStringLiteral("py ext:py;pyi"));

        // File/folder filters.
        addNormal(QStringLiteral("as type:file"));
        addNormal(QStringLiteral("as type:folder"));
        addNormal(QStringLiteral("so type:file"));
        addNormal(QStringLiteral("so type:folder"));
        addNormal(QStringLiteral("qt type:file"));
        addNormal(QStringLiteral("qt type:folder"));

        // Prefix typing sequences.
        addNormal(QStringLiteral("p"), QStringLiteral("prefix"));
        addNormal(QStringLiteral("pn"), QStringLiteral("prefix"));
        addNormal(QStringLiteral("png"), QStringLiteral("prefix"));
        addNormal(QStringLiteral("s"), QStringLiteral("prefix"));
        addNormal(QStringLiteral("so"), QStringLiteral("prefix"));
        addNormal(QStringLiteral("sou"), QStringLiteral("prefix"));
        addNormal(QStringLiteral("sour"), QStringLiteral("prefix"));
        addNormal(QStringLiteral("source"), QStringLiteral("prefix"));
        addNormal(QStringLiteral("c"), QStringLiteral("prefix"));
        addNormal(QStringLiteral("cm"), QStringLiteral("prefix"));
        addNormal(QStringLiteral("cma"), QStringLiteral("prefix"));
        addNormal(QStringLiteral("cmak"), QStringLiteral("prefix"));
        addNormal(QStringLiteral("cmake"), QStringLiteral("prefix"));

        // Exact phrase searches.
        addNormal(QStringLiteral("\" \""), QStringLiteral("phrase"));
        addNormal(QStringLiteral("\"source code\""), QStringLiteral("phrase"));
        addNormal(QStringLiteral("\"my holiday\""), QStringLiteral("phrase"));
        addNormal(QStringLiteral("ext:jpg \"my holiday\""), QStringLiteral("phrase+filter"));

        // Whole-word checks.
        addWholeWord(QStringLiteral("as"));
        addWholeWord(QStringLiteral("go"));
        addWholeWord(QStringLiteral("rs"));
        addWholeWord(QStringLiteral("ui"));

        // Conservative regex cases that should be safe and representative.
        addRegex(QStringLiteral("\\.cpp$"));
        addRegex(QStringLiteral("\\.(png|jpg)$"));
        addRegex(QStringLiteral("screenshot[0-9]{4}"));
        addRegex(QStringLiteral(".*(draft|final).*\\.pdf$"));

        return cases;
    }

    QString formatBenchmarkMs(double value)
    {
        if (value < 0.01) {
            return QStringLiteral("%1").arg(value, 0, 'f', 4);
        }

        if (value < 1.0) {
            return QStringLiteral("%1").arg(value, 0, 'f', 3);
        }

        return QStringLiteral("%1").arg(value, 0, 'f', 2);
    }
#endif
}

MainWindow::MainWindow(
    AppController* controller,
    std::optional<NewWindowState> initialState,
    QWidget* parent
)
    : QMainWindow(parent),
      controller_(controller) {
    setWindowTitle("Kerything");

    // Delete the QWidget object when the user closes the window.
    setAttribute(Qt::WA_DeleteOnClose);

    // Central widget that holds the window's main UI.
    auto* centralWidget = new QWidget(this);
    auto* layout = new QVBoxLayout(centralWidget);

    searchLine_ = new QLineEdit(centralWidget);
    searchLine_->setPlaceholderText("Search...");
    searchLine_->setClearButtonEnabled(true);

    // Add magnifying glass icon to the search bar
    searchLine_->addAction(QIcon::fromTheme("edit-find"), QLineEdit::LeadingPosition);

    filterDropdown_ = new QComboBox(centralWidget);
    filterDropdown_->setSizeAdjustPolicy(QComboBox::AdjustToContents);
    filterDropdown_->setMinimumContentsLength(12);
    filterDropdown_->setVisible(controller_ && controller_->showFiltersDropdown());
    filterDropdown_->setStatusTip(QStringLiteral("Select the active search filter"));
    filterDropdown_->setToolTip(QStringLiteral("Select the active search filter"));

    auto* searchRowLayout = new QHBoxLayout();
    searchRowLayout->setContentsMargins(0, 0, 0, 0);
    searchRowLayout->setSpacing(6);
    searchRowLayout->addWidget(searchLine_, 1);
    searchRowLayout->addWidget(filterDropdown_);

    layout->addLayout(searchRowLayout);

    tableView_ = new SearchResultTableView(centralWidget);
    model_ = new FileModel(controller_, this);
    tableView_->setModel(model_);

    // Enable Sorting
    tableView_->setSortingEnabled(true);
    tableView_->horizontalHeader()->setSortIndicatorShown(true);

    connect(tableView_->horizontalHeader(), &QHeaderView::sectionClicked,
            this, &MainWindow::handleSortSectionClicked);

    connect(tableView_->horizontalHeader(), &QHeaderView::sortIndicatorChanged,
        this, [this](int section, Qt::SortOrder order) {
            Q_UNUSED(section);
            Q_UNUSED(order);
            syncSortMenuActions();
        });

    // Table Styling
    tableView_->setAlternatingRowColors(true);
    tableView_->setSelectionBehavior(QAbstractItemView::SelectRows);
    tableView_->verticalHeader()->setVisible(false);
    tableView_->setWordWrap(false);
    installHoverRowHighlight(tableView_);

    // Full-row hover
    // tableView->setItemDelegate(new HoverRowDelegate(this));
    tableView_->setMouseTracking(true);
    tableView_->viewport()->setMouseTracking(true);
    // connect(tableView, &QAbstractItemView::entered, this, &MainWindow::onTableHovered);
    // connect(tableView, &QAbstractItemView::viewportEntered, this, &MainWindow::onTableViewportHovered);
    tableView_->viewport()->installEventFilter(this);

    // --- Drag and Drop Configuration ---
    // setDragEnabled(true) tells the view to start a drag if the user moves the
    // mouse while pressing the left button on a selected item.
    tableView_->setDragEnabled(true);

    // DragOnly means we can drag items out, but the application doesn't accept drops.
    tableView_->setDragDropMode(QAbstractItemView::DragOnly);

    // Setting the default action to CopyAction signals to the OS
    // that we want to share/copy the data, which helps the Portal
    // decide to grant permission.
    tableView_->setDefaultDropAction(Qt::CopyAction);
    // ---------------------

    // Allow resizing and horizontal scrolling
    tableView_->horizontalHeader()->setSectionResizeMode(QHeaderView::Interactive);
    tableView_->horizontalHeader()->setStretchLastSection(true);
    tableView_->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);

    // Set reasonable default column widths
    tableView_->setColumnWidth(SearchResultColumn::Name, 375);
    tableView_->setColumnWidth(SearchResultColumn::Path, 525);
    tableView_->setColumnWidth(SearchResultColumn::Size, 100);
    // Column 3 (Date) will take the remaining space due to stretchLastSection

    // Use initial state to set column widths if provided
    if (initialState &&
        static_cast<int>(initialState->columnWidths.size()) == SearchResultColumn::Count) {
        for (int column = 0; column < SearchResultColumn::Count; ++column) {
            if (initialState->columnWidths[column] > 0) {
                tableView_->setColumnWidth(column, initialState->columnWidths[column]);
            }
        }
    }

    // Splitter hosting the search results table and the collapsible preview pane
    previewPane_ = new PreviewPane(centralWidget);
    previewPane_->setVisible(false);

    mainSplitter_ = new QSplitter(Qt::Horizontal, centralWidget);
    mainSplitter_->addWidget(tableView_);
    mainSplitter_->addWidget(previewPane_);
    mainSplitter_->setStretchFactor(0, 1);
    mainSplitter_->setStretchFactor(1, 0);
    mainSplitter_->setCollapsible(0, false);
    mainSplitter_->setCollapsible(1, true);
    layout->addWidget(mainSplitter_);

    // --- Action State Management ---
    auto updateActionStates = [this]() {
        const QModelIndexList selectedRows = tableView_->selectionModel()->selectedRows();
        const qsizetype count = selectedRows.count();
        const qsizetype mountedCount = model_ ? model_->mountedRowCount(selectedRows) : 0;
        const bool hasMountedSelection = mountedCount > 0;

        // Open: enabled if at least one selected item is currently mounted.
        QAction* openAction = findChild<QAction*>("openAction");
        if (openAction) {
            openAction->setEnabled(hasMountedSelection);
            openAction->setText(actionTextForOpenableCount(
                QStringLiteral("Open"),
                QStringLiteral("Open 1 File"),
                QStringLiteral("Open %1 Files"),
                count,
                mountedCount
            ));
            openAction->setStatusTip(
                hasMountedSelection
                    ? QStringLiteral("Open the selected items with their default applications")
                    : QStringLiteral("Device is not mounted. Mount the device to open this item.")
            );
        }

        // Open Location & Terminal: only for single mounted selection.
        QAction* openLocAction = findChild<QAction*>("openLocationAction");
        if (openLocAction) {
            openLocAction->setEnabled(count == 1 && hasMountedSelection);
            openLocAction->setStatusTip(
                count == 1 && !hasMountedSelection
                    ? QStringLiteral("Device is not mounted. Mount the device to open its containing folder.")
                    : QStringLiteral("Show the selected item in its containing folder")
            );
        }

        QAction* openTerminalAction = findChild<QAction*>("openTerminalAction");
        if (openTerminalAction) {
            openTerminalAction->setEnabled(count == 1 && hasMountedSelection);
            openTerminalAction->setStatusTip(
                count == 1 && !hasMountedSelection
                    ? QStringLiteral("Device is not mounted. Mount the device to open a terminal there.")
                    : QStringLiteral("Open a terminal in the selected folder or the item's containing folder")
            );
        }

        // Copy Actions: Enabled if something is selected
        QAction* copyFilesAction = findChild<QAction*>("copyFilesAction");
        if (copyFilesAction) {
            copyFilesAction->setEnabled(hasMountedSelection);
            copyFilesAction->setText(actionTextForOpenableCount(
                QStringLiteral("Copy File"),
                QStringLiteral("Copy 1 File"),
                QStringLiteral("Copy %1 Files"),
                count,
                mountedCount
            ));
            copyFilesAction->setStatusTip(
                hasMountedSelection
                    ? QStringLiteral("Copy the selected items to the clipboard for pasting in a file manager")
                    : QStringLiteral("Device is not mounted. Mount the device to copy files.")
            );
        }

        QAction* copyFileNamesAction = findChild<QAction*>("copyFileNamesAction");
        if (copyFileNamesAction) {
            copyFileNamesAction->setEnabled(count > 0);
            copyFileNamesAction->setText(count <= 1 ? "Copy File Name" : "Copy " + QString::number(count) + " File Names");
        }

        QAction* copyPathsAction = findChild<QAction*>("copyPathsAction");
        if (copyPathsAction) {
            copyPathsAction->setEnabled(count > 0);
            copyPathsAction->setText(count <= 1 ? "Copy Full Path" : "Copy " + QString::number(count) + " Full Paths");
        }

        QAction* copyPathsAsShellArgumentsAction =
            findChild<QAction*>(QStringLiteral("copyPathsAsShellArgumentsAction"));
        if (copyPathsAsShellArgumentsAction) {
            copyPathsAsShellArgumentsAction->setEnabled(count > 0);
            copyPathsAsShellArgumentsAction->setText(
                count <= 1
                    ? QStringLiteral("Copy Path as Shell Argument")
                    : QStringLiteral("Copy %1 Paths as Shell Arguments").arg(count)
            );
        }

        QAction* copyParentPathsAction = findChild<QAction*>(QStringLiteral("copyParentPathsAction"));
        if (copyParentPathsAction) {
            copyParentPathsAction->setEnabled(count > 0);
            copyParentPathsAction->setText(
                count <= 1
                    ? QStringLiteral("Copy Parent Path")
                    : QStringLiteral("Copy %1 Parent Paths").arg(count)
            );
        }
    };

    // Trigger update whenever selection changes
    connect(tableView_->selectionModel(), &QItemSelectionModel::selectionChanged, this, updateActionStates);
    connect(tableView_->selectionModel(), &QItemSelectionModel::selectionChanged, this, &MainWindow::updatePreview);

    // Also trigger it when the search results change (model reset)
    connect(tableView_->model(), &QAbstractItemModel::modelReset, this, updateActionStates);
    connect(tableView_->model(), &QAbstractItemModel::modelReset, this, &MainWindow::updatePreview);
    // ---------------------

    // Status Bar
    selectionSummaryLabel_ = new QLabel(this);
    selectionSummaryLabel_->setStyleSheet(QStringLiteral(
        "QLabel {"
        "  margin-right: 6px;"
        "}"
    ));
    selectionSummaryLabel_->setObjectName(QStringLiteral("selectionSummaryLabel"));
    selectionSummaryLabel_->setTextFormat(Qt::PlainText);
    selectionSummaryLabel_->hide();
    statusBar()->addPermanentWidget(selectionSummaryLabel_);

    selectionSummaryTimer_.setSingleShot(true);
    selectionSummaryTimer_.setInterval(25);
    connect(&selectionSummaryTimer_, &QTimer::timeout, this, &MainWindow::updateSelectionSummary);
    const auto scheduleSelectionSummary = [this]() {
        if (!selectionSummaryTimer_.isActive()) {
            selectionSummaryTimer_.start();
        }
    };
    connect(tableView_->selectionModel(), &QItemSelectionModel::selectionChanged,
            this, scheduleSelectionSummary);
    connect(model_, &QAbstractItemModel::modelReset, this, scheduleSelectionSummary);
    connect(model_, &QAbstractItemModel::layoutChanged, this, scheduleSelectionSummary);
    connect(model_, &QAbstractItemModel::dataChanged, this, scheduleSelectionSummary);

    statusLabel_ = new QLabel(this);
    statusLabel_->setStyleSheet(QStringLiteral(
        "QLabel {"
        "  margin-right: 6px;"
        "}"
    ));
    statusBar()->addPermanentWidget(statusLabel_);
    statusLabel_->hide();
    statusBar()->setSizeGripEnabled(false);

    filterChip_ = new QToolButton(this);
    filterChip_->setAutoRaise(true);
    filterChip_->setCursor(Qt::PointingHandCursor);
    filterChip_->setToolButtonStyle(Qt::ToolButtonTextOnly);
    filterChip_->setVisible(false);
    filterChip_->setStatusTip(QStringLiteral("Click to clear the active filter"));

    auto makeSearchOptionChip = [this](const QString& statusTip) {
        auto* chip = new QToolButton(this);
        chip->setAutoRaise(true);
        chip->setCursor(Qt::PointingHandCursor);
        chip->setToolButtonStyle(Qt::ToolButtonTextOnly);
        chip->setVisible(false);
        chip->setStatusTip(statusTip);
        return chip;
    };

    matchCaseChip_ = makeSearchOptionChip(QStringLiteral("Click to turn off Match Case"));
    matchWholeWordChip_ = makeSearchOptionChip(QStringLiteral("Click to turn off Match Whole Word"));
    regexChip_ = makeSearchOptionChip(QStringLiteral("Click to turn off Regex"));

    connect(filterChip_, &QToolButton::clicked, this, [this]() {
        applySearchFilter(QString(), QString(), QString());
    });

    connect(matchCaseChip_, &QToolButton::clicked, this, [this]() {
        setMatchCaseEnabled(false);
    });

    connect(matchWholeWordChip_, &QToolButton::clicked, this, [this]() {
        setMatchWholeWordEnabled(false);
    });

    connect(regexChip_, &QToolButton::clicked, this, [this]() {
        setRegexEnabled(false);
    });

    chipContainer_ = new QWidget(this);
    auto* chipLayout = new QHBoxLayout(chipContainer_);
    chipLayout->setContentsMargins(6, 0, 0, 0);
    chipLayout->setSpacing(1);
    chipLayout->addWidget(matchCaseChip_);
    chipLayout->addWidget(matchWholeWordChip_);
    chipLayout->addWidget(regexChip_);
    chipLayout->addWidget(filterChip_);
    chipContainer_->setVisible(false);

    statusBar()->addPermanentWidget(chipContainer_, 0);

    setCentralWidget(centralWidget);
    resize(1200, 800);

    if (initialState && initialState->windowSize.isValid()) {
        resize(initialState->windowSize);
    }

    // Connect search bar to our search logic
    searchDebounceTimer_.setSingleShot(true);
    searchDebounceTimer_.setTimerType(Qt::PreciseTimer);
    connect(&searchDebounceTimer_, &QTimer::timeout, this, [this]() {
        updateSearch(searchLine_->text());
    });

    connect(searchLine_, &QLineEdit::textChanged,
                this, &MainWindow::scheduleSearch);
    connect(searchLine_, &QLineEdit::textChanged, this, [this](const QString& text) {
        if (saveSearchFilterAction_) {
            saveSearchFilterAction_->setEnabled(!text.trimmed().isEmpty());
        }
    });

    // Connect filter dropdown to filter logic
    connect(filterDropdown_, &QComboBox::activated, this, [this](int index) {
        if (!filterDropdown_ || index < 0) {
            return;
        }

        const int kind = filterDropdown_->itemData(index, FilterDropdownKindRole).toInt();

        if (kind == FilterDropdownKindManageFilters) {
            syncFilterDropdownSelection();

            if (controller_) {
                controller_->showPreferencesDialog(PreferencesDialogPage::Filters);
            }

            return;
        }

        const QString filterId = filterDropdown_->itemData(index, FilterDropdownIdRole).toString();
        const QString filterName = filterDropdown_->itemData(index, FilterDropdownNameRole).toString();
        const QString queryFragment = filterDropdown_->itemData(index, FilterDropdownQueryRole).toString();

        if (filterId == activeSearchFilterId_) {
            return;
        }

        applySearchFilter(filterId, filterName, queryFragment);
    });

    // --- Keyboard Navigation (Search Bar focus logic) ---
    // Arrow Up/Down in search line moves focus to table
    // We set the context to Qt::WidgetShortcut so it only triggers when the searchLine has focus
    auto *downToTable = new QShortcut(QKeySequence(Qt::Key_Down), searchLine_);
    auto *upToTable = new QShortcut(QKeySequence(Qt::Key_Up), searchLine_);
    downToTable->setContext(Qt::WidgetShortcut);
    upToTable->setContext(Qt::WidgetShortcut);

    auto focusTable = [this]() {
        tableView_->setFocus();
        if (tableView_->currentIndex().row() < 0 && model_->rowCount() > 0) {
            tableView_->setCurrentIndex(model_->index(0, 0));
        }
    };
    connect(downToTable, &QShortcut::activated, focusTable);
    connect(upToTable, &QShortcut::activated, focusTable);

    auto clearSearchOnly = [this]() {
        searchLine_->clear();
    };

    auto clearSearchAndFocus = [this]() {
        searchLine_->clear();
        searchLine_->setFocus();
    };

    // Escape in the search line clears the search.
    auto *clearSearch = new QShortcut(QKeySequence(Qt::Key_Escape), searchLine_);
    clearSearch->setContext(Qt::WidgetShortcut);
    connect(clearSearch, &QShortcut::activated, this, clearSearchOnly);

    // Escape in the results list clears the search and returns focus to the search line.
    auto *clearSearchFromTable = new QShortcut(QKeySequence(Qt::Key_Escape), tableView_);
    clearSearchFromTable->setContext(Qt::WidgetShortcut);
    connect(clearSearchFromTable, &QShortcut::activated, this, clearSearchAndFocus);
    // ---------------------

    // --- Global Window Actions (Shortcuts + Menu items) ---

    // New Window
    auto *newWindowAct = new QAction(QIcon::fromTheme("window-new"), "New Window", this);
    newWindowAct->setShortcut(QKeySequence::New);
    newWindowAct->setStatusTip(QStringLiteral("Open a new Kerything window"));
    connect(newWindowAct, &QAction::triggered, this, &MainWindow::openNewWindowFromThisWindow);
    addAction(newWindowAct);

    // Close Window
    auto *closeWindowAct = new QAction(QIcon::fromTheme("window-close"), "Close Window", this);
    closeWindowAct->setShortcut(QKeySequence::Close);
    closeWindowAct->setStatusTip(QStringLiteral("Close this window"));
    connect(closeWindowAct, &QAction::triggered, this, &QWidget::close);
    addAction(closeWindowAct);

    // Quit Kerything
    auto *quitAct = new QAction(QIcon::fromTheme("application-exit"), "Quit Kerything", this);
    quitAct->setShortcut(QKeySequence::Quit);
    quitAct->setStatusTip(QStringLiteral("Quit Kerything and close all windows"));
    connect(quitAct, &QAction::triggered, this, [this]() {
         if (controller_) {
             controller_->quitApplication();
             return;
         }

         qApp->quit();
     });
    addAction(quitAct);

    // Configure Kerything
    auto* configureAct = new QAction(QIcon::fromTheme("configure"), QStringLiteral("Configure Kerything..."), this);
    configureAct->setShortcut(QKeySequence::Preferences);
    configureAct->setStatusTip(QStringLiteral("Open Kerything preferences"));
    connect(configureAct, &QAction::triggered, this, [this]() {
        if (controller_) {
            controller_->showPreferencesDialog();
        }
    });
    addAction(configureAct);

    // Refresh Indexes
    auto* refreshIndexesAct = new QAction(QIcon::fromTheme(QStringLiteral("view-refresh")), QStringLiteral("Refresh Indexes"), this);
    refreshIndexesAct->setShortcut(QKeySequence(Qt::Key_F5));
    refreshIndexesAct->setStatusTip(QStringLiteral("Refresh indexes for all enabled devices"));
    connect(refreshIndexesAct, &QAction::triggered, this, [this]() {
        if (controller_) {
            controller_->refreshIndexes();
        }
    });
    addAction(refreshIndexesAct);

    refreshStaleIndexesAct_ = new QAction(
        QIcon::fromTheme(QStringLiteral("view-refresh")),
        QStringLiteral("Refresh Stale Indexes"),
        this
    );
    refreshStaleIndexesAct_->setStatusTip(QStringLiteral("Refresh only indexes that may be stale"));
    connect(refreshStaleIndexesAct_, &QAction::triggered, this, [this]() {
        if (controller_) {
            controller_->refreshStaleIndexes();
        }
    });
    addAction(refreshStaleIndexesAct_);

    auto* manageIndexesAct = new QAction(
        QIcon::fromTheme(
            QStringLiteral("folder-database"),
            QIcon::fromTheme(QStringLiteral("database"))
        ),
        QStringLiteral("Manage Indexes..."),
        this
    );
    manageIndexesAct->setStatusTip(QStringLiteral("View, refresh, or forget individual indexes"));
    connect(manageIndexesAct, &QAction::triggered, this, [this]() {
        if (controller_) {
            controller_->showPreferencesDialog(PreferencesDialogPage::Indexes);
        }
    });
    addAction(manageIndexesAct);

    // Automatically Refresh Results for Live Updates
    autoRefreshLiveUpdatesAct_ = new QAction(
        QIcon::fromTheme(
            QStringLiteral("folder-sync"),
            QIcon::fromTheme(
                QStringLiteral("emblem-synchronizing"),
                QIcon::fromTheme(QStringLiteral("view-refresh"))
            )
        ),
        QStringLiteral("Automatically Refresh Results for Live Updates"),
        this
    );
    autoRefreshLiveUpdatesAct_->setCheckable(true);
    autoRefreshLiveUpdatesAct_->setChecked(
        controller_ && controller_->autoRefreshResultsForLiveUpdates()
    );
    autoRefreshLiveUpdatesAct_->setStatusTip(
        QStringLiteral("Refresh and re-sort visible search results as live update events arrive")
    );
    connect(autoRefreshLiveUpdatesAct_, &QAction::toggled, this, [this](bool checked) {
        if (controller_) {
            controller_->setAutoRefreshResultsForLiveUpdates(checked);
        }
    });
    addAction(autoRefreshLiveUpdatesAct_);

    // Filter Dropdown
    showFiltersDropdownAct_ = new QAction(
        QIcon::fromTheme(
            QStringLiteral("view-filter"),
            QIcon::fromTheme(QStringLiteral("filter"))
        ),
        QStringLiteral("Filter Dropdown"),
        this
    );
    showFiltersDropdownAct_->setCheckable(true);
    showFiltersDropdownAct_->setChecked(controller_ && controller_->showFiltersDropdown());
    showFiltersDropdownAct_->setStatusTip(QStringLiteral("Show the filter dropdown next to the search box"));
    connect(showFiltersDropdownAct_, &QAction::toggled, this, [this](bool checked) {
        if (controller_) {
            controller_->setShowFiltersDropdown(checked);
        }
    });
    addAction(showFiltersDropdownAct_);

    // About Kerything
    auto *aboutAct = new QAction(QIcon::fromTheme("kerything"), "About Kerything", this);
    aboutAct->setStatusTip(QStringLiteral("Show Kerything version, license, and contributor information"));
    connect(aboutAct, &QAction::triggered, this, &MainWindow::showAbout);

#ifdef KERYTHING_ENABLE_MEMORY_STATS
    auto* memoryStatsAct = new QAction(
        QIcon::fromTheme(QStringLiteral("utilities-system-monitor")),
        QStringLiteral("Memory Statistics..."),
        this
    );
    memoryStatsAct->setStatusTip(QStringLiteral("Show debug memory statistics for the in-memory index and current results"));
    connect(memoryStatsAct, &QAction::triggered, this, &MainWindow::showMemoryStats);

    auto* searchBenchmarkAct = new QAction(
        QIcon::fromTheme(
            QStringLiteral("speedometer"),
            QIcon::fromTheme(QStringLiteral("utilities-system-monitor"))
        ),
        QStringLiteral("Search Benchmark..."),
        this
    );
    searchBenchmarkAct->setStatusTip(QStringLiteral("Run a fixed search-only benchmark suite"));
    connect(searchBenchmarkAct, &QAction::triggered, this, &MainWindow::showSearchBenchmark);
#endif

    // Ctrl+F, Ctrl+L and Alt+D: Focus Search
    auto *focusSearchAct = new QAction(this);
    focusSearchAct->setShortcuts({
        QKeySequence::Find,
        QKeySequence(Qt::CTRL | Qt::Key_L),
        QKeySequence(Qt::ALT | Qt::Key_D)
    });
    connect(focusSearchAct, &QAction::triggered, this, &MainWindow::focusSearch);
    addAction(focusSearchAct);

    // Reset Search
    auto* resetSearchAct = new QAction(
        QIcon::fromTheme(QStringLiteral("edit-clear")),
        QStringLiteral("Reset Search"),
        this
    );
    resetSearchAct->setShortcuts({
        QKeySequence(Qt::CTRL | Qt::Key_Escape),
        QKeySequence(Qt::ShiftModifier | Qt::AltModifier | Qt::Key_Backspace),
    });
    resetSearchAct->setStatusTip(
        QStringLiteral("Clear the search text, active filter, and search options, then focus the search box")
    );
    connect(resetSearchAct, &QAction::triggered, this, &MainWindow::resetSearchStateAndFocus);
    addAction(resetSearchAct);

    // Match Case
    matchCaseAct_ = new QAction(
        QIcon::fromTheme(
            QStringLiteral("format-text-uppercase"),
            QIcon::fromTheme(QStringLiteral("format-text-bold"))
        ),
        QStringLiteral("Match Case"),
        this
    );
    matchCaseAct_->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_I));
    matchCaseAct_->setCheckable(true);
    matchCaseAct_->setChecked(matchCaseEnabled_);
    matchCaseAct_->setStatusTip(QStringLiteral("Match uppercase and lowercase letters exactly in file names"));
    connect(matchCaseAct_, &QAction::toggled, this, &MainWindow::setMatchCaseEnabled);
    addAction(matchCaseAct_);

    // Match Whole Word
    matchWholeWordAct_ = new QAction(
        QIcon::fromTheme(
            QStringLiteral("tools-check-spelling"),
            QIcon::fromTheme(QStringLiteral("format-text-bold"))
        ),
        QStringLiteral("Match Whole Word"),
        this
    );
    matchWholeWordAct_->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_B));
    matchWholeWordAct_->setCheckable(true);
    matchWholeWordAct_->setChecked(matchWholeWordEnabled_);
    matchWholeWordAct_->setStatusTip(QStringLiteral("Match complete words in file names"));
    connect(matchWholeWordAct_, &QAction::toggled, this, &MainWindow::setMatchWholeWordEnabled);
    addAction(matchWholeWordAct_);

    // Regex
    regexAct_ = new QAction(
        QIcon::fromTheme(
            QStringLiteral("code-context"),
            QIcon::fromTheme(QStringLiteral("code-variable"))
        ),
        QStringLiteral("Regex"),
        this
    );
    regexAct_->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_R));
    regexAct_->setCheckable(true);
    regexAct_->setChecked(regexEnabled_);
    regexAct_->setStatusTip(QStringLiteral("Interpret the search text as an RE2 regular expression"));
    regexAct_->setToolTip(
        QStringLiteral(
            "Interpret the search text as an RE2 regular expression.\n"
            "RE2 is fast and safe for interactive search, but does not support every PCRE feature."
        )
    );
    connect(regexAct_, &QAction::toggled, this, &MainWindow::setRegexEnabled);
    addAction(regexAct_);

    // Enter: Open
    auto *openAct = new QAction(QIcon::fromTheme("system-run"), "Open", this);
    openAct->setShortcuts({
        QKeySequence(Qt::Key_Return),
        QKeySequence(Qt::Key_Enter)
    });
    openAct->setObjectName("openAction");
    connect(openAct, &QAction::triggered, this, &MainWindow::openSelectedFiles);
    addAction(openAct);

    // Ctrl+Enter: Show in File Manager
    auto *showInFileManagerAct = new QAction(QIcon::fromTheme("folder-open"), "Show in File Manager", this);
    showInFileManagerAct->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_Return));
    showInFileManagerAct->setObjectName("openLocationAction");
    connect(showInFileManagerAct, &QAction::triggered, this, &MainWindow::openSelectedLocation);
    addAction(showInFileManagerAct);

    // Ctrl+C: Copy Files
    auto *copyFilesAct = new QAction(QIcon::fromTheme("edit-copy"), "Copy File", this);
    copyFilesAct->setShortcut(QKeySequence::Copy);
    copyFilesAct->setObjectName("copyFilesAction");
    connect(copyFilesAct, &QAction::triggered, this, &MainWindow::copyFiles);
    addAction(copyFilesAct);

    // Ctrl+Shift+C: Copy File Names
    auto *copyFileNamesAct = new QAction(QIcon::fromTheme("edit-copy"), "Copy File Name", this);
    copyFileNamesAct->setShortcut(QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_C));
    copyFileNamesAct->setObjectName("copyFileNamesAction");
    copyFileNamesAct->setStatusTip(QStringLiteral("Copy the selected file and folder names to the clipboard"));
    connect(copyFileNamesAct, &QAction::triggered, this, &MainWindow::copyFileNames);
    addAction(copyFileNamesAct);

    // Ctrl+Alt+C: Copy Full Paths
    auto *copyPathsAct = new QAction(QIcon::fromTheme("edit-copy-path"), "Copy Full Path", this);
    copyPathsAct->setShortcut(QKeySequence(Qt::CTRL | Qt::ALT | Qt::Key_C));
    copyPathsAct->setObjectName("copyPathsAction");
    copyPathsAct->setStatusTip(QStringLiteral("Copy the full paths of the selected items to the clipboard"));
    connect(copyPathsAct, &QAction::triggered, this, &MainWindow::copyPaths);
    addAction(copyPathsAct);

    // Copy Paths as Shell Arguments
    auto* copyPathsAsShellArgumentsAct = new QAction(
        QIcon::fromTheme(QStringLiteral("utilities-terminal")),
        QStringLiteral("Copy Path as Shell Argument"),
        this
    );
    copyPathsAsShellArgumentsAct->setObjectName(QStringLiteral("copyPathsAsShellArgumentsAction"));
    copyPathsAsShellArgumentsAct->setStatusTip(
        QStringLiteral("Copy full paths as space-separated arguments quoted for Bash, Zsh, or sh")
    );
    connect(copyPathsAsShellArgumentsAct, &QAction::triggered, this, &MainWindow::copyPathsAsShellArguments);
    addAction(copyPathsAsShellArgumentsAct);

    // Copy Parent Paths
    auto *copyParentPathsAct = new QAction(QIcon::fromTheme("edit-copy-path"), "Copy Parent Path", this);
    copyParentPathsAct->setObjectName("copyParentPathsAction");
    copyParentPathsAct->setStatusTip(
        QStringLiteral("Copy folder paths for the selected items, using each selected folder's own path")
    );
    connect(copyParentPathsAct, &QAction::triggered, this, &MainWindow::copyParentPaths);
    addAction(copyParentPathsAct);

    // Alt+Shift+F4: Open Terminal
    auto *terminalAct = new QAction(QIcon::fromTheme("utilities-terminal"), "Open Terminal Here", this);
    terminalAct->setShortcut(QKeySequence(Qt::ALT | Qt::SHIFT | Qt::Key_F4));
    terminalAct->setObjectName("openTerminalAction");
    connect(terminalAct, &QAction::triggered, this, &MainWindow::openTerminal);
    addAction(terminalAct);

    // File Menu
    auto* fileMenu = menuBar()->addMenu("File");
    fileMenu->addAction(newWindowAct);
    fileMenu->addAction(closeWindowAct);
    fileMenu->addSeparator();
    fileMenu->addAction(openAct);
    fileMenu->addAction(showInFileManagerAct);
    fileMenu->addAction(terminalAct);
    fileMenu->addSeparator();
    fileMenu->addAction(quitAct);

    // Edit Menu
    auto* editMenu = menuBar()->addMenu("Edit");
    editMenu->addAction(copyFilesAct);
    editMenu->addAction(copyFileNamesAct);
    editMenu->addAction(copyPathsAct);
    editMenu->addAction(copyPathsAsShellArgumentsAct);
    editMenu->addAction(copyParentPathsAct);

    // View Menu
    auto* viewMenu = menuBar()->addMenu(QStringLiteral("View"));
    viewMenu->addAction(showFiltersDropdownAct_);

    togglePreviewAct_ = new QAction(
        QIcon::fromTheme(
            QStringLiteral("view-preview"),
            QIcon::fromTheme(QStringLiteral("document-preview"))
        ),
        QStringLiteral("Preview Pane"),
        this
    );
    togglePreviewAct_->setShortcut(QKeySequence(Qt::ALT | Qt::Key_P));
    togglePreviewAct_->setCheckable(true);
    togglePreviewAct_->setChecked(false);
    togglePreviewAct_->setStatusTip(QStringLiteral("Show or hide the preview pane"));
    connect(togglePreviewAct_, &QAction::toggled, this, [this](bool enabled) {
        if (controller_) {
            controller_->setShowPreviewPane(enabled);
        }
    });
    addAction(togglePreviewAct_);
    viewMenu->addAction(togglePreviewAct_);

    viewMenu->addSeparator();

    // View Menu > Sort by
    auto* sortByMenu = viewMenu->addMenu(
        QIcon::fromTheme(
            QStringLiteral("view-sort"),
            QIcon::fromTheme(
                QStringLiteral("sort-name"),
                QIcon::fromTheme(QStringLiteral("format-list-unordered"))
            )
        ),
        QStringLiteral("Sort by")
    );
    sortByMenu->menuAction()->setStatusTip(QStringLiteral("Choose the result sort column and order"));

    sortColumnActionGroup_ = new QActionGroup(this);
    sortColumnActionGroup_->setExclusive(true);

    sortByNameAct_ = new QAction(QStringLiteral("Name"), this);
    sortByNameAct_->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_1));
    sortByNameAct_->setCheckable(true);
    sortByNameAct_->setStatusTip(QStringLiteral("Sort results by file name"));
    sortColumnActionGroup_->addAction(sortByNameAct_);
    addAction(sortByNameAct_);
    sortByMenu->addAction(sortByNameAct_);
    connect(sortByNameAct_, &QAction::triggered, this, [this]() {
        applySortColumnFromMenu(SearchResultColumn::Name);
    });

    sortByPathAct_ = new QAction(QStringLiteral("Path"), this);
    sortByPathAct_->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_2));
    sortByPathAct_->setCheckable(true);
    sortByPathAct_->setStatusTip(QStringLiteral("Sort results by parent path"));
    sortColumnActionGroup_->addAction(sortByPathAct_);
    addAction(sortByPathAct_);
    sortByMenu->addAction(sortByPathAct_);
    connect(sortByPathAct_, &QAction::triggered, this, [this]() {
        applySortColumnFromMenu(SearchResultColumn::Path);
    });

    sortBySizeAct_ = new QAction(QStringLiteral("Size"), this);
    sortBySizeAct_->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_3));
    sortBySizeAct_->setCheckable(true);
    sortBySizeAct_->setStatusTip(QStringLiteral("Sort results by size"));
    sortColumnActionGroup_->addAction(sortBySizeAct_);
    addAction(sortBySizeAct_);
    sortByMenu->addAction(sortBySizeAct_);
    connect(sortBySizeAct_, &QAction::triggered, this, [this]() {
        applySortColumnFromMenu(SearchResultColumn::Size);
    });

    sortByDateModifiedAct_ = new QAction(QStringLiteral("Date Modified"), this);
    sortByDateModifiedAct_->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_4));
    sortByDateModifiedAct_->setCheckable(true);
    sortByDateModifiedAct_->setStatusTip(QStringLiteral("Sort results by modified date"));
    sortColumnActionGroup_->addAction(sortByDateModifiedAct_);
    addAction(sortByDateModifiedAct_);
    sortByMenu->addAction(sortByDateModifiedAct_);
    connect(sortByDateModifiedAct_, &QAction::triggered, this, [this]() {
        applySortColumnFromMenu(SearchResultColumn::DateModified);
    });

    sortByMenu->addSeparator();

    sortOrderActionGroup_ = new QActionGroup(this);
    sortOrderActionGroup_->setExclusive(true);

    sortAscendingAct_ = new QAction(QStringLiteral("Ascending"), this);
    sortAscendingAct_->setCheckable(true);
    sortAscendingAct_->setStatusTip(QStringLiteral("Sort results in ascending order"));
    sortOrderActionGroup_->addAction(sortAscendingAct_);
    sortByMenu->addAction(sortAscendingAct_);
    connect(sortAscendingAct_, &QAction::triggered, this, [this]() {
        applySortOrderFromMenu(Qt::AscendingOrder);
    });

    sortDescendingAct_ = new QAction(QStringLiteral("Descending"), this);
    sortDescendingAct_->setCheckable(true);
    sortDescendingAct_->setStatusTip(QStringLiteral("Sort results in descending order"));
    sortOrderActionGroup_->addAction(sortDescendingAct_);
    sortByMenu->addAction(sortDescendingAct_);
    connect(sortDescendingAct_, &QAction::triggered, this, [this]() {
        applySortOrderFromMenu(Qt::DescendingOrder);
    });

    // Search Menu
    searchMenu_ = menuBar()->addMenu(QStringLiteral("Search"));
    searchMenu_->addAction(matchCaseAct_);
    searchMenu_->addAction(matchWholeWordAct_);
    searchMenu_->addAction(regexAct_);
    searchMenu_->addSeparator();
    searchMenu_->addAction(resetSearchAct);
    updateSearchMenuTitle();

    // Filter Menu
    filterMenu_ = menuBar()->addMenu(QStringLiteral("Filter"));
    rebuildFilterMenu();

    // Index Menu
    indexMenu_ = menuBar()->addMenu(QStringLiteral("Index"));
    connect(indexMenu_, &QMenu::aboutToShow, this, &MainWindow::rebuildIndexMenu);
    indexMenu_->addAction(refreshIndexesAct);
    indexMenu_->addAction(refreshStaleIndexesAct_);
    refreshIndexMenu_ = indexMenu_->addMenu(
        QIcon::fromTheme(QStringLiteral("view-refresh")),
        QStringLiteral("Refresh Index")
    );
    indexMenu_->addAction(manageIndexesAct);
    indexMenu_->addSeparator();
    indexMenu_->addAction(autoRefreshLiveUpdatesAct_);
    rebuildIndexMenu();

    refreshIndexMenu_->menuAction()->setStatusTip(QStringLiteral("Choose an individual index to refresh"));

    // Settings Menu
    auto* settingsMenu = menuBar()->addMenu(QStringLiteral("Settings"));
    settingsMenu->addAction(configureAct);

    // Help Menu
    auto* helpMenu = menuBar()->addMenu("Help");
#ifdef KERYTHING_ENABLE_MEMORY_STATS
    helpMenu->addAction(memoryStatsAct);
    helpMenu->addAction(searchBenchmarkAct);
    helpMenu->addSeparator();
#endif
    helpMenu->addAction(aboutAct);
    // ---------------------

    if (controller_) {
        connect(controller_, &AppController::searchFiltersChanged, this, [this]() {
            rebuildFilterMenu();
            rebuildFilterDropdown();
            updateSearch(searchLine_->text());
        });

        connect(controller_, &AppController::windowTitlePreferenceChanged, this, [this]() {
            updateWindowTitle(searchLine_->text());
        });

        connect(controller_, &AppController::autoRefreshResultsForLiveUpdatesChanged,
                this, [this](bool enabled) {
                    if (!autoRefreshLiveUpdatesAct_) {
                        return;
                    }

                    const QSignalBlocker blocker(autoRefreshLiveUpdatesAct_);
                    autoRefreshLiveUpdatesAct_->setChecked(enabled);
                });

        connect(controller_, &AppController::showFiltersDropdownChanged,
                this, [this](bool enabled) {
                    setFiltersDropdownVisible(enabled);
                });

        connect(controller_, &AppController::showPreviewPaneChanged,
                this, [this](bool enabled) {
                    setPreviewPaneVisible(enabled);
                });

        connect(controller_, &AppController::searchInteractionChanged,
                this, [this]() {
                    scheduleSearch(searchLine_->text());
                });

        connect(controller_, &AppController::indexesChanged,
                this, [this]() {
                    updateRefreshStaleAction();
                    if ((indexMenu_ && indexMenu_->isVisible()) ||
                        (refreshIndexMenu_ && refreshIndexMenu_->isVisible())) {
                        rebuildIndexMenu();
                    }
                });
    }

    updateActionStates();

    // Handle double-click on item in table view to open file
    connect(tableView_, &SearchResultTableView::doubleClicked, this, &MainWindow::openFile);

    // Initialize initial search chip/menu state
    rebuildFilterDropdown();
    updateSearchOptionChips();
    updateSearchMenuTitle();

    if (initialState) {
        applyNewWindowState(*initialState);
    } else {
        const int defaultSortColumn = controller_
            ? controller_->defaultSortColumn()
            : SearchResultColumn::Name;

        const Qt::SortOrder defaultSortOrder = controller_
            ? controller_->defaultSortOrder()
            : Qt::AscendingOrder;

        tableView_->horizontalHeader()->setSortIndicator(defaultSortColumn, defaultSortOrder);
        lastSortSection_ = defaultSortColumn;
        syncSortMenuActions();

        const bool defaultPreviewVisible = controller_ && controller_->showPreviewPane();
        setPreviewPaneVisible(defaultPreviewVisible);

        updateSearch(QString());
    }
}

QString MainWindow::effectiveSearchQuery(const QString& text) const
{
    QString query = text;

    if (!activeSearchFilter_.isEmpty()) {
        if (!query.trimmed().isEmpty()) {
            query += QLatin1Char(' ');
        }

        query += activeSearchFilter_;
    }

    return effectiveSearchQueryWithFilterMacros(
        query,
        controller_ ? controller_->searchFilters()
                    : std::vector<SearchFilterPreference>{}
    );
}

bool MainWindow::hideEmptySearchResults(const QString& text) const
{
    return controller_ &&
           !controller_->searchInteraction().showEmptyQueryResults &&
           effectiveSearchQuery(text).trimmed().isEmpty();
}

void MainWindow::updateWindowTitle(const QString& text)
{
    QString displayText = text.trimmed();
    QString title = QStringLiteral("Kerything");

    if ((!controller_ || controller_->showSearchTextInWindowTitles()) && !displayText.isEmpty()) {
        // Escape Qt's modified-window placeholder for literal display.
        displayText.replace(QStringLiteral("[*]"), QStringLiteral("[*][*]"));
        title = QStringLiteral("%1 - Kerything").arg(displayText);
    }

    if (windowTitle() != title) {
        setWindowTitle(title);
    }
}

void MainWindow::scheduleSearch(const QString& text)
{
    updateWindowTitle(text);
    searchDebounceTimer_.stop();

    const auto preference = controller_
        ? controller_->searchInteraction()
        : SearchInteractionPreferences{};

    const QString trimmedText = text.trimmed();

    const bool applyDelay =
        preference.debounceEnabled &&
        !trimmedText.isEmpty() &&
        !hideEmptySearchResults(text) &&
        (!preference.debounceShortQueriesOnly ||
         trimmedText.toUcs4().size() < preference.immediateSearchMinCharacters);

    if (!applyDelay) {
        updateSearch(text);
        return;
    }

    // Prevent actions on results belonging to the previous query.
    model_->setSearchResults({});

    if (previewPane_) {
        previewPane_->clearPreview(QStringLiteral("Waiting for search"));
    }

    statusBar()->showMessage(QStringLiteral("Waiting for typing to finish…"));
    searchDebounceTimer_.start(preference.debounceDelayMs);
}

void MainWindow::updateSearch(const QString &text) {
    updateWindowTitle(text);

    // Explicit searches, such as filter changes, replace pending typing searches.
    searchDebounceTimer_.stop();

    if (hideEmptySearchResults(text)) {
        liveStructuralRefreshDirty_ = false;
        liveMetadataRefreshDirty_ = false;

        model_->setSearchHighlightTerms(
            {}, false, matchCaseEnabled_, matchWholeWordEnabled_, regexEnabled_);
        model_->setSearchResults({});

        if (previewPane_) {
            previewPane_->clearPreview(QStringLiteral("Type to search"));
        }

        statusBar()->showMessage(QStringLiteral("Type to search"));
        return;
    }

    if (shouldDeferLiveRefresh()) {
        liveStructuralRefreshDirty_ = true;
        return;
    }

    liveStructuralRefreshDirty_ = false;
    liveMetadataRefreshDirty_ = false;

    if (model_) {
        const QString regexHighlightPattern = regexEnabled_
            ? regexHighlightPatternForSearchText(
                text,
                controller_ ? controller_->searchFilters() : std::vector<SearchFilterPreference>{}
            )
            : QString();

        const QStringList highlightTerms =
            regexEnabled_
                ? (regexHighlightPattern.isEmpty()
                    ? QStringList{}
                    : QStringList{ regexHighlightPattern })
                : highlightTermsForSearchText(text);

        model_->setSearchHighlightTerms(
            highlightTerms,
            controller_ && controller_->showHighlightedSearchTerms(),
            matchCaseEnabled_,
            matchWholeWordEnabled_,
            regexEnabled_
        );
    }

    auto start1 = std::chrono::steady_clock::now();

    const std::vector<IndexController::RecordHandle> selectedHandles =
        captureSelectedRecordHandles();
    const std::optional<IndexController::RecordHandle> currentHandle =
        captureCurrentRecordHandle();

    const QString effectiveQuery = effectiveSearchQuery(text);

    std::vector<IndexController::RecordHandle> results;

    if (regexEnabled_) {
        const IndexController::SearchOptions regexOptions{
            .matchCase = matchCaseEnabled_,
            .matchWholeWord = false,
            .useRegex = true
        };

        IndexController::RegexSearchResult regexResult =
            controller_->indexController()->performRegexSearchWithError(
                effectiveQuery.toStdString(),
                regexOptions
            );

        if (regexResult.errorText) {
            auto end1 = std::chrono::steady_clock::now();

            if (model_) {
                model_->setSearchHighlightTerms(
                    {},
                    false,
                    matchCaseEnabled_,
                    false,
                    true
                );
            }

            model_->setSortedSearchResults(
                {},
                tableView_->horizontalHeader()->sortIndicatorSection(),
                tableView_->horizontalHeader()->sortIndicatorOrder()
            );

            restoreSelectedRecordHandles(selectedHandles, currentHandle);

            std::chrono::duration<double> elapsed1 = end1 - start1;

            statusBar()->showMessage(
                QStringLiteral("Invalid regex: %1 (checked in %2s)")
                    .arg(*regexResult.errorText)
                    .arg(elapsed1.count(), 0, 'f', 4)
            );

            return;
        }

        results = std::move(regexResult.records);
    } else {
        results = controller_->indexController()->performTrigramSearch(
            effectiveQuery.toStdString(),
            IndexController::SearchOptions{
                .matchCase = matchCaseEnabled_,
                .matchWholeWord = matchWholeWordEnabled_,
                .useRegex = false
            }
        );
    }

    auto end1 = std::chrono::steady_clock::now();

    auto start2 = std::chrono::steady_clock::now();
    const int sortCol = tableView_->horizontalHeader()->sortIndicatorSection();
    const Qt::SortOrder sortOrder = tableView_->horizontalHeader()->sortIndicatorOrder();

    model_->setSortedSearchResults(
        std::move(results),
        sortCol,
        sortOrder
    );
    restoreSelectedRecordHandles(selectedHandles, currentHandle);
    auto end2 = std::chrono::steady_clock::now();

    std::chrono::duration<double> elapsed1 = end1 - start1;
    std::chrono::duration<double> elapsed2 = end2 - start2;
    std::chrono::duration<double> elapsed = end2 - start1;

    // Update status bar
    statusBar()->showMessage(QString("%L1 objects found in %2s (search: %3s, sort: %4s)")
        .arg(model_->rowCount())
        .arg(elapsed.count(), 0, 'f', 4)
        .arg(elapsed1.count(), 0, 'f', 4)
        .arg(elapsed2.count(), 0, 'f', 4));
}

void MainWindow::focusSearch()
{
    searchLine_->setFocus();
    searchLine_->selectAll();
}

int MainWindow::hoveredRow() const {
    return hoveredRow_;
}

int MainWindow::resultCount() const
{
    return model_ ? model_->rowCount() : 0;
}

MainWindow::NewWindowState MainWindow::newWindowState() const
{
    const auto* header = tableView_ ? tableView_->horizontalHeader() : nullptr;

    std::vector<int> columnWidths;
    columnWidths.reserve(SearchResultColumn::Count);

    for (int column = 0; column < SearchResultColumn::Count; ++column) {
        columnWidths.push_back(tableView_ ? tableView_->columnWidth(column) : 0);
    }

    return NewWindowState{
        .activeSearchFilterId = activeSearchFilterId_,
        .activeSearchFilterName = activeSearchFilterName_,
        .activeSearchFilter = activeSearchFilter_,
        .searchText = searchLine_ ? searchLine_->text() : QString(),
        .windowSize = size(),
        .columnWidths = std::move(columnWidths),
        .splitterSizes = mainSplitter_ ? mainSplitter_->sizes() : QList<int>{},
        .sortColumn = header ? header->sortIndicatorSection() : SearchResultColumn::Name,
        .sortOrder = header ? header->sortIndicatorOrder() : Qt::AscendingOrder,
        .matchCaseEnabled = matchCaseEnabled_,
        .matchWholeWordEnabled = matchWholeWordEnabled_,
        .regexEnabled = regexEnabled_,
    };
}

void MainWindow::applyNewWindowState(const NewWindowState& state)
{
    activeSearchFilterId_ = state.activeSearchFilterId;
    activeSearchFilterName_ = state.activeSearchFilterName;
    activeSearchFilter_ = state.activeSearchFilter;

    matchCaseEnabled_ = state.matchCaseEnabled;
    matchWholeWordEnabled_ = state.matchWholeWordEnabled;
    regexEnabled_ = state.regexEnabled;

    setPreviewPaneVisible(controller_ && controller_->showPreviewPane());
    if (controller_ && controller_->showPreviewPane() && !state.splitterSizes.isEmpty() && mainSplitter_) {
        mainSplitter_->setSizes(state.splitterSizes);
    }

    if (matchCaseAct_) {
        const QSignalBlocker blocker(matchCaseAct_);
        matchCaseAct_->setChecked(matchCaseEnabled_);
    }

    if (matchWholeWordAct_) {
        const QSignalBlocker blocker(matchWholeWordAct_);
        matchWholeWordAct_->setChecked(matchWholeWordEnabled_);
        matchWholeWordAct_->setEnabled(!regexEnabled_);
        matchWholeWordAct_->setStatusTip(
            regexEnabled_
                ? QStringLiteral("Match Whole Word is unavailable while Regex is enabled")
                : QStringLiteral("Match complete words in file names")
        );
    }

    if (regexAct_) {
        const QSignalBlocker blocker(regexAct_);
        regexAct_->setChecked(regexEnabled_);
    }

    rebuildFilterMenu();
    syncFilterDropdownSelection();
    updateSearchOptionChips();
    updateSearchMenuTitle();
    updateSearchLineFilterHint();

    if (tableView_ && tableView_->horizontalHeader()) {
        tableView_->horizontalHeader()->setSortIndicator(state.sortColumn, state.sortOrder);
        lastSortSection_ = state.sortColumn;
        syncSortMenuActions();

        if (static_cast<int>(state.columnWidths.size()) == SearchResultColumn::Count) {
            for (int column = 0; column < SearchResultColumn::Count; ++column) {
                if (state.columnWidths[column] > 0) {
                    tableView_->setColumnWidth(column, state.columnWidths[column]);
                }
            }
        }
    }

    if (!searchLine_) {
        updateSearch(QString());
        return;
    }

    if (searchLine_->text() == state.searchText) {
        updateSearch(state.searchText);
    } else {
        searchLine_->setText(state.searchText);
    }
}

int MainWindow::preferredLiveRefreshIntervalMs() const
{
    const int rows = resultCount();

    if (rows >= 2'000'000) {
        return 2000;
    }

    if (rows >= 1'000'000) {
        return 1500;
    }

    return 1000;
}

bool MainWindow::shouldDeferLiveRefresh() const
{
    if (!isVisible() ||
        isMinimized() ||
        windowState().testFlag(Qt::WindowMinimized)) {
        return true;
    }

    const QWindow* nativeWindow = windowHandle();

    if (!nativeWindow) {
        return false;
    }

    const QWindow::Visibility visibility = nativeWindow->visibility();

    if (visibility == QWindow::Hidden ||
        visibility == QWindow::Minimized) {
        return true;
    }

    return !nativeWindow->isExposed();
}

void MainWindow::refresh() {
    if (searchDebounceTimer_.isActive()) {
        liveStructuralRefreshDirty_ = true;
        return;
    }

    if (shouldDeferLiveRefresh()) {
        markLiveStructuralRefreshDirty();
        return;
    }

    liveStructuralRefreshDirty_ = false;
    liveMetadataRefreshDirty_ = false;

    updateSearch(searchLine_->text());
}

void MainWindow::refreshLiveMetadata()
{
    if (shouldDeferLiveRefresh()) {
        markLiveMetadataRefreshDirty();
        return;
    }

    liveMetadataRefreshDirty_ = false;

    if (!model_ || !tableView_ || model_->rowCount() <= 0) {
        return;
    }

    const int sortColumn = tableView_->horizontalHeader()->sortIndicatorSection();
    const Qt::SortOrder sortOrder = tableView_->horizontalHeader()->sortIndicatorOrder();

    if (sortColumn == SearchResultColumn::Size ||
        sortColumn == SearchResultColumn::DateModified) {
        const std::vector<IndexController::RecordHandle> selectedHandles =
            captureSelectedRecordHandles();
        const std::optional<IndexController::RecordHandle> currentHandle =
            captureCurrentRecordHandle();

        // Metadata-only updates can affect Size and Modified Date ordering, but
        // they do not affect search membership. Re-sort the existing result set
        // instead of doing a full refresh/search.
        model_->sort(sortColumn, sortOrder);
        restoreSelectedRecordHandles(selectedHandles, currentHandle);
        return;
    }

    const QRect visibleRect = tableView_->viewport()->rect();
    int firstVisibleRow = tableView_->rowAt(visibleRect.top());
    int lastVisibleRow = tableView_->rowAt(visibleRect.bottom());

    if (firstVisibleRow < 0) {
        firstVisibleRow = tableView_->indexAt(QPoint(0, 0)).row();
    }

    if (lastVisibleRow < 0) {
        lastVisibleRow = tableView_->indexAt(QPoint(0, visibleRect.bottom())).row();
    }

    if (firstVisibleRow < 0) {
        firstVisibleRow = 0;
    }

    if (lastVisibleRow < 0) {
        lastVisibleRow = std::min(model_->rowCount() - 1, firstVisibleRow + 100);
    }

    model_->notifyRowsDataChanged(firstVisibleRow, lastVisibleRow);
    updatePreview();
}

void MainWindow::refreshSearchHighlighting()
{
    if (searchDebounceTimer_.isActive()) {
        return;
    }

    if (!model_ || !searchLine_) {
        return;
    }

    const QString searchText = searchLine_->text();
    const QString regexHighlightPattern = regexEnabled_
        ? regexHighlightPatternForSearchText(
            searchText,
            controller_ ? controller_->searchFilters() : std::vector<SearchFilterPreference>{}
        )
        : QString();

    const QStringList highlightTerms =
        regexEnabled_
            ? (regexHighlightPattern.isEmpty()
                ? QStringList{}
                : QStringList{ regexHighlightPattern })
            : highlightTermsForSearchText(searchText);

    model_->setSearchHighlightTerms(
        highlightTerms,
        controller_ && controller_->showHighlightedSearchTerms(),
        matchCaseEnabled_,
        matchWholeWordEnabled_,
        regexEnabled_
    );

    if (tableView_ && tableView_->viewport()) {
        tableView_->viewport()->update();
    }
}

void MainWindow::markLiveStructuralRefreshDirty()
{
    liveStructuralRefreshDirty_ = true;
}

void MainWindow::markLiveMetadataRefreshDirty()
{
    liveMetadataRefreshDirty_ = true;
}

void MainWindow::trimSortScratch()
{
    if (model_) {
        model_->trimSortScratch();
    }
}

void MainWindow::resetSearchStateAndFocus()
{
    activeSearchFilterId_.clear();
    activeSearchFilterName_.clear();
    activeSearchFilter_.clear();

    matchCaseEnabled_ = false;
    matchWholeWordEnabled_ = false;
    regexEnabled_ = false;

    if (matchCaseAct_) {
        const QSignalBlocker blocker(matchCaseAct_);
        matchCaseAct_->setChecked(false);
    }

    if (matchWholeWordAct_) {
        const QSignalBlocker blocker(matchWholeWordAct_);
        matchWholeWordAct_->setChecked(false);
        matchWholeWordAct_->setEnabled(true);
        matchWholeWordAct_->setStatusTip(QStringLiteral("Match complete words in file names"));
    }

    if (regexAct_) {
        const QSignalBlocker blocker(regexAct_);
        regexAct_->setChecked(false);
    }

    rebuildFilterMenu();
    syncFilterDropdownSelection();
    updateSearchOptionChips();
    updateSearchMenuTitle();
    updateSearchLineFilterHint();

    if (!searchLine_) {
        updateSearch(QString());
        return;
    }

    if (searchLine_->text().isEmpty()) {
        updateSearch(QString());
    } else {
        searchLine_->clear();
    }

    searchLine_->setFocus();
    showTemporaryStatus(QStringLiteral("Search reset"), 2500);
}

void MainWindow::openNewWindowFromThisWindow()
{
    if (controller_) {
        controller_->openNewWindow(this);
    }
}

bool MainWindow::event(QEvent* event)
{
    const bool handled = QMainWindow::event(event);

    switch (event->type()) {
        case QEvent::Show:
        case QEvent::WindowActivate:
        case QEvent::Expose:
            refreshDirtyLiveUpdatesIfNeeded();
            break;

        default:
            break;
    }

    return handled;
}

void MainWindow::changeEvent(QEvent* event)
{
    QMainWindow::changeEvent(event);

    if (event->type() != QEvent::WindowStateChange) {
        return;
    }

    refreshDirtyLiveUpdatesIfNeeded();
}

void MainWindow::closeEvent(QCloseEvent* event)
{
    if (controller_) {
        controller_->maybeShowCloseToTrayNoticeForClosingWindow(this);
    }

    QMainWindow::closeEvent(event);
}

void MainWindow::rebuildFilterMenu()
{
    if (!filterMenu_) {
        return;
    }

    filterMenu_->clear();

    auto* filterActionGroup = new QActionGroup(filterMenu_);
    filterActionGroup->setExclusive(true);

    auto* allFilterAction = new QAction(QStringLiteral("All"), filterMenu_);
    allFilterAction->setCheckable(true);
    allFilterAction->setChecked(activeSearchFilterId_.isEmpty());
    allFilterAction->setStatusTip(QStringLiteral("Clear the active filter and search all item types"));
    filterActionGroup->addAction(allFilterAction);
    filterMenu_->addAction(allFilterAction);

    connect(allFilterAction, &QAction::triggered, this, [this]() {
        applySearchFilter(QString(), QString(), QString());
    });

    auto* foldersFilterAction = new QAction(QStringLiteral("Folders"), filterMenu_);
    foldersFilterAction->setCheckable(true);
    foldersFilterAction->setStatusTip(QStringLiteral("folder:"));
    foldersFilterAction->setToolTip(QStringLiteral("folder:"));
    foldersFilterAction->setChecked(activeSearchFilterId_ == QStringLiteral("builtin-folders"));
    filterActionGroup->addAction(foldersFilterAction);
    filterMenu_->addAction(foldersFilterAction);

    connect(foldersFilterAction, &QAction::triggered, this, [this]() {
        applySearchFilter(
            QStringLiteral("builtin-folders"),
            QStringLiteral("Folders"),
            QStringLiteral("folder:")
        );
    });

    auto* filesFilterAction = new QAction(QStringLiteral("Files"), filterMenu_);
    filesFilterAction->setCheckable(true);
    filesFilterAction->setStatusTip(QStringLiteral("files:"));
    filesFilterAction->setToolTip(QStringLiteral("files:"));
    filesFilterAction->setChecked(activeSearchFilterId_ == QStringLiteral("builtin-files"));
    filterActionGroup->addAction(filesFilterAction);
    filterMenu_->addAction(filesFilterAction);

    connect(filesFilterAction, &QAction::triggered, this, [this]() {
        applySearchFilter(
            QStringLiteral("builtin-files"),
            QStringLiteral("Files"),
            QStringLiteral("files:")
        );
    });

    filterMenu_->addSeparator();

    bool activeFilterStillExists =
        activeSearchFilterId_.isEmpty() ||
        activeSearchFilterId_ == QStringLiteral("builtin-folders") ||
        activeSearchFilterId_ == QStringLiteral("builtin-files");

    const std::vector<SearchFilterPreference> filters =
        controller_ ? controller_->searchFilters() : std::vector<SearchFilterPreference>{};

    for (const SearchFilterPreference& filter : filters) {
        auto* filterAction = new QAction(menuTextFromUserText(filter.name), filterMenu_);
        filterAction->setCheckable(true);

        const QString macroTip = filter.macro.trimmed().isEmpty()
            ? QString()
            : QStringLiteral("\nMacro: %1:").arg(filter.macro.trimmed());

        filterAction->setStatusTip(filter.query + macroTip);
        filterAction->setToolTip(filter.query + macroTip);

        if (filter.id == activeSearchFilterId_) {
            filterAction->setChecked(true);
            activeSearchFilterName_ = filter.name;
            activeSearchFilter_ = filter.query;
            activeFilterStillExists = true;
        }

        filterActionGroup->addAction(filterAction);
        filterMenu_->addAction(filterAction);

        connect(filterAction, &QAction::triggered, this, [this, filter]() {
            applySearchFilter(filter.id, filter.name, filter.query);
        });
    }

    if (!activeFilterStillExists) {
        activeSearchFilterId_.clear();
        activeSearchFilterName_.clear();
        activeSearchFilter_.clear();
        allFilterAction->setChecked(true);
    }

    filterMenu_->addSeparator();

    saveSearchFilterAction_ = new QAction(
        QStringLiteral("Save Current Search as Filter..."),
        filterMenu_
    );
    saveSearchFilterAction_->setStatusTip(QStringLiteral("Save the current search text as a reusable filter"));
    saveSearchFilterAction_->setEnabled(searchLine_ && !searchLine_->text().trimmed().isEmpty());
    connect(saveSearchFilterAction_, &QAction::triggered, this, [this]() {
        if (!controller_ || !searchLine_) {
            return;
        }

        SaveSearchFilterDialog dialog(
            searchLine_->text(),
            controller_->searchFilters(),
            this
        );

        if (dialog.exec() == QDialog::Accepted) {
            controller_->addSearchFilter(dialog.searchFilter());
        }
    });
    filterMenu_->addAction(saveSearchFilterAction_);

    auto* manageFiltersAction = new QAction(QStringLiteral("Manage Filters..."), filterMenu_);
    manageFiltersAction->setStatusTip(QStringLiteral("Add, edit, or remove saved search filters"));
    connect(manageFiltersAction, &QAction::triggered, this, [this]() {
        if (controller_) {
            controller_->showPreferencesDialog(PreferencesDialogPage::Filters);
        }
    });
    filterMenu_->addAction(manageFiltersAction);

    updateSearchLineFilterHint();
    rebuildFilterDropdown();
}

void MainWindow::rebuildFilterDropdown()
{
    if (!filterDropdown_) {
        return;
    }

    const QSignalBlocker blocker(filterDropdown_);

    filterDropdown_->clear();

    filterDropdown_->addItem(QStringLiteral("All"));
    filterDropdown_->setItemData(0, QString(), FilterDropdownIdRole);
    filterDropdown_->setItemData(0, QString(), FilterDropdownNameRole);
    filterDropdown_->setItemData(0, QString(), FilterDropdownQueryRole);
    filterDropdown_->setItemData(0, FilterDropdownKindFilter, FilterDropdownKindRole);

    filterDropdown_->addItem(QStringLiteral("Folders"));
    filterDropdown_->setItemData(1, QStringLiteral("builtin-folders"), FilterDropdownIdRole);
    filterDropdown_->setItemData(1, QStringLiteral("Folders"), FilterDropdownNameRole);
    filterDropdown_->setItemData(1, QStringLiteral("folder:"), FilterDropdownQueryRole);
    filterDropdown_->setItemData(1, QStringLiteral("folder:"), Qt::ToolTipRole);
    filterDropdown_->setItemData(1, FilterDropdownKindFilter, FilterDropdownKindRole);

    filterDropdown_->addItem(QStringLiteral("Files"));
    filterDropdown_->setItemData(2, QStringLiteral("builtin-files"), FilterDropdownIdRole);
    filterDropdown_->setItemData(2, QStringLiteral("Files"), FilterDropdownNameRole);
    filterDropdown_->setItemData(2, QStringLiteral("files:"), FilterDropdownQueryRole);
    filterDropdown_->setItemData(2, QStringLiteral("files:"), Qt::ToolTipRole);
    filterDropdown_->setItemData(2, FilterDropdownKindFilter, FilterDropdownKindRole);

    const std::vector<SearchFilterPreference> filters =
        controller_ ? controller_->searchFilters() : std::vector<SearchFilterPreference>{};

    for (const SearchFilterPreference& filter : filters) {
        filterDropdown_->addItem(filter.name);

        const QString macroTip = filter.macro.trimmed().isEmpty()
            ? filter.query
            : QStringLiteral("%1\nMacro: %2:").arg(filter.query, filter.macro.trimmed());

        const int index = filterDropdown_->count() - 1;
        filterDropdown_->setItemData(index, filter.id, FilterDropdownIdRole);
        filterDropdown_->setItemData(index, filter.name, FilterDropdownNameRole);
        filterDropdown_->setItemData(index, filter.query, FilterDropdownQueryRole);
        filterDropdown_->setItemData(index, macroTip, Qt::ToolTipRole);
        filterDropdown_->setItemData(index, FilterDropdownKindFilter, FilterDropdownKindRole);
    }

    filterDropdown_->addItem(QStringLiteral("  Manage Filters..."));

    const int manageIndex = filterDropdown_->count() - 1;
    filterDropdown_->setItemData(manageIndex, FilterDropdownKindManageFilters, FilterDropdownKindRole);
    filterDropdown_->setItemData(
        manageIndex,
        QStringLiteral("Open the Filters page in Preferences"),
        Qt::ToolTipRole
    );

    QFont manageFont = filterDropdown_->font();
    manageFont.setItalic(true);
    filterDropdown_->setItemData(manageIndex, manageFont, Qt::FontRole);
    filterDropdown_->setItemData(
        manageIndex,
        filterDropdown_->palette().brush(QPalette::PlaceholderText),
        Qt::ForegroundRole
    );

    syncFilterDropdownSelection();
}

void MainWindow::setFiltersDropdownVisible(bool visible)
{
    if (showFiltersDropdownAct_ && showFiltersDropdownAct_->isChecked() != visible) {
        const QSignalBlocker blocker(showFiltersDropdownAct_);
        showFiltersDropdownAct_->setChecked(visible);
    }

    if (filterDropdown_) {
        filterDropdown_->setVisible(visible);
    }
}

void MainWindow::syncFilterDropdownSelection()
{
    if (!filterDropdown_) {
        return;
    }

    for (int index = 0; index < filterDropdown_->count(); ++index) {
        if (filterDropdown_->itemData(index, FilterDropdownIdRole).toString() == activeSearchFilterId_) {
            filterDropdown_->setCurrentIndex(index);
            return;
        }
    }

    filterDropdown_->setCurrentIndex(0);
}

void MainWindow::applySearchFilter(const QString& filterId, const QString& filterName, const QString& queryFragment)
{
    activeSearchFilterId_ = filterId;
    activeSearchFilterName_ = filterName;
    activeSearchFilter_ = queryFragment;
    rebuildFilterMenu();
    syncFilterDropdownSelection();
    updateSearch(searchLine_->text());

    if (queryFragment.isEmpty()) {
        showTemporaryStatus(QStringLiteral("Filter cleared"), 2500);
    } else {
        showTemporaryStatus(QStringLiteral("Filter applied: %1").arg(filterName), 3500);
    }
}

void MainWindow::updateSearchLineFilterHint()
{
    if (!searchLine_) {
        return;
    }

    if (activeSearchFilter_.isEmpty()) {
        searchLine_->setPlaceholderText(
            regexEnabled_
                ? QStringLiteral("Search with regex...")
                : QStringLiteral("Search...")
        );
        searchLine_->setToolTip(
            regexEnabled_
                ? QStringLiteral(
                    "Search indexed file names using RE2 regular expressions.\n"
                    "The Match Case option controls regex case sensitivity.\n\n"
                    "Examples:\n"
                    "  \\.cpp$                  files ending in .cpp\n"
                    "  screenshot[0-9]{4}      screenshot followed by four digits\n"
                    "  holiday\\.(png|jpg)$     holiday image files\n"
                    "  .*(draft|final)\\.pdf$   draft or final PDFs\n\n"
                    "Filters such as files:, folders:, ext:mp4, ext:wav;mp3, or a custom filter macro such as audio: can still be used."
                )
                : QStringLiteral(
                    "Search indexed file names.\n\n"
                    "Use spaces for AND search:\n"
                    "  my holiday       matches names containing both words anywhere\n\n"
                    "Use double quotes for exact phrases:\n"
                    "  \"my holiday\"     matches that exact substring\n"
                    "  \" \"              matches names containing a space\n\n"
                    "Use \\\" to search for a literal quote character.\n\n"
                    "You can use filters such as files:, folders:, ext:mp4, ext:wav;mp3, or a custom filter macro such as audio:."
                )
        );
        updateFilterChip();
        updateFilterMenuTitle();
        return;
    }

    if (activeSearchFilterId_ == QStringLiteral("builtin-folders")) {
        searchLine_->setPlaceholderText(
            regexEnabled_
                ? QStringLiteral("Search folders with regex...")
                : QStringLiteral("Search folders...")
        );
    } else if (activeSearchFilterId_ == QStringLiteral("builtin-files")) {
        searchLine_->setPlaceholderText(
            regexEnabled_
                ? QStringLiteral("Search files with regex...")
                : QStringLiteral("Search files...")
        );
    } else {
        searchLine_->setPlaceholderText(
            regexEnabled_
                ? QStringLiteral("Search files in %1 with regex...").arg(activeSearchFilterName_)
                : QStringLiteral("Search files in %1...").arg(activeSearchFilterName_)
        );
    }

    searchLine_->setToolTip(
        regexEnabled_
            ? QStringLiteral(
                "Active filter: %1\n"
                "Query fragment: %2\n\n"
                "Search text is interpreted as an RE2 regular expression."
            ).arg(
                activeSearchFilterName_,
                activeSearchFilter_
            )
            : QStringLiteral(
                "Active filter: %1\n"
                "Query fragment: %2\n\n"
                "Use double quotes for exact phrases, e.g. \"my holiday\".\n"
                "Use \" \" to search for names containing spaces."
            ).arg(
                activeSearchFilterName_,
                activeSearchFilter_
            )
    );

    updateFilterChip();
    updateFilterMenuTitle();
}

void MainWindow::updateFilterChip()
{
    if (!filterChip_) {
        updateChipSpacing();
        return;
    }

    if (activeSearchFilter_.isEmpty()) {
        filterChip_->hide();
        filterChip_->setText(QString());
        filterChip_->setToolTip(QString());
        filterChip_->setStatusTip(QStringLiteral("No filter is active"));
        updateChipSpacing();
        return;
    }

    filterChip_->setText(QStringLiteral("%1  ×").arg(menuTextFromUserText(activeSearchFilterName_)));
    filterChip_->setToolTip(
        QStringLiteral(
            "Active filter: %1\n"
            "Query fragment: %2\n\n"
            "Click to clear this filter."
        ).arg(
            activeSearchFilterName_,
            activeSearchFilter_
        )
    );
    filterChip_->setStatusTip(QStringLiteral("Click to clear filter: %1").arg(activeSearchFilterName_));
    filterChip_->show();

    updateChipSpacing();
}

void MainWindow::updateFilterMenuTitle()
{
    if (!filterMenu_) {
        return;
    }

    if (activeSearchFilter_.isEmpty()) {
        filterMenu_->setTitle(QStringLiteral("Filter"));
        filterMenu_->menuAction()->setToolTip(QString());
        filterMenu_->menuAction()->setStatusTip(QString());
        return;
    }

    filterMenu_->setTitle(QStringLiteral("Filter ●"));
    filterMenu_->menuAction()->setToolTip(
        QStringLiteral("Active filter: %1").arg(activeSearchFilterName_)
    );
    filterMenu_->menuAction()->setStatusTip(
        QStringLiteral("Active filter: %1").arg(activeSearchFilterName_)
    );
}

void MainWindow::updateSearchOptionChips()
{
    if (matchCaseChip_) {
        if (matchCaseEnabled_) {
            matchCaseChip_->setText(QStringLiteral("Case  ×"));
            matchCaseChip_->setToolTip(
                QStringLiteral(
                    "Search option enabled: Match Case\n\n"
                    "Click to turn off Match Case."
                )
            );
            matchCaseChip_->setStatusTip(QStringLiteral("Click to turn off Match Case"));
            matchCaseChip_->show();
        } else {
            matchCaseChip_->hide();
            matchCaseChip_->setText(QString());
            matchCaseChip_->setToolTip(QString());
            matchCaseChip_->setStatusTip(QStringLiteral("Match Case is off"));
        }
    }

    if (matchWholeWordChip_) {
        if (matchWholeWordEnabled_) {
            matchWholeWordChip_->setText(QStringLiteral("Whole Word  ×"));
            matchWholeWordChip_->setToolTip(
                QStringLiteral(
                    "Search option enabled: Match Whole Word\n\n"
                    "Click to turn off Match Whole Word."
                )
            );
            matchWholeWordChip_->setStatusTip(QStringLiteral("Click to turn off Match Whole Word"));
            matchWholeWordChip_->show();
        } else {
            matchWholeWordChip_->hide();
            matchWholeWordChip_->setText(QString());
            matchWholeWordChip_->setToolTip(QString());
            matchWholeWordChip_->setStatusTip(QStringLiteral("Match Whole Word is off"));
        }
    }

    if (regexChip_) {
        if (regexEnabled_) {
            regexChip_->setText(QStringLiteral("Regex  ×"));
            regexChip_->setToolTip(
                QStringLiteral(
                    "Search option enabled: Regex\n\n"
                    "Click to turn off Regex."
                )
            );
            regexChip_->setStatusTip(QStringLiteral("Click to turn off Regex"));
            regexChip_->show();
        } else {
            regexChip_->hide();
            regexChip_->setText(QString());
            regexChip_->setToolTip(QString());
            regexChip_->setStatusTip(QStringLiteral("Regex is off"));
        }
    }

    updateChipSpacing();
}

void MainWindow::updateSearchMenuTitle()
{
    if (!searchMenu_) {
        return;
    }

    QStringList activeOptions;

    if (matchCaseEnabled_) {
        activeOptions << QStringLiteral("Match Case");
    }

    if (matchWholeWordEnabled_) {
        activeOptions << QStringLiteral("Match Whole Word");
    }

    if (regexEnabled_) {
        activeOptions << QStringLiteral("Regex");
    }

    if (activeOptions.isEmpty()) {
        searchMenu_->setTitle(QStringLiteral("Search"));
        searchMenu_->menuAction()->setToolTip(QString());
        searchMenu_->menuAction()->setStatusTip(QString());
        return;
    }

    const QString activeText = activeOptions.join(QStringLiteral(", "));

    searchMenu_->setTitle(QStringLiteral("Search ●"));
    searchMenu_->menuAction()->setToolTip(
        QStringLiteral("Active search options: %1").arg(activeText)
    );
    searchMenu_->menuAction()->setStatusTip(
        QStringLiteral("Active search options: %1").arg(activeText)
    );
}

void MainWindow::updateChipSpacing()
{
    const QList<QToolButton*> chips = {
        matchCaseChip_,
        matchWholeWordChip_,
        regexChip_,
        filterChip_
    };

    const int chipHeight = std::max(
        12,
        (statusLabel_ ? statusLabel_->fontMetrics().height() : fontMetrics().height()) - 2
    );

    bool anyShownChip = false;

    for (QToolButton* chip : chips) {
        if (!chip) {
            continue;
        }

        anyShownChip = anyShownChip || !chip->isHidden();

        chip->setStyleSheet(QStringLiteral(
            "QToolButton {"
            "  background: palette(midlight);"
            "  color: palette(window-text);"
            "  border: 1px solid palette(midlight);"
            "  border-radius: 4px;"
            "  padding: 0px 7px;"
            "  margin-left: 0px;"
            "  margin-right: 0px;"
            "  min-height: %1px;"
            "  max-height: %1px;"
            "}"
            "QToolButton:hover {"
            "  background: palette(midlight);"
            "  color: palette(window-text);"
            "  border: 1px solid palette(highlight);"
            "}"
            "QToolButton:pressed {"
            "  background: palette(alternate-base);"
            "  color: palette(window-text);"
            "  border: 1px solid palette(highlight);"
            "}"
        ).arg(chipHeight));
    }

    if (chipContainer_) {
        chipContainer_->setVisible(anyShownChip);
    }

    statusLabel_->setStyleSheet(
        anyShownChip
            ? QStringLiteral(
                "QLabel {"
                "  margin-right: 0px;"
                "}"
            )
            : QStringLiteral(
                "QLabel {"
                "  margin-right: 6px;"
                "}"
            )
    );
}

void MainWindow::refreshDirtyLiveUpdatesIfNeeded()
{
    if (shouldDeferLiveRefresh()) {
        return;
    }

    if (liveStructuralRefreshDirty_) {
        refresh();
        return;
    }

    if (liveMetadataRefreshDirty_) {
        refreshLiveMetadata();
    }
}

void MainWindow::setPreviewPaneVisible(bool visible)
{
    if (togglePreviewAct_ && togglePreviewAct_->isChecked() != visible) {
        const QSignalBlocker blocker(togglePreviewAct_);
        togglePreviewAct_->setChecked(visible);
    }

    if (previewPane_) {
        previewPane_->setVisible(visible);
        if (visible) {
            if (mainSplitter_) {
                QList<int> sizes = mainSplitter_->sizes();
                int total = 0;
                if (sizes.size() >= 2) {
                    total = sizes[0] + sizes[1];
                }
                if (total <= 0) {
                    total = width() > 0 ? width() : 1200;
                }

                // If the pane was collapsed or uninitialized, assign proper width
                if (sizes.size() < 2 || sizes[1] <= 0) {
                    const int previewWidth = std::max(280, total / 3);
                    mainSplitter_->setSizes({total - previewWidth, previewWidth});
                }
            }
            updatePreview();
        }
    }
}

void MainWindow::updateSelectionSummary()
{
    const auto summary = model_->selectionSummary(tableView_->selectionModel()->selection());
    const QLocale locale;
    QString text;
    if (summary.fileCount > 0) {
        text = QStringLiteral("%1 %2")
            .arg(locale.toString(summary.fileCount),
                 summary.fileCount == 1 ? QStringLiteral("file") : QStringLiteral("files"));
    }
    if (summary.folderCount > 0) {
        if (!text.isEmpty()) {
            text += QStringLiteral(" and ");
        }
        text += QStringLiteral("%1 %2")
            .arg(locale.toString(summary.folderCount),
                 summary.folderCount == 1 ? QStringLiteral("folder") : QStringLiteral("folders"));
    }
    if (!text.isEmpty()) {
        text += QStringLiteral(" selected");
        if (summary.fileCount > 0) {
            text += summary.folderCount > 0 ? QStringLiteral(" · Files: ") : QStringLiteral(" · ");
            text += locale.formattedDataSize(static_cast<qint64>(summary.fileBytes), 1,
                                             QLocale::DataSizeIecFormat);
        }
    }
    selectionSummaryLabel_->setText(text);
    selectionSummaryLabel_->setVisible(!text.isEmpty());
}

void MainWindow::updatePreview()
{
    if (previewUpdatePending_) {
        return;
    }
    // Model resets and selection restoration must settle before inspecting selection.
    previewUpdatePending_ = true;
    QTimer::singleShot(0, this, [this] {
        previewUpdatePending_ = false;
        updateSelectedPreview();
    });
}

void MainWindow::updateSelectedPreview()
{
    if (!previewPane_ || !previewPane_->isVisible()) {
        return;
    }

    if (!tableView_ || !tableView_->selectionModel() || !model_) {
        previewPane_->clearPreview(QStringLiteral("No item selected"));
        return;
    }

    const QModelIndexList selectedRows = tableView_->selectionModel()->selectedRows();
    if (selectedRows.isEmpty()) {
        previewPane_->clearPreview(QStringLiteral("No item selected"));
        return;
    }

    if (selectedRows.size() > 1) {
        previewPane_->clearPreview(QStringLiteral("Multiple items selected"));
        return;
    }

    const int row = selectedRows.first().row();
    if (!model_->isMountedRow(row)) {
        previewPane_->showUnmounted();
        return;
    }

    const std::optional<QUrl> url = model_->localUrlForRow(row);
    if (!url || !url->isValid()) {
        previewPane_->clearPreview(QStringLiteral("Unable to locate file"));
        return;
    }

    previewPane_->previewUrl(*url, model_->previewMetadataForRow(row));
}

void MainWindow::handleSortSectionClicked(int section)
{
    if (!tableView_ || !model_ || !controller_) {
        return;
    }

    auto* header = tableView_->horizontalHeader();
    if (!header) {
        return;
    }

    const bool switchedColumn = section != lastSortSection_;
    lastSortSection_ = section;

    if (!switchedColumn) {
        syncSortMenuActions();
        return;
    }

    const bool shouldPreferDescending =
        (section == SearchResultColumn::Size && controller_->sortSizeDescendingFirst()) ||
        (section == SearchResultColumn::DateModified && controller_->sortDateDescendingFirst());

    if (!shouldPreferDescending) {
        syncSortMenuActions();
        return;
    }

    /*
     * Qt's default sorting makes the first click on a newly selected column
     * ascending. For Size and Date Modified, descending is usually the desired
     * initial direction, so correct only that first click after switching columns.
     *
     * Subsequent clicks on the same column are left alone so normal toggling works.
     */
    if (header->sortIndicatorSection() == section &&
        header->sortIndicatorOrder() == Qt::AscendingOrder) {
        header->setSortIndicator(section, Qt::DescendingOrder);
        model_->sort(section, Qt::DescendingOrder);
    }

    syncSortMenuActions();
}

Qt::SortOrder MainWindow::initialSortOrderForColumn(int column) const
{
    if (!controller_) {
        return Qt::AscendingOrder;
    }

    switch (column) {
        case SearchResultColumn::Name:
        case SearchResultColumn::Path:
            return Qt::AscendingOrder;

        case SearchResultColumn::Size:
            return controller_->sortSizeDescendingFirst()
                ? Qt::DescendingOrder
                : Qt::AscendingOrder;

        case SearchResultColumn::DateModified:
            return controller_->sortDateDescendingFirst()
                ? Qt::DescendingOrder
                : Qt::AscendingOrder;

        default:
            return Qt::AscendingOrder;
    }
}

void MainWindow::applySortColumnFromMenu(int column)
{
    if (!tableView_ || !model_) {
        return;
    }

    auto* header = tableView_->horizontalHeader();
    if (!header) {
        return;
    }

    const int currentColumn = header->sortIndicatorSection();
    const Qt::SortOrder currentOrder = header->sortIndicatorOrder();

    const Qt::SortOrder nextOrder =
        currentColumn == column
            ? (currentOrder == Qt::AscendingOrder ? Qt::DescendingOrder : Qt::AscendingOrder)
            : initialSortOrderForColumn(column);

    lastSortSection_ = column;
    header->setSortIndicator(column, nextOrder);
    model_->sort(column, nextOrder);
    syncSortMenuActions();
}

void MainWindow::applySortOrderFromMenu(Qt::SortOrder order)
{
    if (!tableView_ || !model_) {
        return;
    }

    auto* header = tableView_->horizontalHeader();
    if (!header) {
        return;
    }

    const int column = header->sortIndicatorSection();

    lastSortSection_ = column;
    header->setSortIndicator(column, order);
    model_->sort(column, order);
    syncSortMenuActions();
}

void MainWindow::syncSortMenuActions()
{
    if (!tableView_) {
        return;
    }

    auto* header = tableView_->horizontalHeader();
    if (!header) {
        return;
    }

    const int column = header->sortIndicatorSection();
    const Qt::SortOrder order = header->sortIndicatorOrder();

    auto setCheckedBlocked = [](QAction* action, bool checked) {
        if (!action || action->isChecked() == checked) {
            return;
        }

        const QSignalBlocker blocker(action);
        action->setChecked(checked);
    };

    setCheckedBlocked(sortByNameAct_, column == SearchResultColumn::Name);
    setCheckedBlocked(sortByPathAct_, column == SearchResultColumn::Path);
    setCheckedBlocked(sortBySizeAct_, column == SearchResultColumn::Size);
    setCheckedBlocked(sortByDateModifiedAct_, column == SearchResultColumn::DateModified);
    setCheckedBlocked(sortAscendingAct_, order == Qt::AscendingOrder);
    setCheckedBlocked(sortDescendingAct_, order == Qt::DescendingOrder);
}

QString MainWindow::refreshIndexMenuText(const IndexSummary& summary)
{
    QString name = summary.displayName.trimmed();

    if (name.isEmpty()) {
        name = summary.label.trimmed();
    }

    if (name.isEmpty()) {
        name = summary.devNode.trimmed();
    }

    if (name.isEmpty()) {
        name = summary.deviceId.trimmed();
    }

    QString filesystem = summary.fsType.trimmed();
    if (filesystem.isEmpty()) {
        filesystem = QStringLiteral("unknown");
    }

    QString mountPoint = summary.primaryMountPoint.trimmed();
    if (mountPoint.size() > 80) {
        mountPoint = QStringLiteral("…") + mountPoint.right(79);
    }

    if (mountPoint.isEmpty()) {
        const QString text = QStringLiteral("%1 (%2)").arg(name, filesystem);
        return summary.stale
            ? QStringLiteral("%1 — %2").arg(text, staleMenuSuffix(summary))
            : text;
    }

    const QString text = QStringLiteral("%1 (%2) %3").arg(name, filesystem, mountPoint);
    return summary.stale
        ? QStringLiteral("%1 — %2").arg(text, staleMenuSuffix(summary))
        : text;
}

void MainWindow::updateRefreshStaleAction()
{
    if (!refreshStaleIndexesAct_) {
        return;
    }

    const bool hasStale = controller_ && controller_->hasStaleIndexes();

    refreshStaleIndexesAct_->setEnabled(hasStale);
    refreshStaleIndexesAct_->setToolTip(
        hasStale
            ? QStringLiteral("Refresh all stale indexes")
            : QStringLiteral("No stale indexes to refresh")
    );
}

void MainWindow::rebuildIndexMenu()
{
    updateRefreshStaleAction();

    if (!refreshIndexMenu_) {
        return;
    }

    refreshIndexMenu_->clear();

    const std::vector<IndexSummary> summaries =
        controller_ ? controller_->refreshableIndexSummaries() : std::vector<IndexSummary>{};

    refreshIndexMenu_->setEnabled(!summaries.empty());

    if (summaries.empty()) {
        auto* unavailableAction = refreshIndexMenu_->addAction(QStringLiteral("No refreshable indexes"));
        unavailableAction->setEnabled(false);
        return;
    }

    for (const IndexSummary& summary : summaries) {
        auto* action = refreshIndexMenu_->addAction(refreshIndexMenuText(summary));
        action->setData(summary.deviceId);
        action->setStatusTip(
            summary.stale
                ? QStringLiteral("Refresh this stale index by rescanning its device")
                : QStringLiteral("Refresh this index by rescanning its device")
        );
        action->setToolTip(
            summary.stale
                ? QStringLiteral(
                    "This index may be stale. Refreshing it will rescan the device."
                )
                : QStringLiteral("Refresh this index by rescanning its device.")
        );

        if (summary.stale) {
            action->setIcon(QIcon::fromTheme(
                QStringLiteral("dialog-warning"),
                QIcon::fromTheme(QStringLiteral("emblem-warning"))
            ));
        }

        connect(action, &QAction::triggered, this, [this, deviceId = summary.deviceId]() {
            if (controller_) {
                controller_->refreshIndex(deviceId);
            }
        });
    }
}

void MainWindow::setMatchCaseEnabled(bool enabled)
{
    if (matchCaseEnabled_ == enabled) {
        return;
    }

    matchCaseEnabled_ = enabled;

    if (matchCaseAct_ && matchCaseAct_->isChecked() != enabled) {
        const QSignalBlocker blocker(matchCaseAct_);
        matchCaseAct_->setChecked(enabled);
    }

    updateSearchOptionChips();
    updateSearchMenuTitle();
    updateSearch(searchLine_ ? searchLine_->text() : QString());
}

void MainWindow::setMatchWholeWordEnabled(bool enabled)
{
    if (regexEnabled_ && enabled) {
        return;
    }

    if (matchWholeWordEnabled_ == enabled) {
        return;
    }

    matchWholeWordEnabled_ = enabled;

    if (matchWholeWordAct_ && matchWholeWordAct_->isChecked() != enabled) {
        const QSignalBlocker blocker(matchWholeWordAct_);
        matchWholeWordAct_->setChecked(enabled);
    }

    updateSearchOptionChips();
    updateSearchMenuTitle();
    updateSearch(searchLine_ ? searchLine_->text() : QString());
}

void MainWindow::setRegexEnabled(bool enabled)
{
    if (regexEnabled_ == enabled) {
        return;
    }

    regexEnabled_ = enabled;

    if (regexAct_ && regexAct_->isChecked() != enabled) {
        const QSignalBlocker blocker(regexAct_);
        regexAct_->setChecked(enabled);
    }

    if (regexEnabled_ && matchWholeWordEnabled_) {
        matchWholeWordEnabled_ = false;

        if (matchWholeWordAct_) {
            const QSignalBlocker blocker(matchWholeWordAct_);
            matchWholeWordAct_->setChecked(false);
        }
    }

    if (matchWholeWordAct_) {
        matchWholeWordAct_->setEnabled(!regexEnabled_);
        matchWholeWordAct_->setStatusTip(
            regexEnabled_
                ? QStringLiteral("Match Whole Word is unavailable while Regex is enabled")
                : QStringLiteral("Match complete words in file names")
        );
    }

    updateSearchOptionChips();
    updateSearchMenuTitle();
    updateSearchLineFilterHint();
    refreshSearchHighlighting();
    updateSearch(searchLine_ ? searchLine_->text() : QString());
}

void MainWindow::showTemporaryStatus(const QString& text, int timeoutMs)
{
    const quint64 id = ++statusMessageId_;
    statusLabel_->setText(text);
    statusLabel_->setVisible(!text.isEmpty());

    if (timeoutMs > 0) {
        QTimer::singleShot(timeoutMs, this, [this, id]() {
            if (id == statusMessageId_) {
                statusLabel_->clear();
                statusLabel_->hide();
            }
        });
    }
}

void MainWindow::showUnavailableSelectionStatus(const qsizetype selectedCount, const qsizetype mountedCount, const QString& actionText)
{
    Q_UNUSED(mountedCount);

    const QString itemText = selectedCount == 1
        ? QStringLiteral("item is")
        : QStringLiteral("items are");

    showTemporaryStatus(
        QStringLiteral("Cannot %1: selected %2 %3 on unmounted devices.")
            .arg(actionText)
            .arg(selectedCount)
            .arg(itemText),
        5000
    );
}

void MainWindow::showSkippedUnmountedStatus(const qsizetype attemptedCount, const qsizetype completedCount, const QString& actionText)
{
    const qsizetype skippedCount = attemptedCount - completedCount;

    if (skippedCount <= 0) {
        return;
    }

    const QString skippedText = skippedCount == 1
        ? QStringLiteral("1 item")
        : QStringLiteral("%1 items").arg(skippedCount);

    showTemporaryStatus(
        QStringLiteral("%1 %2. Skipped %3 from unmounted devices.")
            .arg(actionText)
            .arg(completedCount)
            .arg(skippedText),
        5000
    );
}

QString MainWindow::actionTextForOpenableCount(
    const QString& singularText,
    const QString& singularCountedText,
    const QString& pluralCountedText,
    qsizetype selectedCount,
    qsizetype openableCount
) {
    if (openableCount <= 0) {
        return singularText;
    }

    if (selectedCount == 1 && openableCount == 1) {
        return singularText;
    }

    if (openableCount == 1) {
        return singularCountedText;
    }

    return pluralCountedText.arg(openableCount);
}

std::vector<IndexController::RecordHandle> MainWindow::captureSelectedRecordHandles() const
{
    std::vector<IndexController::RecordHandle> handles;

    if (!tableView_ || !tableView_->selectionModel() || !model_) {
        return handles;
    }

    const QModelIndexList selectedRows = tableView_->selectionModel()->selectedRows();
    handles.reserve(static_cast<std::size_t>(selectedRows.size()));

    for (const QModelIndex& index : selectedRows) {
        if (!index.isValid()) {
            continue;
        }

        if (std::optional<IndexController::RecordHandle> handle = model_->recordHandleForRow(index.row())) {
            handles.push_back(*handle);
        }
    }

    return handles;
}

std::optional<IndexController::RecordHandle> MainWindow::captureCurrentRecordHandle() const
{
    if (!tableView_ || !model_) {
        return std::nullopt;
    }

    const QModelIndex currentIndex = tableView_->currentIndex();

    if (!currentIndex.isValid()) {
        return std::nullopt;
    }

    return model_->recordHandleForRow(currentIndex.row());
}

void MainWindow::restoreSelectedRecordHandles(
    const std::vector<IndexController::RecordHandle>& selectedHandles,
    const std::optional<IndexController::RecordHandle>& currentHandle
) {
    if (!tableView_ || !tableView_->selectionModel() || !model_) {
        return;
    }

    auto* selectionModel = tableView_->selectionModel();

    const int verticalScrollValue = tableView_->verticalScrollBar()
        ? tableView_->verticalScrollBar()->value()
        : 0;
    const int horizontalScrollValue = tableView_->horizontalScrollBar()
        ? tableView_->horizontalScrollBar()->value()
        : 0;

    selectionModel->clearSelection();

    if (selectedHandles.empty()) {
        tableView_->setCurrentIndex(QModelIndex());
        return;
    }

    QItemSelection selection;

    for (const IndexController::RecordHandle& handle : selectedHandles) {
        const int row = model_->rowForRecordHandle(handle);

        if (row < 0) {
            continue;
        }

        const QModelIndex left = model_->index(row, 0);
        const QModelIndex right = model_->index(row, model_->columnCount() - 1);

        if (!left.isValid() || !right.isValid()) {
            continue;
        }

        selection.select(left, right);
    }

    if (selection.isEmpty()) {
        tableView_->setCurrentIndex(QModelIndex());
        return;
    }

    selectionModel->select(selection, QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);

    if (currentHandle) {
        const int currentRow = model_->rowForRecordHandle(*currentHandle);

        if (currentRow >= 0) {
            const QModelIndex restoredCurrentIndex = model_->index(currentRow, 0);

            if (restoredCurrentIndex.isValid()) {
                selectionModel->setCurrentIndex(
                    restoredCurrentIndex,
                    QItemSelectionModel::NoUpdate
                );
            }
        }
    }

    if (tableView_->verticalScrollBar()) {
        tableView_->verticalScrollBar()->setValue(verticalScrollValue);
    }

    if (tableView_->horizontalScrollBar()) {
        tableView_->horizontalScrollBar()->setValue(horizontalScrollValue);
    }

    updatePreview();
}

#ifdef KERYTHING_ENABLE_MEMORY_STATS
void MainWindow::showMemoryStats()
{
    auto* dialog = new QDialog(this);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setWindowTitle(QStringLiteral("Kerything Memory Statistics"));
    dialog->resize(1000, 750);

    auto* layout = new QVBoxLayout(dialog);

    auto* textEdit = new QPlainTextEdit(dialog);
    textEdit->setReadOnly(true);
    textEdit->setLineWrapMode(QPlainTextEdit::NoWrap);
    textEdit->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));

    auto buildStatsText = [this]() {
        QString text;
        QTextStream out(&text);

        out << "Kerything Memory Statistics\n";
        out << "===========================\n\n";
        out << "Notes:\n";
        out << "  - Vector figures use capacity, not just size.\n";
        out << "  - Hash-map payload figures exclude STL allocator/node overhead.\n";
        out << "  - Hash-map node-overhead estimates are rough what-if ranges, not exact measurements.\n";
        out << "  - glibc mallinfo2 figures describe the allocator, not individual containers.\n";
        out << "  - /proc smaps_rollup is usually the best breakdown of RSS/PSS/private memory.\n";
        out << "  - Process RSS is the best top-level number; category subtotals are attribution aids.\n";
        out << "  - Some temporary allocations from sorting/searching may not be retained here.\n\n";

        if (controller_ && controller_->indexController()) {
            out << controller_->indexController()->memoryStatsText();
        } else {
            out << "IndexController: unavailable\n";
        }

        out << "\n";

        if (model_) {
            out << model_->memoryStatsText();
        } else {
            out << "FileModel: unavailable\n";
        }

        return text;
    };

    textEdit->setPlainText(buildStatsText());

    auto* buttonLayout = new QHBoxLayout();
    buttonLayout->addStretch();

    auto* refreshButton = new QPushButton(QStringLiteral("Refresh"), dialog);
    auto* closeButton = new QPushButton(QStringLiteral("Close"), dialog);

    buttonLayout->addWidget(refreshButton);
    buttonLayout->addWidget(closeButton);

    layout->addWidget(textEdit);
    layout->addLayout(buttonLayout);

    connect(refreshButton, &QPushButton::clicked, dialog, [textEdit, buildStatsText]() {
        textEdit->setPlainText(buildStatsText());
    });

    connect(closeButton, &QPushButton::clicked, dialog, &QDialog::accept);

    dialog->show();
}

void MainWindow::showSearchBenchmark()
{
    auto* dialog = new QDialog(this);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setWindowTitle(QStringLiteral("Kerything Search Benchmark"));
    dialog->resize(1200, 800);

    auto* layout = new QVBoxLayout(dialog);

    auto* textEdit = new QPlainTextEdit(dialog);
    textEdit->setReadOnly(true);
    textEdit->setLineWrapMode(QPlainTextEdit::NoWrap);
    textEdit->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));

    auto* buttonLayout = new QHBoxLayout();
    buttonLayout->addStretch();

    auto* runButton = new QPushButton(QStringLiteral("Run Benchmark"), dialog);
    auto* copyButton = new QPushButton(QStringLiteral("Copy"), dialog);
    auto* closeButton = new QPushButton(QStringLiteral("Close"), dialog);

    buttonLayout->addWidget(runButton);
    buttonLayout->addWidget(copyButton);
    buttonLayout->addWidget(closeButton);

    layout->addWidget(textEdit);
    layout->addLayout(buttonLayout);

    auto runBenchmark = [this, textEdit, runButton, copyButton]() {
        runButton->setEnabled(false);
        copyButton->setEnabled(false);
        textEdit->setPlainText(QStringLiteral("Running search benchmark...\n"));
        QApplication::processEvents(QEventLoop::ExcludeUserInputEvents);

        QString text;
        QTextStream out(&text);

        static constexpr int WarmupIterations = 5;
        static constexpr int MeasuredIterations = 50;

        out << "Kerything Search Benchmark\n";
        out << "==========================\n\n";
        out << "Notes:\n";
        out << "  - This benchmark measures search collection only.\n";
        out << "  - It does not update the table model, sort results, render delegates, or repaint the view.\n";
        out << "  - Warmup iterations are excluded from timing statistics.\n";
        out << "  - Timings can still vary with CPU frequency scaling, background IO, allocator state, and live updates.\n";
        out << "  - BiSrc/TriSrc/ExtSrc are candidate-source applications across devices, not unique query tokens.\n";
        out << "  - ExtFlt means the parsed query or regex prefilter contained an extension filter.\n";
        out << "  - ExtSkip means extension candidate materialization was skipped and extension filtering was deferred to refinement.\n";
        out << "  - ExtRawUsed is the raw estimated size of materialized extension sources before deduplication.\n";
        out << "  - ExtRawSkip is the raw estimated size of skipped extension sources.\n";
        out << "  - ExtDedup is the deduplicated size of materialized extension candidate sources.\n";
        out << "  - Refine is the number of records checked by final query refinement.\n";
        out << "  - Cand is the size of the indexed candidate set before refinement; linear scans do not populate Cand.\n\n";

        out << "Settings:\n";
        out << "  warmup iterations: " << WarmupIterations << '\n';
        out << "  measured iterations: " << MeasuredIterations << '\n';
        out << "  sort/model/view update: disabled\n\n";

        if (!controller_ || !controller_->indexController()) {
            out << "IndexController: unavailable\n";
            textEdit->setPlainText(text);
            runButton->setEnabled(true);
            copyButton->setEnabled(true);
            return;
        }

        IndexController* indexController = controller_->indexController();
        const std::vector<SearchBenchmarkCase> benchmarkCases =
            defaultSearchBenchmarkCases();

        std::vector<SearchBenchmarkResult> benchmarkResults;
        benchmarkResults.reserve(benchmarkCases.size());

        QElapsedTimer totalTimer;
        totalTimer.start();

        for (const SearchBenchmarkCase& benchmarkCase : benchmarkCases) {
            QApplication::processEvents(QEventLoop::ExcludeUserInputEvents);

            qsizetype resultCount = 0;
            bool valid = true;
            QString errorText;
            IndexController::SearchDiagnostics finalDiagnostics;

            auto runSearch = [&]() -> qsizetype {
                IndexController::SearchDiagnostics diagnostics;

                if (benchmarkCase.options.useRegex) {
                    IndexController::RegexSearchResult regexResult =
                        indexController->performRegexSearchWithError(
                            benchmarkCase.query.toStdString(),
                            benchmarkCase.options,
                            &diagnostics
                        );

                    if (regexResult.errorText) {
                        valid = false;
                        errorText = *regexResult.errorText;
                    }

                    finalDiagnostics = diagnostics;
                    return static_cast<qsizetype>(regexResult.records.size());
                }

                std::vector<IndexController::RecordHandle> records =
                    indexController->performTrigramSearch(
                        benchmarkCase.query.toStdString(),
                        benchmarkCase.options,
                        &diagnostics
                    );

                finalDiagnostics = diagnostics;
                return static_cast<qsizetype>(records.size());
            };

            for (int i = 0; i < WarmupIterations; ++i) {
                resultCount = runSearch();

                if (!valid) {
                    break;
                }
            }

            std::vector<double> timingsMs;
            timingsMs.reserve(MeasuredIterations);

            if (valid) {
                for (int i = 0; i < MeasuredIterations; ++i) {
                    QElapsedTimer timer;
                    timer.start();

                    resultCount = runSearch();

                    const double elapsedMs =
                        static_cast<double>(timer.nsecsElapsed()) / 1'000'000.0;

                    timingsMs.push_back(elapsedMs);

                    if (!valid) {
                        break;
                    }
                }
            }

            benchmarkResults.push_back(
                summarizeSearchBenchmarkRun(
                    benchmarkCase,
                    std::move(timingsMs),
                    resultCount,
                    valid,
                    errorText,
                    finalDiagnostics
                )
            );
        }

        const double totalElapsedSeconds =
            static_cast<double>(totalTimer.elapsed()) / 1000.0;

        out << "Results:\n";
        out << QStringLiteral("%1  %2  %3  %4  %5  %6  %7  %8  %9  %10  %11  %12  %13  %14  %15  %16\n")
            .arg(QStringLiteral("Query"), -30)
            .arg(QStringLiteral("Mode"), -11)
            .arg(QStringLiteral("Results"), 10)
            .arg(QStringLiteral("P50 ms"), 9)
            .arg(QStringLiteral("Mean ms"), 9)
            .arg(QStringLiteral("Refine"), 10)
            .arg(QStringLiteral("Cand"), 10)
            .arg(QStringLiteral("BiSrc"), 6)
            .arg(QStringLiteral("TriSrc"), 6)
            .arg(QStringLiteral("ExtFlt"), 6)
            .arg(QStringLiteral("ExtSrc"), 6)
            .arg(QStringLiteral("ExtSkip"), 7)
            .arg(QStringLiteral("ExtRawUsed"), 10)
            .arg(QStringLiteral("ExtRawSkip"), 10)
            .arg(QStringLiteral("ExtDedup"), 10)
            .arg(QStringLiteral("Linear"), 6);

        out << QString(30, QLatin1Char('-')) << "  "
            << QString(11, QLatin1Char('-')) << "  "
            << QString(10, QLatin1Char('-')) << "  "
            << QString(9, QLatin1Char('-')) << "  "
            << QString(9, QLatin1Char('-')) << "  "
            << QString(10, QLatin1Char('-')) << "  "
            << QString(10, QLatin1Char('-')) << "  "
            << QString(6, QLatin1Char('-')) << "  "
            << QString(6, QLatin1Char('-')) << "  "
            << QString(6, QLatin1Char('-')) << "  "
            << QString(6, QLatin1Char('-')) << "  "
            << QString(7, QLatin1Char('-')) << "  "
            << QString(10, QLatin1Char('-')) << "  "
            << QString(10, QLatin1Char('-')) << "  "
            << QString(10, QLatin1Char('-')) << "  "
            << QString(6, QLatin1Char('-')) << '\n';

        for (const SearchBenchmarkResult& result : benchmarkResults) {
            if (!result.valid) {
                out << QStringLiteral("%1  %2  %3\n")
                    .arg(result.query, -30)
                    .arg(result.label, -11)
                    .arg(QStringLiteral("ERROR: %1").arg(result.errorText));
                continue;
            }

            const IndexController::SearchDiagnostics& d = result.diagnostics;

            out << QStringLiteral("%1  %2  %3  %4  %5  %6  %7  %8  %9  %10  %11  %12  %13  %14  %15  %16\n")
                .arg(result.query, -30)
                .arg(result.label, -11)
                .arg(QString::number(result.resultCount), 10)
                .arg(formatBenchmarkMs(result.p50Ms), 9)
                .arg(formatBenchmarkMs(result.meanMs), 9)
                .arg(QString::number(d.refinementChecks), 10)
                .arg(QString::number(d.candidateCountBeforeRefine), 10)
                .arg(QString::number(d.bigramSourcesUsed), 6)
                .arg(QString::number(d.trigramSourcesUsed), 6)
                .arg(d.hasExtensionFilter ? QStringLiteral("yes") : QStringLiteral("no"), 6)
                .arg(QString::number(d.extensionSourcesUsed), 6)
                .arg(QString::number(d.extensionSourcesSkipped), 7)
                .arg(QString::number(d.extensionSourceRawCandidateCount), 10)
                .arg(QString::number(d.extensionSourceSkippedRawCandidateCount), 10)
                .arg(QString::number(d.extensionSourceDedupCandidateCount), 10)
                .arg(QString::number(d.linearScanDevices), 6);
        }

        out << "\nTiming details:\n";
        out << QStringLiteral("%1  %2  %3  %4  %5  %6  %7\n")
            .arg(QStringLiteral("Query"), -30)
            .arg(QStringLiteral("Mode"), -11)
            .arg(QStringLiteral("Min ms"), 9)
            .arg(QStringLiteral("P50 ms"), 9)
            .arg(QStringLiteral("P90 ms"), 9)
            .arg(QStringLiteral("P95 ms"), 9)
            .arg(QStringLiteral("Max ms"), 9);

        out << QString(30, QLatin1Char('-')) << "  "
            << QString(11, QLatin1Char('-')) << "  "
            << QString(9, QLatin1Char('-')) << "  "
            << QString(9, QLatin1Char('-')) << "  "
            << QString(9, QLatin1Char('-')) << "  "
            << QString(9, QLatin1Char('-')) << "  "
            << QString(9, QLatin1Char('-')) << '\n';

        for (const SearchBenchmarkResult& result : benchmarkResults) {
            if (!result.valid) {
                continue;
            }

            out << QStringLiteral("%1  %2  %3  %4  %5  %6  %7\n")
                .arg(result.query, -30)
                .arg(result.label, -11)
                .arg(formatBenchmarkMs(result.minMs), 9)
                .arg(formatBenchmarkMs(result.p50Ms), 9)
                .arg(formatBenchmarkMs(result.p90Ms), 9)
                .arg(formatBenchmarkMs(result.p95Ms), 9)
                .arg(formatBenchmarkMs(result.maxMs), 9);
        }

        out << "\n";
        out << "Total benchmark wall time: "
            << QStringLiteral("%1").arg(totalElapsedSeconds, 0, 'f', 2)
            << "s\n";

        textEdit->setPlainText(text);
        runButton->setEnabled(true);
        copyButton->setEnabled(true);
    };

    connect(runButton, &QPushButton::clicked, dialog, runBenchmark);

    connect(copyButton, &QPushButton::clicked, dialog, [textEdit]() {
        QApplication::clipboard()->setText(textEdit->toPlainText());
    });

    connect(closeButton, &QPushButton::clicked, dialog, &QDialog::accept);

    textEdit->setPlainText(
        QStringLiteral(
            "Click \"Run Benchmark\" to run the fixed search-only benchmark suite.\n\n"
            "The benchmark will run synchronously and may briefly make the UI unresponsive."
        )
    );

    dialog->show();
}
#endif

void MainWindow::showAbout()
{
#ifdef KERYTHING_WITH_KF6
    KAboutData aboutData(
        QStringLiteral("kerything"),
        QStringLiteral("Kerything"),
        QApplication::applicationVersion(),
        QStringLiteral("Fast file search for Linux block devices, inspired by the Windows utility \"Everything\" by Voidtools."),
        KAboutLicense::GPL_V3,
        QStringLiteral("Copyright © 2026 Reikooters")
    );

    aboutData.setOtherText(QStringLiteral("Release date: %1").arg(KerythingVersion::ReleaseDate));
    aboutData.setHomepage(QStringLiteral("https://github.com/Reikooters/kerything"));
    aboutData.setBugAddress("https://github.com/Reikooters/kerything/issues");
    aboutData.addAuthor(
        QStringLiteral("Reikooters"),
        QStringLiteral("Developer"),
        QString(),
        QStringLiteral("https://github.com/Reikooters")
    );
    addContributorCredits(aboutData);

    auto* dialog = new KAboutApplicationDialog(aboutData, this);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->show();
#else
    QMessageBox::about(
        this,
        QStringLiteral("About Kerything"),
        QStringLiteral(
            "<h3>Kerything</h3>"
            "<p>Fast file search for Linux block devices, inspired by the Windows utility \"Everything\" by Voidtools.</p>"
            "<p>Version %1<br>"
            "Release date: %2</p>"
            "<p>Copyright &copy; 2026 Reikooters</p>"
            "<p><a href=\"https://github.com/Reikooters/kerything\">"
            "https://github.com/Reikooters/kerything"
            "</a></p>"
            "<p>Licensed under the GNU General Public License v3.0 or later.</p>"
            "%3"
        ).arg(
            QApplication::applicationVersion(),
            KerythingVersion::ReleaseDate,
            contributorsHtml()
        )
    );
#endif
}

void MainWindow::contextMenuEvent(QContextMenuEvent *event)
{
    if (!tableView_ || !tableView_->selectionModel()) {
        return;
    }

    // Map the position correctly to the viewport
    // This ensures the row index is perfectly aligned with the mouse
    const QPoint viewportPos = tableView_->viewport()->mapFrom(this, event->pos());
    const QModelIndex clickIndex = tableView_->indexAt(viewportPos);

    // If user clicks empty space, don't show the full file menu
    if (!clickIndex.isValid()) {
        return;
    }

    // If the user right-clicks an item that ISN'T selected,
    // select it and clear the old selection (standard file manager behavior).
    if (!tableView_->selectionModel()->isSelected(clickIndex)) {
        tableView_->setCurrentIndex(clickIndex);
        tableView_->selectionModel()->select(
            clickIndex,
            QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows
        );
    }

    const QModelIndexList selectedRows = tableView_->selectionModel()->selectedRows();
    const qsizetype mountedCount = model_ ? model_->mountedRowCount(selectedRows) : 0;

#ifdef KERYTHING_WITH_KF6
    KFileItemList kdeItems;

    if (model_) {
        for (const QModelIndex& index : selectedRows) {
            if (!index.isValid()) {
                continue;
            }

            const std::optional<QUrl> url = model_->localUrlForRow(index.row());
            if (!url) {
                continue;
            }

            KFileItem item(*url);
            item.determineMimeType();
            kdeItems.append(item);
        }
    }

    KFileItemActions kdeFileActions;
    kdeFileActions.setParentWidget(this);
    const bool hasKdeItems = !kdeItems.isEmpty();

    if (hasKdeItems) {
        kdeFileActions.setItemListProperties(KFileItemListProperties(kdeItems));
    }
#endif

    QMenu menu(this);

    menu.addAction(findChild<QAction*>(QStringLiteral("openAction")));
    menu.addAction(findChild<QAction*>(QStringLiteral("openLocationAction")));

    QAction* terminalAction = findChild<QAction*>(QStringLiteral("openTerminalAction"));
    if (terminalAction) {
        menu.addAction(terminalAction);
    }

#ifdef KERYTHING_WITH_KF6
    if (hasKdeItems) {
        kdeFileActions.insertOpenWithActionsTo(nullptr, &menu, QStringList());
    }
#endif

    if (!selectedRows.isEmpty() && mountedCount == 0) {
        menu.addSeparator();

        auto* unavailableAction = menu.addAction(
            QIcon::fromTheme(QStringLiteral("dialog-warning")),
            QStringLiteral("Device not mounted")
        );
        unavailableAction->setEnabled(false);
    }

    menu.addSeparator();

    menu.addAction(findChild<QAction*>(QStringLiteral("copyFilesAction")));
    menu.addAction(findChild<QAction*>(QStringLiteral("copyFileNamesAction")));
    menu.addAction(findChild<QAction*>(QStringLiteral("copyPathsAction")));
    menu.addAction(findChild<QAction*>(QStringLiteral("copyPathsAsShellArgumentsAction")));
    menu.addAction(findChild<QAction*>(QStringLiteral("copyParentPathsAction")));

#ifdef KERYTHING_WITH_KF6
    if (hasKdeItems) {
        menu.addSeparator();
        kdeFileActions.addActionsTo(
            &menu,
            KFileItemActions::MenuActionSource::All,
            {},
            QStringList{QStringLiteral("setfoldericonitemaction")}
        );
    } else if (!selectedRows.isEmpty() && mountedCount == 0) {
        menu.addSeparator();

        auto* kdeUnavailableAction = menu.addAction(
            QIcon::fromTheme(QStringLiteral("dialog-warning")),
            QStringLiteral("KDE file actions unavailable for unmounted results")
        );
        kdeUnavailableAction->setEnabled(false);
    }
#endif

    menu.exec(event->globalPos());
}

void MainWindow::openFile(const QModelIndex &index) {
    if (!index.isValid()) {
        return;
    }

    tableView_->setCurrentIndex(index);

    if (tableView_->selectionModel()) {
        tableView_->selectionModel()->select(
            index,
            QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows
        );
    }

    if (index.column() == SearchResultColumn::Path &&
        controller_ &&
        controller_->showInFileManagerOnPathDoubleClick()) {
        openSelectedLocation();
        return;
    }

    openSelectedFiles();
}

void MainWindow::openSelectedFiles() {
    if (!tableView_->selectionModel()) {
        return;
    }

    const QModelIndexList selectedRows = tableView_->selectionModel()->selectedRows();

    if (selectedRows.isEmpty()) {
        return;
    }

    const qsizetype mountedCount = model_->mountedRowCount(selectedRows);

    if (mountedCount == 0) {
        showUnavailableSelectionStatus(
            selectedRows.size(),
            mountedCount,
            QStringLiteral("open")
        );
        return;
    }

    if (mountedCount > OpenManyFilesConfirmationThreshold) {
        const QMessageBox::StandardButton result = QMessageBox::question(
            this,
            QStringLiteral("Open %1 Files?").arg(mountedCount),
            QStringLiteral(
                "You are about to open %1 files.\n\n"
                "This may open many application windows or tabs."
            ).arg(mountedCount),
            QMessageBox::Cancel | QMessageBox::Open,
            QMessageBox::Cancel
        );

        if (result != QMessageBox::Open) {
            return;
        }
    }

    QList<QUrl> urls;

    for (const QModelIndex& index : selectedRows) {
        if (!index.isValid()) {
            continue;
        }

        const std::optional<QUrl> url = model_->localUrlForRow(index.row());

        if (!url) {
            continue;
        }

        urls.append(*url);
    }

#ifdef KERYTHING_WITH_KF6
    QMimeDatabase mimeDatabase;
    QMap<QString, QList<QUrl>> urlsByMimeType;

    for (const QUrl& url : urls) {
        const QMimeType mimeType = mimeDatabase.mimeTypeForUrl(url);
        urlsByMimeType[mimeType.name()].append(url);
    }

    for (auto it = urlsByMimeType.cbegin(); it != urlsByMimeType.cend(); ++it) {
        const QString& mimeType = it.key();
        const QList<QUrl>& mimeUrls = it.value();

        KService::Ptr service = KApplicationTrader::preferredService(mimeType);

        auto* job = service
            ? new KIO::ApplicationLauncherJob(service)
            : new KIO::ApplicationLauncherJob();

        job->setUrls(mimeUrls);
        job->setAutoDelete(true);
        job->setUiDelegate(KIO::createDefaultJobUiDelegate(KJobUiDelegate::AutoHandlingEnabled, this));
        job->start();
    }
#else
    for (const QUrl& url : urls) {
        if (!QDesktopServices::openUrl(url)) {
            statusBar()->showMessage(
                QStringLiteral("Could not open: %1").arg(url.toLocalFile()),
                5000
            );
        }
    }
#endif

    showSkippedUnmountedStatus(
        selectedRows.size(),
        urls.size(),
        QStringLiteral("Opened")
    );
}

void MainWindow::openSelectedLocation()
{
    if (!tableView_->selectionModel()) {
        return;
    }

    const QModelIndexList selectedRows = tableView_->selectionModel()->selectedRows();

    if (selectedRows.isEmpty()) {
        return;
    }

    const std::optional<QUrl> url = model_->localUrlForRow(selectedRows.first().row());

    if (!url) {
        showUnavailableSelectionStatus(
            selectedRows.size(),
            0,
            QStringLiteral("show location")
        );
        return;
    }

#ifdef KERYTHING_WITH_KF6
    if (KIO::highlightInFileManager({*url})) {
        return;
    }
#endif

    const QFileInfo fileInfo(url->toLocalFile());
    const QString dirPath = fileInfo.absolutePath();

    if (!QDesktopServices::openUrl(QUrl::fromLocalFile(dirPath))) {
        statusBar()->showMessage(
            QStringLiteral("Could not open location: %1").arg(dirPath),
            5000
        );
    }
}

void MainWindow::copyFileNames()
{
    if (!tableView_->selectionModel()) {
        return;
    }

    const QModelIndexList selectedRows = tableView_->selectionModel()->selectedRows();

    if (selectedRows.isEmpty()) {
        return;
    }

    QStringList fileNames;
    fileNames.reserve(selectedRows.size());

    for (const QModelIndex& index : selectedRows) {
        const QString fileName = model_->data(
            model_->index(index.row(), SearchResultColumn::Name),
            Qt::DisplayRole
        ).toString();

        if (!fileName.isEmpty()) {
            fileNames.append(fileName);
        }
    }

    if (!fileNames.isEmpty()) {
        QApplication::clipboard()->setText(fileNames.join(QLatin1Char('\n')));
    }
}

void MainWindow::copyPaths()
{
    if (!tableView_->selectionModel()) {
        return;
    }

    const QModelIndexList selectedRows = tableView_->selectionModel()->selectedRows();

    if (selectedRows.isEmpty()) {
        return;
    }

    QStringList paths;
    paths.reserve(selectedRows.size());

    for (const QModelIndex& index : selectedRows) {
        const std::optional<QUrl> url = model_->localUrlForRow(index.row());

        if (url) {
            paths.append(QDir::cleanPath(url->toLocalFile()));
            continue;
        }

        const QString displayPath = model_->data(
            model_->index(index.row(), SearchResultColumn::Path),
            Qt::DisplayRole
        ).toString();

        const QString fileName = model_->data(
            model_->index(index.row(), SearchResultColumn::Name),
            Qt::DisplayRole
        ).toString();

        if (displayPath.isEmpty()) {
            continue;
        }

        if (fileName.isEmpty()) {
            paths.append(displayPath);
            continue;
        }

        paths.append(
            displayPath.endsWith(QLatin1Char('/'))
                ? displayPath + fileName
                : displayPath + QStringLiteral("/") + fileName
        );
    }

    if (!paths.isEmpty()) {
        QApplication::clipboard()->setText(paths.join(QLatin1Char('\n')));
    }
}

void MainWindow::copyPathsAsShellArguments()
{
    if (!model_ || !tableView_ || !tableView_->selectionModel()) {
        return;
    }

    const QModelIndexList selectedRows =
        tableView_->selectionModel()->selectedRows();

    QStringList arguments;
    arguments.reserve(selectedRows.size());

    for (const QModelIndex& index : selectedRows) {
        QString path;
        const std::optional<QUrl> url = model_->localUrlForRow(index.row());

        if (url) {
            path = QDir::cleanPath(url->toLocalFile());
        } else {
            const QString displayPath = model_->data(
                model_->index(index.row(), SearchResultColumn::Path),
                Qt::DisplayRole
            ).toString();

            const QString fileName = model_->data(
                model_->index(index.row(), SearchResultColumn::Name),
                Qt::DisplayRole
            ).toString();

            if (displayPath.isEmpty()) {
                continue;
            }

            path = displayPath;
            if (!fileName.isEmpty()) {
                if (!path.endsWith(QLatin1Char('/'))) {
                    path += QLatin1Char('/');
                }
                path += fileName;
            }
        }

        if (!path.isEmpty()) {
            arguments.append(quotePosixShellArgument(path));
        }
    }

    if (!arguments.isEmpty()) {
        QApplication::clipboard()->setText(arguments.join(QLatin1Char(' ')));
    }
}

void MainWindow::copyParentPaths()
{
    if (!tableView_->selectionModel()) {
        return;
    }

    const QModelIndexList selectedRows = tableView_->selectionModel()->selectedRows();

    if (selectedRows.isEmpty()) {
        return;
    }

    QStringList parentPaths;
    parentPaths.reserve(selectedRows.size());

    for (const QModelIndex& index : selectedRows) {
        const std::optional<QUrl> url = model_->localUrlForRow(index.row());

        if (url) {
            const QFileInfo fileInfo(url->toLocalFile());
            parentPaths.append(QDir::cleanPath(
                fileInfo.isDir()
                    ? fileInfo.absoluteFilePath()
                    : fileInfo.absolutePath()
            ));
            continue;
        }

        const QString displayPath = model_->data(
            model_->index(index.row(), SearchResultColumn::Path),
            Qt::DisplayRole
        ).toString();

        if (!displayPath.isEmpty()) {
            parentPaths.append(displayPath);
        }
    }

    if (!parentPaths.isEmpty()) {
        QApplication::clipboard()->setText(parentPaths.join(QLatin1Char('\n')));
    }
}

void MainWindow::copyFiles()
{
    if (!tableView_->selectionModel()) {
        return;
    }

    const QModelIndexList selectedRows = tableView_->selectionModel()->selectedRows();

    if (selectedRows.isEmpty()) {
        return;
    }

    QList<QUrl> urls;
    urls.reserve(selectedRows.size());

    for (const QModelIndex& index : selectedRows) {
        const std::optional<QUrl> url = model_->localUrlForRow(index.row());

        if (url) {
            urls.append(*url);
        }
    }

    if (urls.isEmpty()) {
        showUnavailableSelectionStatus(
            selectedRows.size(),
            0,
            QStringLiteral("copy files")
        );
        return;
    }

    auto* mimeData = new QMimeData();
    mimeData->setUrls(urls);
    QApplication::clipboard()->setMimeData(mimeData);

    showSkippedUnmountedStatus(
        selectedRows.size(),
        urls.size(),
        QStringLiteral("Copied")
    );
}

void MainWindow::openTerminal()
{
    if (!tableView_->selectionModel()) {
        return;
    }

    const QModelIndexList selectedRows = tableView_->selectionModel()->selectedRows();

    if (selectedRows.isEmpty()) {
        return;
    }

    const std::optional<QUrl> url = model_->localUrlForRow(selectedRows.first().row());

    if (!url) {
        showUnavailableSelectionStatus(
            selectedRows.size(),
            0,
            QStringLiteral("open terminal")
        );
        return;
    }

    const QFileInfo fileInfo(url->toLocalFile());
    const QString dirPath = fileInfo.isDir()
        ? fileInfo.absoluteFilePath()
        : fileInfo.absolutePath();

#ifdef KERYTHING_WITH_KF6
    auto* job = new KTerminalLauncherJob(QString());
    job->setWorkingDirectory(dirPath);
    job->setAutoDelete(true);
    job->setUiDelegate(KIO::createDefaultJobUiDelegate(KJobUiDelegate::AutoHandlingEnabled, this));
    job->start();
#else
    if (!QProcess::startDetached(QStringLiteral("xdg-terminal-exec"), QStringList{}, dirPath)) {
        statusBar()->showMessage(
            QStringLiteral("Could not open terminal in: %1").arg(dirPath),
            5000
        );
    }
#endif
}