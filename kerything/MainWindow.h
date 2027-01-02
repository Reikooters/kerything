// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026  Reikooters <https://github.com/Reikooters>

#ifndef KERYTHING_MAINWINDOW_H
#define KERYTHING_MAINWINDOW_H

#include <QMainWindow>
#include <QLabel>
#include <QLineEdit>
#include <QTableView>
#include <QString>
#include <QSize>
#include <QtGlobal>
#include <QTimer>
#include <optional>
#include <vector>
#include <string>

#include "FileModel.h"

class AppController;
class PreviewPane;
class QAction;
class QActionGroup;
class QCloseEvent;
class QComboBox;
class QSplitter;
class QToolButton;

/**
 * @brief The main application window for searching and viewing files.
 */
class MainWindow final : public QMainWindow {
    Q_OBJECT

public:
    struct NewWindowState {
        QString activeSearchFilterId;
        QString activeSearchFilterName;
        QString activeSearchFilter;
        QString searchText;
        QSize windowSize;
        std::vector<int> columnWidths;
        QList<int> splitterSizes;
        int sortColumn = 0;
        Qt::SortOrder sortOrder = Qt::AscendingOrder;
        bool matchCaseEnabled = false;
        bool matchWholeWordEnabled = false;
        bool regexEnabled = false;
    };

    /**
     * @brief Constructs the MainWindow.
     */
    explicit MainWindow(
        AppController* controller,
        std::optional<NewWindowState> initialState = std::nullopt,
        QWidget* parent = nullptr
    );

    /**
     * @brief Updates the current database and UI.
     */
    // void setDatabase(IndexController::DeviceIndex&& database, QString mountPath, QString devicePath, const QString& fsType);

    [[nodiscard]] int hoveredRow() const;
    [[nodiscard]] int resultCount() const;
    [[nodiscard]] int preferredLiveRefreshIntervalMs() const;
    [[nodiscard]] bool shouldDeferLiveRefresh() const;
    [[nodiscard]] NewWindowState newWindowState() const;
    void applyNewWindowState(const NewWindowState& state);

    void focusSearch();
    void refresh();
    void refreshLiveMetadata();
    void refreshSearchHighlighting();
    void markLiveStructuralRefreshDirty();
    void markLiveMetadataRefreshDirty();
    void trimSortScratch();
    void showTemporaryStatus(const QString& text, int timeoutMs);
    void setPreviewPaneVisible(bool visible);
    void updatePreview();

protected:
    /**
     * @brief Handles right-click events to show the file context menu.
     */
    void contextMenuEvent(QContextMenuEvent *event) override;

    bool event(QEvent* event) override;
    void changeEvent(QEvent* event) override;
    void closeEvent(QCloseEvent* event) override;

    /**
     * @brief Filters events for specific objects in the application.
     *
     * This method intercepts and handles events for the given watched object
     * and applies custom behavior. If the event is not explicitly handled,
     * it delegates the processing to the base class implementation.
     *
     * @param watched The QObject that this method is filtering events for.
     * @param event The QEvent being intercepted for this object.
     * @return True if the event is handled and should not propagate further;
     *         otherwise returns false to pass the event to the base class or default handlers.
     */
    // bool eventFilter(QObject* watched, QEvent* event) override;

private Q_SLOTS:
    /**
     * @brief Tracks which row is currently hovered so we can paint a full-row hover highlight.
     */
    // void onTableHovered(const QModelIndex& index);

    /**
     * @brief Tracks when the empty area of the table is hovered (below the last item in the list)
     */
    // void onTableViewportHovered();

    /**
     * @brief Triggered when the search text changes. Performs a trigram search and updates the view.
     */
    void updateSearch(const QString &text);

    /**
     * @brief Shows a placeholder for the change partition logic.
     */
    // void changePartition();

    /**
     * @brief Shows a placeholder for the rescan partition logic.
     */
    // void rescanPartition();

    /**
     * @brief Shows the About dialog using KAboutData.
     */
    void showAbout();

#ifdef KERYTHING_ENABLE_MEMORY_STATS
    /**
     * @brief Shows debug memory statistics for the GUI index/model.
     */
    void showMemoryStats();

    /**
     * @brief Runs a fixed search-only benchmark suite and displays timing statistics.
     */
    void showSearchBenchmark();
#endif

    /**
     * @brief Opens the selected file or folder using system defaults.
     */
    void openFile(const QModelIndex &index);

    /**
     * @brief Opens all currently selected files in the table.
     */
    void openSelectedFiles();

    /**
     * @brief Opens the folder containing the currently selected file.
     */
    void openSelectedLocation();

    /**
     * @brief Copies the names of the selected items to the clipboard.
     */
    void copyFileNames();

    /**
     * @brief Copies the full paths of selected items to the clipboard.
     */
    void copyPaths();

    /**
     * @brief Copies the full paths of selected items as shell arguments to the clipboard.
     */
    void copyPathsAsShellArguments();

    /**
     * @brief Copies the parent paths of selected items to the clipboard.
     */
    void copyParentPaths();

    /**
     * @brief Copies the selected files themselves to the clipboard (for pasting in Dolphin).
     */
    void copyFiles();

    /**
     * @brief Opens a terminal in the folder of the selected item.
     */
    void openTerminal();

private:
    void scheduleSearch(const QString& text);
    void updateWindowTitle(const QString& text);
    [[nodiscard]] QString effectiveSearchQuery(const QString& text) const;
    [[nodiscard]] bool hideEmptySearchResults(const QString& text) const;

    void showUnavailableSelectionStatus(qsizetype selectedCount, qsizetype mountedCount, const QString& actionText);
    void showSkippedUnmountedStatus(qsizetype attemptedCount, qsizetype completedCount, const QString& actionText);
    QString actionTextForOpenableCount(
        const QString& singularText,
        const QString& singularCountedText,
        const QString& pluralCountedText,
        qsizetype selectedCount,
        qsizetype openableCount
    );
    [[nodiscard]] std::vector<IndexController::RecordHandle> captureSelectedRecordHandles() const;
    [[nodiscard]] std::optional<IndexController::RecordHandle> captureCurrentRecordHandle() const;
    void restoreSelectedRecordHandles(
        const std::vector<IndexController::RecordHandle>& selectedHandles,
        const std::optional<IndexController::RecordHandle>& currentHandle
    );
    void rebuildFilterMenu();
    void rebuildFilterDropdown();
    void setFiltersDropdownVisible(bool visible);
    void syncFilterDropdownSelection();
    void applySearchFilter(const QString& filterId, const QString& filterName, const QString& queryFragment);
    void updateSearchLineFilterHint();
    void updateFilterChip();
    void updateFilterMenuTitle();
    void updateSearchOptionChips();
    void updateSearchMenuTitle();
    void updateChipSpacing();
    void refreshDirtyLiveUpdatesIfNeeded();
    void handleSortSectionClicked(int section);
    void setMatchCaseEnabled(bool enabled);
    void setMatchWholeWordEnabled(bool enabled);
    void setRegexEnabled(bool enabled);
    void resetSearchStateAndFocus();
    void openNewWindowFromThisWindow();
    [[nodiscard]] Qt::SortOrder initialSortOrderForColumn(int column) const;
    void applySortColumnFromMenu(int column);
    void applySortOrderFromMenu(Qt::SortOrder order);
    void syncSortMenuActions();
    void updateRefreshStaleAction();
    void rebuildIndexMenu();
    static QString refreshIndexMenuText(const IndexSummary& summary);
    void updateSelectionSummary();
    void updateSelectedPreview();

    AppController* controller_ = nullptr;
    QLineEdit *searchLine_ = nullptr;
    QComboBox* filterDropdown_ = nullptr;
    QToolButton* filterChip_ = nullptr;
    QToolButton* matchCaseChip_ = nullptr;
    QToolButton* matchWholeWordChip_ = nullptr;
    QToolButton* regexChip_ = nullptr;
    QWidget* chipContainer_ = nullptr;
    QTableView *tableView_ = nullptr;
    FileModel *model_ = nullptr;
    QLabel *statusLabel_ = nullptr;
    QLabel* selectionSummaryLabel_ = nullptr;
    QTimer selectionSummaryTimer_;
    bool previewUpdatePending_ = false;
    quint64 statusMessageId_ = 0;
    QMenu* filterMenu_ = nullptr;
    QMenu* searchMenu_ = nullptr;
    QMenu* indexMenu_ = nullptr;
    QMenu* refreshIndexMenu_ = nullptr;
    QAction* refreshStaleIndexesAct_ = nullptr;
    QAction* autoRefreshLiveUpdatesAct_ = nullptr;
    QAction* saveSearchFilterAction_ = nullptr;
    QAction* showFiltersDropdownAct_ = nullptr;
    QAction* matchCaseAct_ = nullptr;
    QAction* matchWholeWordAct_ = nullptr;
    QAction* regexAct_ = nullptr;
    QAction* togglePreviewAct_ = nullptr;
    QAction* sortByNameAct_ = nullptr;
    QAction* sortByPathAct_ = nullptr;
    QAction* sortBySizeAct_ = nullptr;
    QAction* sortByDateModifiedAct_ = nullptr;
    QAction* sortAscendingAct_ = nullptr;
    QAction* sortDescendingAct_ = nullptr;
    QActionGroup* sortColumnActionGroup_ = nullptr;
    QActionGroup* sortOrderActionGroup_ = nullptr;
    QSplitter* mainSplitter_ = nullptr;
    PreviewPane* previewPane_ = nullptr;
    QTimer searchDebounceTimer_;

    QString activeSearchFilterId_;
    QString activeSearchFilterName_;
    QString activeSearchFilter_;
    bool liveStructuralRefreshDirty_ = false;
    bool liveMetadataRefreshDirty_ = false;
    bool matchCaseEnabled_ = false;
    bool matchWholeWordEnabled_ = false;
    bool regexEnabled_ = false;
    int lastSortSection_ = 0;

    int hoveredRow_ = -1;
};

#endif // KERYTHING_MAINWINDOW_H