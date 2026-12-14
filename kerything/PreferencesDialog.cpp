// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026  Reikooters <https://github.com/Reikooters>

#include "PreferencesDialog.h"

#include <algorithm>
#include <cmath>

#include <QAbstractItemView>
#include <QBuffer>
#include <QCheckBox>
#include <QColor>
#include <QComboBox>
#include <QDateTime>
#include <QDialogButtonBox>
#include <QFile>
#include <QFileDialog>
#include <QFrame>
#include <QGridLayout>
#include <QGroupBox>
#include <QHeaderView>
#include <QHBoxLayout>
#include <QIcon>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QKeyEvent>
#include <QLabel>
#include <QListWidget>
#include <QMenu>
#include <QMessageBox>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QSet>
#include <QSignalBlocker>
#include <QSize>
#include <QSizePolicy>
#include <QSplitter>
#include <QSpinBox>
#include <QStackedWidget>
#include <QStyle>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <QTextBrowser>
#include <QTextDocument>
#include <QTextOption>
#include <QTimeZone>
#include <QTimer>
#include <QToolButton>
#include <QUuid>
#include <QVBoxLayout>

#include "BlockDeviceDisplayUtils.h"
#include "DeviceCapabilities.h"
#include "HoverRowHighlight.h"
#include "PreferencesDialogPage.h"
#include "SearchFilterUtils.h"
#include "SearchResultColumns.h"

namespace {
    constexpr int DeviceIdRole = Qt::UserRole + 1;
    constexpr int InitialEnabledRole = Qt::UserRole + 2;
    constexpr int ScanWhenUnmountedRole = Qt::UserRole + 3;
    constexpr int ShowOfflineResultsRole = Qt::UserRole + 4;
    constexpr int LiveUpdatesEnabledRole = Qt::UserRole + 5;
    constexpr int SaveIndexToDiskRole = Qt::UserRole + 6;
    constexpr int RefreshOnStartupRole = Qt::UserRole + 7;
    constexpr int RefreshIndexBeforeEnablingLiveUpdatesRole = Qt::UserRole + 8;

    constexpr int IndexDeviceIdRole = Qt::UserRole + 20;
    constexpr int IndexIdRole = Qt::UserRole + 21;
    constexpr int IndexSavedAvailableRole = Qt::UserRole + 22;
    constexpr int IndexStaleRole = Qt::UserRole + 23;

    constexpr int FilterIdRole = Qt::UserRole + 40;

    constexpr int SearchFiltersJsonVersion = 1;
    constexpr qsizetype MaxFilterImportBytes = 4 * 1024 * 1024;

    QString withJsonSuffix(QString path)
    {
        if (!path.isEmpty() &&
            !path.endsWith(QStringLiteral(".json"), Qt::CaseInsensitive)) {
            path += QStringLiteral(".json");
            }

        return path;
    }

    QIcon themedIcon(const QString& iconName, const QString& fallbackIconName)
    {
        return QIcon::fromTheme(
            iconName,
            QIcon::fromTheme(fallbackIconName)
        );
    }

    void setButtonIcon(QPushButton* button, const QString& iconName, const QString& fallbackIconName)
    {
        if (!button) {
            return;
        }

        button->setIcon(themedIcon(iconName, fallbackIconName));
        button->setIconSize(QSize(16, 16));
    }

    QString formatSavedIndexSize(qint64 bytes)
    {
        if (bytes < 0) {
            return QStringLiteral("—");
        }

        static constexpr double KiB = 1024.0;
        static constexpr double MiB = KiB * 1024.0;
        static constexpr double GiB = MiB * 1024.0;

        if (bytes >= static_cast<qint64>(GiB)) {
            return QStringLiteral("%1 GiB").arg(bytes / GiB, 0, 'f', 2);
        }

        if (bytes >= static_cast<qint64>(MiB)) {
            return QStringLiteral("%1 MiB").arg(bytes / MiB, 0, 'f', 2);
        }

        if (bytes >= static_cast<qint64>(KiB)) {
            return QStringLiteral("%1 KiB").arg(bytes / KiB, 0, 'f', 2);
        }

        return QStringLiteral("%1 B").arg(bytes);
    }

    QString yesNo(bool value)
    {
        return value ? QStringLiteral("Yes") : QStringLiteral("No");
    }

    QString displayOrDash(QString value)
    {
        value = value.trimmed();
        return value.isEmpty() ? QStringLiteral("—") : value.toHtmlEscaped();
    }

    QString formatIndexTime(qint64 unixSeconds)
    {
        if (unixSeconds <= 0) {
            return QStringLiteral("—");
        }

        return QDateTime::fromSecsSinceEpoch(
            unixSeconds,
            QTimeZone::utc()
        ).toLocalTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"));
    }

    QString warningIconDataUri()
    {
        static QString cachedDataUri;

        if (!cachedDataUri.isEmpty()) {
            return cachedDataUri;
        }

        const QPixmap pixmap = QIcon::fromTheme(
            QStringLiteral("dialog-warning"),
            QIcon::fromTheme(QStringLiteral("emblem-warning"))
        ).pixmap(16, 16);

        if (pixmap.isNull()) {
            return {};
        }

        QByteArray bytes;
        QBuffer buffer(&bytes);

        if (!buffer.open(QIODevice::WriteOnly) ||
            !pixmap.save(&buffer, "PNG")) {
            return {};
        }

        cachedDataUri = QStringLiteral("data:image/png;base64,%1").arg(
            QString::fromLatin1(bytes.toBase64())
        );

        return cachedDataUri;
    }

    QString warningIconHtml(const QString& tooltip)
    {
        const QString dataUri = warningIconDataUri();

        if (dataUri.isEmpty()) {
            return QStringLiteral(
                "<span title=\"%1\" style=\"color: palette(highlight);\">⚠</span> "
            ).arg(tooltip.toHtmlEscaped());
        }

        return QStringLiteral(
            "<img src=\"%1\" width=\"16\" height=\"16\" "
            "style=\"vertical-align: middle;\" title=\"%2\"> "
        ).arg(
            dataUri,
            tooltip.toHtmlEscaped()
        );
    }

    bool indexNeedsDetailsWarning(const IndexSummary& summary, bool knownDevice)
    {
        return summary.stale ||
               !knownDevice ||
               !summary.searchable;
    }

    QString detailsSectionTitle(const QString& title)
    {
        return QStringLiteral(
            "<p style=\"margin-top: 10px; margin-bottom: 4px;\">"
            "<b>%1</b>"
            "</p>"
        ).arg(title.toHtmlEscaped());
    }

    QString detailsTableOpen()
    {
        return QStringLiteral(
            "<table width=\"100%\" cellspacing=\"0\" cellpadding=\"0\" "
            "style=\"margin-left: 0px;\">"
        );
    }

    QString detailsRow(
        const QString& label,
        const QString& value,
        Qt::Alignment valueAlignment = Qt::AlignLeft
    ) {
        const QString alignment = valueAlignment & Qt::AlignRight
            ? QStringLiteral("right")
            : QStringLiteral("left");

        return QStringLiteral(
            "<tr>"
            "<td width=\"160\" style=\"white-space: nowrap;\">"
            "<b>%1</b>"
            "</td>"
            "<td align=\"%2\">%3</td>"
            "</tr>"
        ).arg(
            label.toHtmlEscaped(),
            alignment,
            value
        );
    }

    QString staleReasonText(IndexStaleReason reason)
    {
        switch (reason) {
            case IndexStaleReason::LoadedFromDiskNeedsRefresh:
                return QStringLiteral("Needs refresh");

            case IndexStaleReason::LiveUpdatesDisabled:
                return QStringLiteral("Live updates not continuous");

            case IndexStaleReason::DaemonDisconnected:
                return QStringLiteral("Daemon disconnected");

            case IndexStaleReason::LiveUpdateFailure:
                return QStringLiteral("Live update problem");

            case IndexStaleReason::None:
            default:
                return QStringLiteral("Stale");
        }
    }

    QString staleReasonExplanation(IndexStaleReason reason)
    {
        switch (reason) {
            case IndexStaleReason::LoadedFromDiskNeedsRefresh:
                return QStringLiteral(
                    "This index was loaded from disk and has not been refreshed since Kerything started."
                );

            case IndexStaleReason::LiveUpdatesDisabled:
                return QStringLiteral(
                    "Live updates were not continuously active, so changes may have been missed."
                );

            case IndexStaleReason::DaemonDisconnected:
                return QStringLiteral(
                    "The Kerything daemon disconnected while live updates should have been active, so changes may have been missed."
                );

            case IndexStaleReason::LiveUpdateFailure:
                return QStringLiteral(
                    "Live updates reported a problem and a full rescan is recommended."
                );

            case IndexStaleReason::None:
            default:
                return QStringLiteral(
                    "This index may be out of date. Refresh it to rescan the device."
                );
        }
    }

    QString staleReasonsHtml(IndexStaleReason reasons)
    {
        QStringList lines;

        auto appendReason = [&](IndexStaleReason reason) {
            if (hasIndexStaleReason(reasons, reason)) {
                lines << QStringLiteral("<li>%1</li>").arg(
                    staleReasonExplanation(reason).toHtmlEscaped()
                );
            }
        };

        appendReason(IndexStaleReason::LoadedFromDiskNeedsRefresh);
        appendReason(IndexStaleReason::LiveUpdatesDisabled);
        appendReason(IndexStaleReason::DaemonDisconnected);
        appendReason(IndexStaleReason::LiveUpdateFailure);

        if (lines.isEmpty()) {
            return QStringLiteral("—");
        }

        return QStringLiteral("<ul style=\"margin-top: 0px; margin-bottom: 0px; margin-left: 10px; -qt-list-indent: 0;\">%1</ul>")
            .arg(lines.join(QString()));
    }

    QString statusTextForIndexSummary(const IndexSummary& summary, bool knownDevice)
    {
        if (!summary.ready) {
            return QStringLiteral("Indexing");
        }

        if (summary.stale) {
            const QString staleText =
                staleReasonText(primaryIndexStaleReason(summary.staleReasons));

            return summary.searchable
                ? staleText
                : QStringLiteral("%1, hidden offline").arg(staleText);
        }

        if (!knownDevice) {
            return summary.searchable
                ? QStringLiteral("Device unavailable")
                : QStringLiteral("Unavailable");
        }

        if (!summary.mounted && summary.searchable) {
            return QStringLiteral("Ready, offline");
        }

        if (!summary.searchable) {
            return QStringLiteral("Hidden offline");
        }

        return QStringLiteral("Ready");
    }

    QString statusExplanationForIndexSummary(const IndexSummary& summary, bool knownDevice)
    {
        if (!summary.ready) {
            return QStringLiteral("Kerything is currently building this index.");
        }

        if (summary.stale && summary.searchable) {
            return staleReasonExplanation(
                primaryIndexStaleReason(summary.staleReasons)
            );
        }

        if (summary.stale) {
            return QStringLiteral("%1 This index is currently hidden from search results.").arg(
                staleReasonExplanation(
                    primaryIndexStaleReason(summary.staleReasons)
                )
            );
        }

        if (!knownDevice && summary.searchable) {
            return QStringLiteral(
                "The indexed device is no longer visible in the current device list. "
                "Offline results can still appear in search results."
            );
        }

        if (!knownDevice) {
            return QStringLiteral(
                "The indexed device is no longer visible in the current device list."
            );
        }

        if (!summary.mounted && summary.searchable) {
            return QStringLiteral(
                "The device is not mounted, but offline results are enabled for this index."
            );
        }

        if (!summary.searchable) {
            return QStringLiteral(
                "The device is not mounted and offline results are disabled, so this index is hidden from search results."
            );
        }

        return QStringLiteral("This index is ready and searchable.");
    }

    QString selectedIndexDetailsHtml(
        const IndexSummary& summary,
        const QString& displayName,
        bool knownDevice
    ) {
        const QLocale locale;

        const qsizetype liveRecords = std::max<qsizetype>(
            0,
            summary.recordCount - summary.deletedRecordCount
        );

        const QString status = statusTextForIndexSummary(summary, knownDevice);
        const QString statusExplanation = statusExplanationForIndexSummary(summary, knownDevice);
        const bool showWarning = indexNeedsDetailsWarning(summary, knownDevice);

        QString savedIndexModifiedText = QStringLiteral("—");
        if (summary.savedIndexModifiedAt.isValid()) {
            savedIndexModifiedText = summary.savedIndexModifiedAt
                .toLocalTime()
                .toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"));
        }

        QString mountPointsText = QStringLiteral("—");
        if (!summary.mountPoints.isEmpty()) {
            QStringList escapedMountPoints;
            escapedMountPoints.reserve(summary.mountPoints.size());

            for (const QString& mountPoint : summary.mountPoints) {
                escapedMountPoints << mountPoint.toHtmlEscaped();
            }

            mountPointsText = escapedMountPoints.join(QStringLiteral("<br>"));
        }

        const QString statusValue = showWarning
            ? warningIconHtml(statusExplanation) + status.toHtmlEscaped()
            : status.toHtmlEscaped();

        QString html;
        html += detailsTableOpen();
        html += detailsRow(QStringLiteral("Name:"), displayName.toHtmlEscaped());
        html += detailsRow(QStringLiteral("Status:"), statusValue);
        html += detailsRow(QStringLiteral("Status note:"), statusExplanation.toHtmlEscaped());
        if (indexStaleReasonCount(summary.staleReasons) >= 2) {
            html += detailsRow(
                QStringLiteral("Stale reasons:"),
                staleReasonsHtml(summary.staleReasons)
            );
        }
        html += detailsRow(QStringLiteral("Searchable:"), yesNo(summary.searchable));
        html += detailsRow(QStringLiteral("Mounted:"), yesNo(summary.mounted));
        html += detailsRow(QStringLiteral("Offline results:"), yesNo(summary.showOfflineResults));
        html += detailsRow(QStringLiteral("Filesystem:"), displayOrDash(summary.fsType));
        html += detailsRow(QStringLiteral("Last full scan:"), formatIndexTime(summary.lastIndexedTime).toHtmlEscaped());
        html += detailsRow(
            QStringLiteral("Last updated:"),
            formatIndexTime(summary.lastUpdatedTime).toHtmlEscaped()
        );
        html += QStringLiteral("</table>");

        html += detailsSectionTitle(QStringLiteral("Records"));
        html += detailsTableOpen();
        html += detailsRow(QStringLiteral("Live records:"), locale.toString(liveRecords));
        html += detailsRow(QStringLiteral("Deleted records:"), locale.toString(summary.deletedRecordCount));
        html += detailsRow(QStringLiteral("Total stored records:"), locale.toString(summary.recordCount));
        html += QStringLiteral("</table>");

        html += detailsSectionTitle(QStringLiteral("Locations"));
        html += detailsTableOpen();
        html += detailsRow(QStringLiteral("Primary mount point:"), displayOrDash(summary.primaryMountPoint));
        html += detailsRow(QStringLiteral("All mount points:"), mountPointsText);
        html += QStringLiteral("</table>");

        html += detailsSectionTitle(QStringLiteral("Device"));
        html += detailsTableOpen();
        html += detailsRow(QStringLiteral("Device node:"), displayOrDash(summary.devNode));
        html += detailsRow(QStringLiteral("Device ID:"), displayOrDash(summary.deviceId));
        html += detailsRow(QStringLiteral("Label:"), displayOrDash(summary.label));
        html += QStringLiteral("</table>");

        html += detailsSectionTitle(QStringLiteral("Saved index"));
        html += detailsTableOpen();
        html += detailsRow(QStringLiteral("Available:"), yesNo(summary.savedIndexAvailable));
        html += detailsRow(
            QStringLiteral("Size:"),
            summary.savedIndexAvailable
                ? formatSavedIndexSize(summary.savedIndexSizeBytes).toHtmlEscaped()
                : QStringLiteral("—")
        );
        html += detailsRow(QStringLiteral("Modified:"), savedIndexModifiedText.toHtmlEscaped());
        html += QStringLiteral("</table>");

        return html;
    }

    bool moveTableSelectionToEdge(QTableWidget* table, QKeyEvent* keyEvent)
    {
        if (!table || table->rowCount() <= 0 || keyEvent->modifiers() != Qt::NoModifier) {
            return false;
        }

        if (keyEvent->key() != Qt::Key_Home && keyEvent->key() != Qt::Key_End) {
            return false;
        }

        const int row = keyEvent->key() == Qt::Key_Home
            ? 0
            : table->rowCount() - 1;

        const int column = table->currentColumn() >= 0
            ? table->currentColumn()
            : 0;

        table->setCurrentCell(row, column);
        table->scrollToItem(table->item(row, column), QAbstractItemView::PositionAtCenter);
        return true;
    }

    struct TableScrollPosition {
        int vertical = 0;
        int horizontal = 0;
    };

    TableScrollPosition captureTableScrollPosition(const QTableWidget* table)
    {
        if (!table) {
            return {};
        }

        const auto* verticalScrollBar = table->verticalScrollBar();
        const auto* horizontalScrollBar = table->horizontalScrollBar();

        return TableScrollPosition{
            .vertical = verticalScrollBar ? verticalScrollBar->value() : 0,
            .horizontal = horizontalScrollBar ? horizontalScrollBar->value() : 0,
        };
    }

    void restoreTableScrollPosition(QTableWidget* table, TableScrollPosition position)
    {
        if (!table) {
            return;
        }

        if (auto* verticalScrollBar = table->verticalScrollBar()) {
            verticalScrollBar->setValue(std::clamp(
                position.vertical,
                verticalScrollBar->minimum(),
                verticalScrollBar->maximum()
            ));
        }

        if (auto* horizontalScrollBar = table->horizontalScrollBar()) {
            horizontalScrollBar->setValue(std::clamp(
                position.horizontal,
                horizontalScrollBar->minimum(),
                horizontalScrollBar->maximum()
            ));
        }
    }

    void restoreTableScrollPositionSoon(
        QObject* context,
        QTableWidget* table,
        TableScrollPosition position,
        const quint64* restoreToken,
        quint64 expectedRestoreToken
    ) {
        auto restoreIfCurrent = [table, position, restoreToken, expectedRestoreToken]() {
            if (!restoreToken || *restoreToken != expectedRestoreToken) {
                return;
            }

            restoreTableScrollPosition(table, position);
        };

        restoreIfCurrent();

        QTimer::singleShot(0, context, restoreIfCurrent);
        QTimer::singleShot(25, context, restoreIfCurrent);
    }

    void noteTableUserScroll(quint64& restoreToken)
    {
        /*
         * Cancel any delayed restore captured before the user's latest scroll input.
         * Otherwise a singleShot restore can pull the table back to an older position
         * while the user is actively scrolling.
         */
        ++restoreToken;
    }

    bool isScrollNavigationKey(QKeyEvent* keyEvent)
    {
        if (!keyEvent) {
            return false;
        }

        switch (keyEvent->key()) {
            case Qt::Key_Up:
            case Qt::Key_Down:
            case Qt::Key_PageUp:
            case Qt::Key_PageDown:
            case Qt::Key_Home:
            case Qt::Key_End:
                return true;

            default:
                return false;
        }
    }
}

PreferencesDialog::PreferencesDialog(
    Preferences& preferences,
    const std::vector<BlockDevice>& knownDevices,
    const std::vector<IndexSummary>& indexSummaries,
    QWidget* parent
)
    : QDialog(parent),
      preferences_(preferences),
      knownDevices_(knownDevices),
      indexSummaries_(indexSummaries)
{
    setWindowTitle(QStringLiteral("Configure Kerything"));
    resize(980, 700);

    for (const BlockDevice& blockDevice : knownDevices_) {
        if (!blockDevice.deviceId.isEmpty()) {
            knownDeviceById_.insert(blockDevice.deviceId, blockDevice);
        }
    }

    for (const IndexedDevicePreference& preference : preferences_.indexedDevicePreferences()) {
        if (!preference.deviceId.isEmpty()) {
            originalPreferencesByDeviceId_.insert(preference.deviceId, preference);
        }
    }

    originalSearchFilters_ = preferences_.searchFilters();

    auto* rootLayout = new QVBoxLayout(this);
    auto* contentLayout = new QHBoxLayout();

    navigation_ = new QListWidget(this);
    navigation_->setFixedWidth(180);
    navigation_->setSelectionMode(QAbstractItemView::SingleSelection);

    pages_ = new QStackedWidget(this);

    populateNavigation();

    contentLayout->addWidget(navigation_);
    contentLayout->addWidget(pages_, 1);

    rootLayout->addLayout(contentLayout, 1);

    buttonBox_ = new QDialogButtonBox(
        QDialogButtonBox::Ok | QDialogButtonBox::Cancel | QDialogButtonBox::Apply,
        this
    );

    applyButton_ = buttonBox_->button(QDialogButtonBox::Apply);
    applyButton_->setEnabled(false);

    connect(buttonBox_, &QDialogButtonBox::accepted, this, [this]() {
        if (applyChanges()) {
            accept();
        }
    });

    connect(buttonBox_, &QDialogButtonBox::rejected, this, &QDialog::reject);

    connect(applyButton_, &QPushButton::clicked, this, [this]() {
        applyChanges();
    });

    rootLayout->addWidget(buttonBox_);

    if (navigation_->count() > 0) {
        navigation_->setCurrentRow(0);
    }

    updateApplyButtonEnabled();
}

bool PreferencesDialog::eventFilter(QObject* watched, QEvent* event)
{
    if (selectedIndexDetailsText_ &&
        (watched == selectedIndexDetailsText_->viewport() ||
         watched == selectedIndexDetailsText_->verticalScrollBar())) {
        switch (event->type()) {
            case QEvent::Wheel:
            case QEvent::MouseButtonPress:
            case QEvent::MouseMove:
            case QEvent::MouseButtonRelease:
                noteSelectedIndexDetailsUserScroll();
                break;

            default:
                break;
        }
    }

    if (deviceTable_ &&
        (watched == deviceTable_->viewport() ||
         watched == deviceTable_->verticalScrollBar())) {
        switch (event->type()) {
            case QEvent::Wheel:
            case QEvent::MouseButtonPress:
            case QEvent::MouseMove:
            case QEvent::MouseButtonRelease:
                noteTableUserScroll(deviceTableScrollRestoreToken_);
                break;

            default:
                break;
        }
    }

    if (indexTable_ &&
        (watched == indexTable_->viewport() ||
         watched == indexTable_->verticalScrollBar())) {
        switch (event->type()) {
            case QEvent::Wheel:
            case QEvent::MouseButtonPress:
            case QEvent::MouseMove:
            case QEvent::MouseButtonRelease:
                noteTableUserScroll(indexTableScrollRestoreToken_);
                break;

            default:
                break;
        }
    }

    if (event->type() == QEvent::KeyPress) {
        auto* keyEvent = dynamic_cast<QKeyEvent*>(event);

        if (watched == deviceTable_) {
            if (isScrollNavigationKey(keyEvent)) {
                noteTableUserScroll(deviceTableScrollRestoreToken_);
            }

            if (keyEvent->key() == Qt::Key_Space && keyEvent->modifiers() == Qt::NoModifier) {
                toggleDeviceRowChecked(deviceTable_->currentRow());
                return true;
            }

            if (moveTableSelectionToEdge(deviceTable_, keyEvent)) {
                return true;
            }
        }
        else if (watched == indexTable_) {
            if (isScrollNavigationKey(keyEvent)) {
                noteTableUserScroll(indexTableScrollRestoreToken_);
            }

            if (moveTableSelectionToEdge(indexTable_, keyEvent)) {
                return true;
            }
        }
        else if (watched == filterTable_) {
            if (moveTableSelectionToEdge(filterTable_, keyEvent)) {
                return true;
            }
        }
    }

    return QDialog::eventFilter(watched, event);
}

void PreferencesDialog::setCurrentPage(PreferencesDialogPage page)
{
    if (!navigation_ || !pages_) {
        return;
    }

    const int pageId = static_cast<int>(page);

    for (int row = 0; row < navigation_->count(); ++row) {
        if (navigation_->item(row)->data(Qt::UserRole).toInt() != pageId) {
            continue;
        }

        navigation_->setCurrentRow(row);

        if (QWidget* widget = pageWidgets_.value(pageId, nullptr)) {
            pages_->setCurrentWidget(widget);
        }

        if (page == PreferencesDialogPage::Devices) {
            scheduleSelectedDeviceDetailsHeightUpdate();
        } else if (page == PreferencesDialogPage::Indexes) {
            scheduleSelectedIndexDetailsUpdate();
        }

        return;
    }
}

void PreferencesDialog::setAutoRefreshResultsForLiveUpdates(bool enabled)
{
    if (!autoRefreshLiveUpdatesCheckBox_) {
        return;
    }

    const QSignalBlocker blocker(autoRefreshLiveUpdatesCheckBox_);
    autoRefreshLiveUpdatesCheckBox_->setChecked(enabled);
    updateApplyButtonEnabled();
}

void PreferencesDialog::setShowFiltersDropdown(bool enabled)
{
    if (!showFiltersDropdownCheckBox_) {
        return;
    }

    const QSignalBlocker blocker(showFiltersDropdownCheckBox_);
    showFiltersDropdownCheckBox_->setChecked(enabled);
    updateApplyButtonEnabled();
}

void PreferencesDialog::setShowPreviewPane(bool enabled)
{
    if (!showPreviewPaneCheckBox_) {
        return;
    }

    const QSignalBlocker blocker(showPreviewPaneCheckBox_);
    showPreviewPaneCheckBox_->setChecked(enabled);
    updateApplyButtonEnabled();
}

void PreferencesDialog::appendSearchFilter(const SearchFilterPreference& filter)
{
    if (!filterTable_) {
        return;
    }

    for (int row = 0; row < filterTable_->rowCount(); ++row) {
        const auto* nameItem = filterTable_->item(row, FilterNameColumn);
        if (nameItem && nameItem->data(FilterIdRole).toString() == filter.id) {
            return;
        }
    }

    originalSearchFilters_.push_back(filter);

    const int row = filterTable_->rowCount();
    filterTable_->insertRow(row);

    auto* nameItem = new QTableWidgetItem(filter.name);
    nameItem->setData(FilterIdRole, filter.id);

    auto* macroItem = new QTableWidgetItem(filter.macro);
    macroItem->setToolTip(
        filter.macro.trimmed().isEmpty()
            ? QStringLiteral("Optional macro. Example: audio lets you type audio: in the search box.")
            : QStringLiteral("%1:").arg(filter.macro.trimmed())
    );

    auto* queryItem = new QTableWidgetItem(filter.query);
    queryItem->setToolTip(filter.query);

    filterTable_->setItem(row, FilterNameColumn, nameItem);
    filterTable_->setItem(row, FilterMacroColumn, macroItem);
    filterTable_->setItem(row, FilterQueryColumn, queryItem);

    updateFilterButtonStates();
    updateApplyButtonEnabled();
}

void PreferencesDialog::setKnownDevices(const std::vector<BlockDevice>& knownDevices)
{
    QString selectedDeviceId;
    const TableScrollPosition deviceTableScrollPosition =
        captureTableScrollPosition(deviceTable_);
    const quint64 restoreToken = ++deviceTableScrollRestoreToken_;

    struct CurrentDeviceState {
        bool enabled = false;
        bool scanWhenUnmounted = true;
        bool showOfflineResults = true;
        bool liveUpdatesEnabled = true;
        bool saveIndexToDisk = true;
        bool refreshOnStartup = true;
        bool refreshIndexBeforeEnablingLiveUpdates = true;
    };

    QHash<QString, CurrentDeviceState> currentStateByDeviceId;

    if (deviceTable_) {
        const int currentRow = deviceTable_->currentRow();
        if (currentRow >= 0 && currentRow < deviceTable_->rowCount()) {
            if (const auto* item = deviceTable_->item(currentRow, DeviceEnabledColumn)) {
                selectedDeviceId = item->data(DeviceIdRole).toString();
            }
        }

        for (int row = 0; row < deviceTable_->rowCount(); ++row) {
            const auto* item = deviceTable_->item(row, DeviceEnabledColumn);
            if (!item) {
                continue;
            }

            const QString deviceId = item->data(DeviceIdRole).toString();
            if (deviceId.isEmpty()) {
                continue;
            }

            currentStateByDeviceId.insert(deviceId, CurrentDeviceState{
                .enabled = item->checkState() == Qt::Checked,
                .scanWhenUnmounted = item->data(ScanWhenUnmountedRole).toBool(),
                .showOfflineResults = item->data(ShowOfflineResultsRole).toBool(),
                .liveUpdatesEnabled = item->data(LiveUpdatesEnabledRole).toBool(),
                .saveIndexToDisk = item->data(SaveIndexToDiskRole).toBool(),
                .refreshOnStartup = item->data(RefreshOnStartupRole).toBool(),
                .refreshIndexBeforeEnablingLiveUpdates =
                    item->data(RefreshIndexBeforeEnablingLiveUpdatesRole).toBool(),
            });
        }
    }

    knownDevices_ = knownDevices;

    knownDeviceById_.clear();
    for (const BlockDevice& blockDevice : knownDevices_) {
        if (!blockDevice.deviceId.isEmpty()) {
            knownDeviceById_.insert(blockDevice.deviceId, blockDevice);
        }
    }

    if (!deviceTable_) {
        updateApplyButtonEnabled();
        return;
    }

    populateDeviceTable();

    for (int row = 0; row < deviceTable_->rowCount(); ++row) {
        auto* item = deviceTable_->item(row, DeviceEnabledColumn);
        if (!item) {
            continue;
        }

        const QString deviceId = item->data(DeviceIdRole).toString();
        const auto it = currentStateByDeviceId.constFind(deviceId);
        if (it == currentStateByDeviceId.constEnd()) {
            continue;
        }

        item->setCheckState(it->enabled ? Qt::Checked : Qt::Unchecked);
        item->setData(ScanWhenUnmountedRole, it->scanWhenUnmounted);
        item->setData(ShowOfflineResultsRole, it->showOfflineResults);
        item->setData(LiveUpdatesEnabledRole, it->liveUpdatesEnabled);
        item->setData(SaveIndexToDiskRole, it->saveIndexToDisk);
        item->setData(RefreshOnStartupRole, it->refreshOnStartup);
        item->setData(
            RefreshIndexBeforeEnablingLiveUpdatesRole,
            it->refreshIndexBeforeEnablingLiveUpdates
        );
    }

    int rowToSelect = -1;
    if (!selectedDeviceId.isEmpty()) {
        for (int row = 0; row < deviceTable_->rowCount(); ++row) {
            const auto* item = deviceTable_->item(row, DeviceEnabledColumn);
            if (item && item->data(DeviceIdRole).toString() == selectedDeviceId) {
                rowToSelect = row;
                break;
            }
        }
    }

    if (rowToSelect < 0 && deviceTable_->rowCount() > 0) {
        rowToSelect = 0;
    }

    if (rowToSelect >= 0) {
        deviceTable_->setCurrentCell(rowToSelect, DeviceNameColumn);
    }

    restoreTableScrollPositionSoon(
        this,
        deviceTable_,
        deviceTableScrollPosition,
        &deviceTableScrollRestoreToken_,
        restoreToken
    );

    updateApplyButtonEnabled();
}

void PreferencesDialog::setIndexSummaries(const std::vector<IndexSummary>& indexSummaries)
{
    QString selectedDeviceId;
    quint64 selectedIndexId = 0;
    const TableScrollPosition indexTableScrollPosition =
        captureTableScrollPosition(indexTable_);
    const quint64 restoreToken = ++indexTableScrollRestoreToken_;

    if (indexTable_) {
        const int currentRow = indexTable_->currentRow();
        if (currentRow >= 0 && currentRow < indexTable_->rowCount()) {
            if (const auto* item = indexTable_->item(currentRow, IndexNameColumn)) {
                selectedDeviceId = item->data(IndexDeviceIdRole).toString();
                selectedIndexId = item->data(IndexIdRole).toULongLong();
            }
        }
    }

    indexSummaries_ = indexSummaries;

    if (!indexTable_) {
        return;
    }

    populateIndexTable();

    int rowToSelect = -1;
    if (!selectedDeviceId.isEmpty()) {
        for (int row = 0; row < indexTable_->rowCount(); ++row) {
            const auto* item = indexTable_->item(row, IndexNameColumn);
            if (item && item->data(IndexDeviceIdRole).toString() == selectedDeviceId) {
                rowToSelect = row;
                break;
            }
        }
    }

    if (rowToSelect < 0 && indexTable_->rowCount() > 0) {
        rowToSelect = 0;
    }

    if (rowToSelect >= 0) {
        /*
         * Preserve the currently displayed index identity across the table rebuild.
         * setCurrentCell() can emit currentCellChanged(), which refreshes the details
         * immediately, so these need to be restored before changing the current cell.
         */
        selectedIndexDetailsDeviceId_ = selectedDeviceId;
        selectedIndexDetailsIndexId_ = selectedIndexId;

        indexTable_->setCurrentCell(rowToSelect, IndexNameColumn);
    }

    restoreTableScrollPositionSoon(
        this,
        indexTable_,
        indexTableScrollPosition,
        &indexTableScrollRestoreToken_,
        restoreToken
    );

    scheduleSelectedIndexDetailsUpdate();
}

void PreferencesDialog::updateSelectedIndexDetails()
{
    if (!selectedIndexDetailsText_ || !indexTable_) {
        return;
    }

    const int row = indexTable_->currentRow();
    if (row < 0 || row >= indexTable_->rowCount()) {
        selectedIndexDetailsDeviceId_.clear();
        selectedIndexDetailsIndexId_ = 0;
        ++selectedIndexDetailsScrollRestoreToken_;
        selectedIndexDetailsText_->setHtml(QStringLiteral("No index selected."));
        return;
    }

    const auto* nameItem = indexTable_->item(row, IndexNameColumn);
    const QString deviceId = nameItem
        ? nameItem->data(IndexDeviceIdRole).toString()
        : QString();

    const quint64 indexId = nameItem
        ? nameItem->data(IndexIdRole).toULongLong()
        : 0;

    const bool sameDisplayedIndex =
        selectedIndexDetailsIndexId_ == indexId &&
        selectedIndexDetailsDeviceId_ == deviceId;

    const int previousScrollValue =
        sameDisplayedIndex && selectedIndexDetailsText_->verticalScrollBar()
            ? selectedIndexDetailsText_->verticalScrollBar()->value()
            : 0;

    const auto summaryIt = std::ranges::find_if(
        indexSummaries_,
        [&](const IndexSummary& summary) {
            if (indexId != 0 && summary.indexId == indexId) {
                return true;
            }

            return !deviceId.isEmpty() && summary.deviceId == deviceId;
        }
    );

    if (summaryIt == indexSummaries_.end()) {
        selectedIndexDetailsDeviceId_.clear();
        selectedIndexDetailsIndexId_ = 0;
        ++selectedIndexDetailsScrollRestoreToken_;
        selectedIndexDetailsText_->setHtml(QStringLiteral("No index selected."));
        return;
    }

    const bool knownDevice =
        !summaryIt->deviceId.isEmpty() &&
        knownDeviceById_.contains(summaryIt->deviceId);

    const QString displayName = nameItem
        ? nameItem->text()
        : displayNameForIndexSummary(*summaryIt, knownDeviceById_);

    const quint64 restoreToken = ++selectedIndexDetailsScrollRestoreToken_;

    selectedIndexDetailsText_->setHtml(
        selectedIndexDetailsHtml(*summaryIt, displayName, knownDevice)
    );

    selectedIndexDetailsDeviceId_ = deviceId;
    selectedIndexDetailsIndexId_ = indexId;

    auto* scrollBar = selectedIndexDetailsText_->verticalScrollBar();
    if (!scrollBar) {
        return;
    }

    auto restoreScroll = [this, restoreToken, previousScrollValue]() {
        if (restoreToken != selectedIndexDetailsScrollRestoreToken_ ||
            !selectedIndexDetailsText_ ||
            !selectedIndexDetailsText_->verticalScrollBar()) {
            return;
        }

        auto* currentScrollBar = selectedIndexDetailsText_->verticalScrollBar();
        currentScrollBar->setValue(std::clamp(
            previousScrollValue,
            currentScrollBar->minimum(),
            currentScrollBar->maximum()
        ));
    };

    if (!sameDisplayedIndex) {
        scrollBar->setValue(0);
        return;
    }

    restoreScroll();

    connect(
        scrollBar,
        &QScrollBar::rangeChanged,
        selectedIndexDetailsText_,
        [restoreScroll](int, int) {
            restoreScroll();
        },
        Qt::SingleShotConnection
    );

    QTimer::singleShot(0, this, restoreScroll);
    QTimer::singleShot(25, this, restoreScroll);
    QTimer::singleShot(100, this, restoreScroll);
}

void PreferencesDialog::updateSelectedDeviceDetailsHeight()
{
    if (!selectedDeviceDetailsText_) {
        return;
    }

    static constexpr int MaxDetailsHeight = 190;

    QTextDocument* document = selectedDeviceDetailsText_->document();
    if (!document) {
        return;
    }

    document->setDocumentMargin(0);

    QTextOption textOption = document->defaultTextOption();
    textOption.setWrapMode(QTextOption::WordWrap);
    document->setDefaultTextOption(textOption);

    const int viewportWidth = selectedDeviceDetailsText_->viewport()
        ? selectedDeviceDetailsText_->viewport()->width()
        : selectedDeviceDetailsText_->width();

    if (viewportWidth > 0) {
        document->setTextWidth(viewportWidth);
    }

    const int contentHeight =
        std::max(1, static_cast<int>(std::ceil(document->size().height())));

    const int detailsHeight = std::min(contentHeight, MaxDetailsHeight);

    selectedDeviceDetailsText_->setMinimumHeight(detailsHeight);
    selectedDeviceDetailsText_->setMaximumHeight(detailsHeight);

    if (selectedDeviceDetailsText_->verticalScrollBar()) {
        selectedDeviceDetailsText_->verticalScrollBar()->setValue(0);
    }
}

void PreferencesDialog::noteSelectedIndexDetailsUserScroll()
{
    selectedIndexDetailsLastUserScrollMs_ = QDateTime::currentMSecsSinceEpoch();

    /*
     * Cancel any queued delayed restore captured before the user's latest scroll.
     * Otherwise a singleShot restore can pull the scroll position backwards while
     * the user is still scrolling.
     */
    ++selectedIndexDetailsScrollRestoreToken_;
}

void PreferencesDialog::scheduleSelectedIndexDetailsUpdate()
{
    static constexpr qint64 UserScrollIdleDelayMs = 250;

    if (!selectedIndexDetailsText_) {
        return;
    }

    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const qint64 msSinceUserScroll = now - selectedIndexDetailsLastUserScrollMs_;

    if (selectedIndexDetailsLastUserScrollMs_ > 0 &&
        msSinceUserScroll >= 0 &&
        msSinceUserScroll < UserScrollIdleDelayMs) {
        if (selectedIndexDetailsUpdatePending_) {
            return;
        }

        selectedIndexDetailsUpdatePending_ = true;

        QTimer::singleShot(UserScrollIdleDelayMs - msSinceUserScroll, this, [this]() {
            selectedIndexDetailsUpdatePending_ = false;
            scheduleSelectedIndexDetailsUpdate();
        });

        return;
    }

    updateSelectedIndexDetails();
}

void PreferencesDialog::scheduleSelectedDeviceDetailsHeightUpdate()
{
    if (!selectedDeviceDetailsText_) {
        return;
    }

    QTimer::singleShot(0, this, [this]() {
        updateSelectedDeviceDetailsHeight();
    });
}

void PreferencesDialog::populateNavigation()
{
    auto addPage = [this](
        PreferencesDialogPage id,
        const QString& title,
        QWidget* widget
    ) {
        const int pageId = static_cast<int>(id);
        pages_->addWidget(widget);
        pageWidgets_.insert(pageId, widget);

        auto* item = new QListWidgetItem(title, navigation_);
        item->setData(Qt::UserRole, pageId);
    };

    addPage(PreferencesDialogPage::Devices,
            QStringLiteral("Devices"), createDevicesPage());
    addPage(PreferencesDialogPage::Indexes,
            QStringLiteral("Indexes"), createIndexesPage());
    addPage(PreferencesDialogPage::Filters,
            QStringLiteral("Filters"), createFiltersPage());
    addPage(PreferencesDialogPage::SearchBehavior,
            QStringLiteral("Search Behavior"), createSearchBehaviorPage());
    addPage(PreferencesDialogPage::Windows,
            QStringLiteral("Windows"), createWindowsPage());
    addPage(PreferencesDialogPage::Interface,
            QStringLiteral("Interface"), createInterfacePage());
    addPage(PreferencesDialogPage::Sorting,
            QStringLiteral("Sorting"), createSortingPage());
    addPage(PreferencesDialogPage::Advanced,
            QStringLiteral("Advanced"), createAdvancedPage());

    connect(navigation_, &QListWidget::currentRowChanged, this, [this](int row) {
        const auto* item = navigation_->item(row);
        if (!item) {
            return;
        }

        QWidget* widget = pageWidgets_.value(
            item->data(Qt::UserRole).toInt(), nullptr);
        if (widget) {
            pages_->setCurrentWidget(widget);
        }
    });

    connect(pages_, &QStackedWidget::currentChanged, this, [this](int) {
        QWidget* widget = pages_->currentWidget();

        if (widget == pageWidgets_.value(
                static_cast<int>(PreferencesDialogPage::Devices), nullptr)) {
            scheduleSelectedDeviceDetailsHeightUpdate();
        } else if (widget == pageWidgets_.value(
                       static_cast<int>(PreferencesDialogPage::Indexes), nullptr)) {
            scheduleSelectedIndexDetailsUpdate();
        }
    });
}

QWidget* PreferencesDialog::createDevicesPage()
{
    auto* page = new QWidget(this);
    auto* layout = new QVBoxLayout(page);

    auto* title = new QLabel(
        QStringLiteral(
            "<h2>Devices</h2>"
            "<p>Choose which devices Kerything indexes. Enabling a mounted device starts indexing immediately. "
            "Unmounted indexing is available only for filesystems with low-level raw scanners, currently EXT4 and NTFS. "
            "Other filesystems are indexed through Linux’s mounted filesystem APIs and must be mounted to be scanned.</p>"
        ),
        page
    );
    title->setWordWrap(true);
    layout->addWidget(title);

    deviceTable_ = new QTableWidget(page);
    deviceTable_->setColumnCount(DeviceColumnCount);
    deviceTable_->setHorizontalHeaderLabels({
        QStringLiteral("Index"),
        QStringLiteral("Name"),
        QStringLiteral("Status"),
        QStringLiteral("Filesystem"),
        QStringLiteral("Mount point"),
        QStringLiteral("Device"),
        QStringLiteral("Model"),
    });

    deviceTable_->setSelectionBehavior(QAbstractItemView::SelectRows);
    deviceTable_->setSelectionMode(QAbstractItemView::SingleSelection);
    deviceTable_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    deviceTable_->setAlternatingRowColors(true);
    deviceTable_->setShowGrid(false);
    deviceTable_->setWordWrap(false);
    deviceTable_->verticalHeader()->setVisible(false);
    deviceTable_->horizontalHeader()->setSectionResizeMode(DeviceEnabledColumn, QHeaderView::ResizeToContents);
    deviceTable_->horizontalHeader()->setSectionResizeMode(DeviceNameColumn, QHeaderView::ResizeToContents);
    deviceTable_->horizontalHeader()->setSectionResizeMode(DeviceStatusColumn, QHeaderView::ResizeToContents);
    deviceTable_->horizontalHeader()->setSectionResizeMode(DeviceFsTypeColumn, QHeaderView::ResizeToContents);
    deviceTable_->horizontalHeader()->setSectionResizeMode(DeviceMountPointColumn, QHeaderView::Stretch);
    deviceTable_->horizontalHeader()->setSectionResizeMode(DeviceNodeColumn, QHeaderView::ResizeToContents);
    deviceTable_->horizontalHeader()->setSectionResizeMode(DeviceModelColumn, QHeaderView::ResizeToContents);
    installHoverRowHighlight(deviceTable_);
    deviceTable_->installEventFilter(this);
    deviceTable_->viewport()->installEventFilter(this);
    if (deviceTable_->verticalScrollBar()) {
        deviceTable_->verticalScrollBar()->installEventFilter(this);
    }

    populateDeviceTable();

    layout->addWidget(deviceTable_, 1);

    auto* optionsGroup = new QGroupBox(QStringLiteral("Selected device options"), page);
    auto* optionsLayout = new QVBoxLayout(optionsGroup);
    optionsLayout->setSpacing(3);

    selectedDeviceDetailsText_ = new QTextBrowser(optionsGroup);
    selectedDeviceDetailsText_->setReadOnly(true);
    selectedDeviceDetailsText_->setOpenLinks(false);
    selectedDeviceDetailsText_->setFrameShape(QFrame::NoFrame);
    selectedDeviceDetailsText_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    selectedDeviceDetailsText_->setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    selectedDeviceDetailsText_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    selectedDeviceDetailsText_->setFocusPolicy(Qt::NoFocus);
    selectedDeviceDetailsText_->setTextInteractionFlags(Qt::NoTextInteraction);
    selectedDeviceDetailsText_->setAutoFillBackground(false);
    selectedDeviceDetailsText_->viewport()->setAutoFillBackground(false);
    selectedDeviceDetailsText_->setStyleSheet(QStringLiteral(
        "QTextBrowser {"
        "  background: transparent;"
        "  border: none;"
        "}"
        "QTextBrowser viewport {"
        "  background: transparent;"
        "}"
    ));
    selectedDeviceDetailsText_->document()->setDocumentMargin(0);

    scanWhenUnmountedCheckBox_ = new QCheckBox(
        QStringLiteral("Scan this device even when it is not mounted"),
        optionsGroup
    );

    showOfflineResultsCheckBox_ = new QCheckBox(
        QStringLiteral("Keep this device searchable when it is not mounted"),
        optionsGroup
    );

    saveIndexToDiskCheckBox_ = new QCheckBox(
        QStringLiteral("Save this device's index to disk for faster startup"),
        optionsGroup
    );
    saveIndexToDiskCheckBox_->setToolTip(
        QStringLiteral(
            "Stores this device's index in your user data directory so Kerything can load it\n"
            "next time without waiting for a full scan."
        )
    );

    refreshOnStartupCheckBox_ = new QCheckBox(
        QStringLiteral("Refresh this device's index when Kerything starts"),
        optionsGroup
    );
    refreshOnStartupCheckBox_->setToolTip(
        QStringLiteral(
            "When enabled, Kerything performs a full scan of this device on startup.\n"
            "This occurs after loading the saved index if one is available.\n\n"
            "If saving this device's index to disk is enabled, you can disable this\n"
            "option for devices that rarely change."
        )
    );

    optionsLayout->addWidget(selectedDeviceDetailsText_);
    optionsLayout->addWidget(scanWhenUnmountedCheckBox_);
    optionsLayout->addWidget(showOfflineResultsCheckBox_);
    optionsLayout->addWidget(saveIndexToDiskCheckBox_);
    optionsLayout->addWidget(refreshOnStartupCheckBox_);

    auto* liveUpdatesRow = new QWidget(optionsGroup);
    auto* liveUpdatesRowLayout = new QGridLayout(liveUpdatesRow);
    liveUpdatesRowLayout->setContentsMargins(0, 0, 0, 0);
    liveUpdatesRowLayout->setHorizontalSpacing(18);

    liveUpdatesWarningIconLabel_ = new QLabel(liveUpdatesRow);
    liveUpdatesWarningIconLabel_->setPixmap(
        QIcon::fromTheme(QStringLiteral("dialog-warning")).pixmap(16, 16)
    );
    liveUpdatesWarningIconLabel_->setVisible(false);

    liveUpdatesEnabledCheckBox_ = new QCheckBox(
        QStringLiteral("Watch this device for live updates when mounted"),
        liveUpdatesRow
    );

    refreshIndexBeforeEnablingLiveUpdatesCheckBox_ = new QCheckBox(
        QStringLiteral("Refresh this device's index now"),
        liveUpdatesRow
    );
    refreshIndexBeforeEnablingLiveUpdatesCheckBox_->setToolTip(
        QStringLiteral(
            "When applying this change to live updates, perform a full rescan of the device first.\n"
            "This option is not saved as a preference; it only affects this Apply/OK action."
        )
    );
    refreshIndexBeforeEnablingLiveUpdatesCheckBox_->setVisible(false);

    liveUpdatesRowLayout->addWidget(liveUpdatesWarningIconLabel_, 0, 0);
    liveUpdatesRowLayout->addWidget(liveUpdatesEnabledCheckBox_, 0, 1);
    liveUpdatesRowLayout->addWidget(refreshIndexBeforeEnablingLiveUpdatesCheckBox_, 0, 2);
    liveUpdatesRowLayout->setColumnStretch(3, 1);

    optionsLayout->addWidget(liveUpdatesRow);

    auto* selectedDeviceActionsRow = new QWidget(optionsGroup);
    auto* selectedDeviceActionsLayout = new QHBoxLayout(selectedDeviceActionsRow);
    selectedDeviceActionsLayout->setContentsMargins(0, 3, 0, 0);

    refreshSelectedDeviceIndexButton_ = new QPushButton(
        QStringLiteral("Refresh Selected Device Index"),
        selectedDeviceActionsRow
    );
    setButtonIcon(
        refreshSelectedDeviceIndexButton_,
        QStringLiteral("view-refresh"),
        QStringLiteral("reload")
    );

    selectedDeviceActionsLayout->addWidget(refreshSelectedDeviceIndexButton_);
    selectedDeviceActionsLayout->addStretch();

    optionsLayout->addWidget(selectedDeviceActionsRow);

    layout->addWidget(optionsGroup);

    auto updateSelectedDeviceOptions = [this]() {
        if (!deviceTable_ ||
            !scanWhenUnmountedCheckBox_ ||
            !showOfflineResultsCheckBox_ ||
            !saveIndexToDiskCheckBox_ ||
            !refreshOnStartupCheckBox_ ||
            !liveUpdatesEnabledCheckBox_ ||
            !refreshIndexBeforeEnablingLiveUpdatesCheckBox_) {
            return;
        }

        const int row = deviceTable_->currentRow();
        const bool validRow = row >= 0 && row < deviceTable_->rowCount();
        auto* enabledItem = validRow ? deviceTable_->item(row, DeviceEnabledColumn) : nullptr;
        const QString deviceId = enabledItem ? enabledItem->data(DeviceIdRole).toString() : QString();

        const QSignalBlocker scanBlocker(scanWhenUnmountedCheckBox_);
        const QSignalBlocker offlineBlocker(showOfflineResultsCheckBox_);
        const QSignalBlocker saveBlocker(saveIndexToDiskCheckBox_);
        const QSignalBlocker refreshStartupBlocker(refreshOnStartupCheckBox_);
        const QSignalBlocker liveUpdatesBlocker(liveUpdatesEnabledCheckBox_);
        const QSignalBlocker refreshLiveIndexBlocker(refreshIndexBeforeEnablingLiveUpdatesCheckBox_);

        if (deviceId.isEmpty()) {
            selectedDeviceDetailsText_->setHtml(QStringLiteral("No device selected."));

            scanWhenUnmountedCheckBox_->setEnabled(false);
            scanWhenUnmountedCheckBox_->setChecked(false);
            showOfflineResultsCheckBox_->setEnabled(false);
            showOfflineResultsCheckBox_->setChecked(false);
            saveIndexToDiskCheckBox_->setEnabled(false);
            saveIndexToDiskCheckBox_->setChecked(false);
            refreshOnStartupCheckBox_->setEnabled(false);
            refreshOnStartupCheckBox_->setChecked(false);
            liveUpdatesEnabledCheckBox_->setEnabled(false);
            liveUpdatesEnabledCheckBox_->setChecked(false);
            refreshIndexBeforeEnablingLiveUpdatesCheckBox_->setEnabled(false);
            refreshIndexBeforeEnablingLiveUpdatesCheckBox_->setChecked(false);
            refreshIndexBeforeEnablingLiveUpdatesCheckBox_->setVisible(false);

            if (refreshSelectedDeviceIndexButton_) {
                refreshSelectedDeviceIndexButton_->setEnabled(false);
                refreshSelectedDeviceIndexButton_->setToolTip(QStringLiteral("No device selected."));
            }

            scheduleSelectedDeviceDetailsHeightUpdate();
            return;
        }

        const auto knownDeviceIt = knownDeviceById_.constFind(deviceId);

        if (knownDeviceIt != knownDeviceById_.constEnd()) {
            selectedDeviceDetailsText_->setHtml(
                BlockDeviceDisplayUtils::selectedDeviceDetailsHtml(knownDeviceIt.value())
            );
            scheduleSelectedDeviceDetailsHeightUpdate();
        }
        else {
            QString deviceName = deviceTable_->item(row, DeviceNameColumn)->text().toHtmlEscaped();

            selectedDeviceDetailsText_->setHtml(QStringLiteral(
                "Options for <b>%1</b><br>"
                "Device ID: %2"
            ).arg(
                deviceName,
                deviceId.toHtmlEscaped()
            ));
            scheduleSelectedDeviceDetailsHeightUpdate();
        }

        scanWhenUnmountedCheckBox_->setEnabled(true);
        showOfflineResultsCheckBox_->setEnabled(true);

        const bool deviceEnabled =
            enabledItem && enabledItem->checkState() == Qt::Checked;

        const bool deviceKnown =
            knownDeviceIt != knownDeviceById_.constEnd();

        if (refreshSelectedDeviceIndexButton_) {
            refreshSelectedDeviceIndexButton_->setEnabled(deviceKnown && deviceEnabled);
            refreshSelectedDeviceIndexButton_->setToolTip(
                deviceKnown && deviceEnabled
                    ? QStringLiteral("Refresh this device's index by rescanning it.")
                    : QStringLiteral("Enable this known device before refreshing its index.")
            );
        }

        const bool unmountedScanningSupported = unmountedScanningSupportedForDevice(deviceId);
        const bool liveUpdatesSupported = liveUpdatesSupportedForDevice(deviceId);
        const bool mountedAsFuseblk =
            knownDeviceIt != knownDeviceById_.constEnd() &&
            knownDeviceIt->mounted &&
            knownDeviceIt->mountedFsType.trimmed().toLower() == QStringLiteral("fuseblk");

        scanWhenUnmountedCheckBox_->setEnabled(unmountedScanningSupported);
        showOfflineResultsCheckBox_->setEnabled(true);
        saveIndexToDiskCheckBox_->setEnabled(true);
        refreshOnStartupCheckBox_->setEnabled(saveIndexToDiskForDevice(deviceId));
        liveUpdatesEnabledCheckBox_->setEnabled(liveUpdatesSupported);

        scanWhenUnmountedCheckBox_->setChecked(
            unmountedScanningSupported && scanWhenUnmountedForDevice(deviceId)
        );
        showOfflineResultsCheckBox_->setChecked(showOfflineResultsForDevice(deviceId));
        saveIndexToDiskCheckBox_->setChecked(saveIndexToDiskForDevice(deviceId));
        refreshOnStartupCheckBox_->setChecked(refreshOnStartupForDevice(deviceId));
        liveUpdatesEnabledCheckBox_->setChecked(
            liveUpdatesSupported && liveUpdatesEnabledForDevice(deviceId)
        );

        const bool showRefreshLiveIndexNow =
            shouldShowRefreshIndexBeforeEnablingLiveUpdatesForDevice(deviceId);

        refreshIndexBeforeEnablingLiveUpdatesCheckBox_->setVisible(showRefreshLiveIndexNow);
        refreshIndexBeforeEnablingLiveUpdatesCheckBox_->setEnabled(showRefreshLiveIndexNow);
        refreshIndexBeforeEnablingLiveUpdatesCheckBox_->setChecked(
            showRefreshLiveIndexNow &&
            refreshIndexBeforeEnablingLiveUpdatesForDevice(deviceId)
        );

        if (unmountedScanningSupported) {
            scanWhenUnmountedCheckBox_->setText(
                QStringLiteral("Scan this device even when it is not mounted")
            );
            scanWhenUnmountedCheckBox_->setToolTip(
                QStringLiteral(
                    "Kerything can scan this filesystem while unmounted because it has a low-level\n"
                    "raw scanner for this filesystem type."
                )
            );
        } else {
            scanWhenUnmountedCheckBox_->setText(
                QStringLiteral("Scan this device even when it is not mounted (EXT4/NTFS only)")
            );

            if (isBtrfsDevice(deviceId)) {
                scanWhenUnmountedCheckBox_->setToolTip(
                    QStringLiteral(
                        "Btrfs is indexed with a dedicated mounted Btrfs scanner so Kerything can handle\n"
                        "subvolumes correctly. It still requires the filesystem to be mounted.\n\n"
                        "Low-level offline scanning is currently available only for EXT4 and NTFS."
                    )
                );
            } else {
                scanWhenUnmountedCheckBox_->setToolTip(
                    QStringLiteral(
                        "This filesystem is indexed with the generic mounted-device scanner,\n"
                        "which uses Linux filesystem APIs and requires the device to be mounted.\n\n"
                        "Low-level offline scanning is currently available only for EXT4 and NTFS."
                    )
                );
            }
        }

        liveUpdatesEnabledCheckBox_->setText(
            QStringLiteral("Watch this device for live updates when mounted")
        );

        if (mountedAsFuseblk) {
            const QString fuseblkLiveUpdatesToolTip = QStringLiteral(
                "You can keep this preference enabled, but this device is currently mounted as fuseblk,\n"
                "which usually means it is using a FUSE driver such as ntfs-3g.\n\n"
                "Live updates are not expected to work for this mount. For NTFS, use a kernel driver\n"
                "such as ntfs3 or the newer kernel ntfs driver."
            );

            liveUpdatesEnabledCheckBox_->setToolTip(fuseblkLiveUpdatesToolTip);

            if (liveUpdatesWarningIconLabel_) {
                liveUpdatesWarningIconLabel_->setToolTip(fuseblkLiveUpdatesToolTip);
                liveUpdatesWarningIconLabel_->setVisible(true);
            }
        }
        else if (liveUpdatesSupported) {
            if (knownDeviceIt != knownDeviceById_.constEnd() &&
                BlockDeviceDisplayUtils::isBtrfsDevice(knownDeviceIt.value())) {
                liveUpdatesEnabledCheckBox_->setToolTip(
                    QStringLiteral(
                        "<qt>"
                        "<p>"
                        "Kerything will try to keep this filesystem up to date using fanotify whenever it is mounted."
                        "</p>"
                        "<p>"
                        "For Btrfs, Kerything may create a private, read-only helper mount so it can watch "
                        "the filesystem root reliably, even on systems where your normal mounts are subvolumes "
                        "such as <tt>/@</tt> or <tt>/@home</tt>."
                        "</p>"
                        "<p>"
                        "This helper mount will be located under <tt>/run/kerythingd/btrfs-live</tt> and is "
                        "used only by the Kerything daemon for change monitoring. It is mounted read-only "
                        "with restricted options and is not intended for browsing."
                        "</p>"
                        "<p>Discovered mounted Btrfs subvolumes:</p>"
                        "%1"
                        "</qt>"
                    ).arg(BlockDeviceDisplayUtils::btrfsMountedSubvolumesTableHtml(knownDeviceIt.value()))
                );
            }
            else {
                liveUpdatesEnabledCheckBox_->setToolTip(
                    QStringLiteral(
                        "Kerything will try to keep this filesystem up to date using fanotify whenever it is mounted.\n"
                        "If the mounted filesystem or kernel driver does not support the required file-handle features,\n"
                        "Kerything will report that live updates are unavailable or that a rescan is needed."
                    )
                );
            }

            if (liveUpdatesWarningIconLabel_) {
                liveUpdatesWarningIconLabel_->setToolTip(QString());
                liveUpdatesWarningIconLabel_->setVisible(false);
            }
        } else {
            liveUpdatesEnabledCheckBox_->setToolTip(
                QStringLiteral("Live updates require a known filesystem type.")
            );

            if (liveUpdatesWarningIconLabel_) {
                liveUpdatesWarningIconLabel_->setToolTip(QString());
                liveUpdatesWarningIconLabel_->setVisible(false);
            }
        }
    };

    connect(deviceTable_, &QTableWidget::currentCellChanged, this, updateSelectedDeviceOptions);

    connect(deviceTable_, &QTableWidget::itemChanged, this, [this]() {
        updateApplyButtonEnabled();
    });

    connect(scanWhenUnmountedCheckBox_, &QCheckBox::toggled, this, [this](bool checked) {
        const int row = deviceTable_ ? deviceTable_->currentRow() : -1;
        auto* item = row >= 0 ? deviceTable_->item(row, DeviceEnabledColumn) : nullptr;
        if (item) {
            item->setData(ScanWhenUnmountedRole, checked);
        }

        updateApplyButtonEnabled();
    });

    connect(showOfflineResultsCheckBox_, &QCheckBox::toggled, this, [this](bool checked) {
        const int row = deviceTable_ ? deviceTable_->currentRow() : -1;
        auto* item = row >= 0 ? deviceTable_->item(row, DeviceEnabledColumn) : nullptr;
        if (item) {
            item->setData(ShowOfflineResultsRole, checked);
        }

        updateApplyButtonEnabled();
    });

    connect(saveIndexToDiskCheckBox_, &QCheckBox::toggled, this, [this](bool checked) {
        const int row = deviceTable_ ? deviceTable_->currentRow() : -1;
        auto* item = row >= 0 ? deviceTable_->item(row, DeviceEnabledColumn) : nullptr;
        if (item) {
            item->setData(SaveIndexToDiskRole, checked);

            if (!checked) {
                item->setData(RefreshOnStartupRole, true);
            }
        }

        if (refreshOnStartupCheckBox_) {
            refreshOnStartupCheckBox_->setEnabled(checked);
            if (!checked) {
                const QSignalBlocker blocker(refreshOnStartupCheckBox_);
                refreshOnStartupCheckBox_->setChecked(true);
            }
        }

        updateApplyButtonEnabled();
    });

    connect(refreshOnStartupCheckBox_, &QCheckBox::toggled, this, [this](bool checked) {
        const int row = deviceTable_ ? deviceTable_->currentRow() : -1;
        auto* item = row >= 0 ? deviceTable_->item(row, DeviceEnabledColumn) : nullptr;
        if (item) {
            item->setData(RefreshOnStartupRole, checked);
        }

        updateApplyButtonEnabled();
    });

    connect(liveUpdatesEnabledCheckBox_, &QCheckBox::toggled, this, [this](bool checked) {
        const int row = deviceTable_ ? deviceTable_->currentRow() : -1;
        auto* item = row >= 0 ? deviceTable_->item(row, DeviceEnabledColumn) : nullptr;
        if (item) {
            item->setData(LiveUpdatesEnabledRole, checked);

            const QString deviceId = item->data(DeviceIdRole).toString();
            const bool showRefreshLiveIndexNow =
                shouldShowRefreshIndexBeforeEnablingLiveUpdatesForDevice(deviceId);

            if (refreshIndexBeforeEnablingLiveUpdatesCheckBox_) {
                const QSignalBlocker blocker(refreshIndexBeforeEnablingLiveUpdatesCheckBox_);
                refreshIndexBeforeEnablingLiveUpdatesCheckBox_->setVisible(showRefreshLiveIndexNow);
                refreshIndexBeforeEnablingLiveUpdatesCheckBox_->setEnabled(showRefreshLiveIndexNow);
                refreshIndexBeforeEnablingLiveUpdatesCheckBox_->setChecked(
                    showRefreshLiveIndexNow &&
                    refreshIndexBeforeEnablingLiveUpdatesForDevice(deviceId)
                );
            }
        }

        updateApplyButtonEnabled();
    });

    connect(refreshIndexBeforeEnablingLiveUpdatesCheckBox_, &QCheckBox::toggled, this, [this](bool checked) {
        const int row = deviceTable_ ? deviceTable_->currentRow() : -1;
        auto* item = row >= 0 ? deviceTable_->item(row, DeviceEnabledColumn) : nullptr;
        if (item) {
            item->setData(RefreshIndexBeforeEnablingLiveUpdatesRole, checked);
        }
    });

    connect(refreshSelectedDeviceIndexButton_, &QPushButton::clicked, this, [this]() {
        const int row = deviceTable_ ? deviceTable_->currentRow() : -1;
        auto* item = row >= 0 ? deviceTable_->item(row, DeviceEnabledColumn) : nullptr;

        if (!item || item->checkState() != Qt::Checked) {
            return;
        }

        const QString deviceId = item->data(DeviceIdRole).toString();
        if (!deviceId.isEmpty()) {
            Q_EMIT refreshIndexRequested(deviceId);
        }
    });

    if (deviceTable_->rowCount() > 0) {
        deviceTable_->setCurrentCell(0, DeviceNameColumn);
    }

    updateSelectedDeviceOptions();
    scheduleSelectedDeviceDetailsHeightUpdate();

    return page;
}

QWidget* PreferencesDialog::createIndexesPage()
{
    auto* page = new QWidget(this);
    auto* layout = new QVBoxLayout(page);

    auto* title = new QLabel(
        QStringLiteral(
            "<h2>Indexes</h2>"
            "<p>View the in-memory search indexes currently held by Kerything. "
            "Select an index to see storage, device, mount, and saved-index details below. "
            "You can refresh a single available index, or forget an index so its files no longer appear in search results.</p>"
        ),
        page
    );
    title->setWordWrap(true);
    layout->addWidget(title);

    indexTable_ = new QTableWidget(page);
    indexTable_->setColumnCount(IndexColumnCount);
    indexTable_->setHorizontalHeaderLabels({
        QStringLiteral("Name"),
        QStringLiteral("Status"),
        QStringLiteral("Records"),
        QStringLiteral("Filesystem"),
        QStringLiteral("Last full scan"),
        QStringLiteral("Last updated"),
    });

    indexTable_->setSelectionBehavior(QAbstractItemView::SelectRows);
    indexTable_->setSelectionMode(QAbstractItemView::SingleSelection);
    indexTable_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    indexTable_->setAlternatingRowColors(true);
    indexTable_->setShowGrid(false);
    indexTable_->setWordWrap(false);
    indexTable_->verticalHeader()->setVisible(false);
    indexTable_->horizontalHeader()->setSectionResizeMode(IndexNameColumn, QHeaderView::Stretch);
    indexTable_->horizontalHeader()->setSectionResizeMode(IndexStatusColumn, QHeaderView::ResizeToContents);
    indexTable_->horizontalHeader()->setSectionResizeMode(IndexRecordsColumn, QHeaderView::ResizeToContents);
    indexTable_->horizontalHeader()->setSectionResizeMode(IndexFilesystemColumn, QHeaderView::ResizeToContents);
    indexTable_->horizontalHeader()->setSectionResizeMode(IndexLastIndexedColumn, QHeaderView::ResizeToContents);
    indexTable_->horizontalHeader()->setSectionResizeMode(IndexLastUpdatedColumn, QHeaderView::ResizeToContents);
    installHoverRowHighlight(indexTable_);
    indexTable_->installEventFilter(this);
    indexTable_->viewport()->installEventFilter(this);
    if (indexTable_->verticalScrollBar()) {
        indexTable_->verticalScrollBar()->installEventFilter(this);
    }

    populateIndexTable();

    auto* splitter = new QSplitter(Qt::Vertical, page);
    splitter->setChildrenCollapsible(false);
    splitter->addWidget(indexTable_);

    auto* detailsGroup = new QGroupBox(QStringLiteral("Selected index details"), splitter);
    auto* detailsLayout = new QVBoxLayout(detailsGroup);
    detailsLayout->setSpacing(6);

    selectedIndexDetailsText_ = new QTextBrowser(detailsGroup);
    selectedIndexDetailsText_->setReadOnly(true);
    selectedIndexDetailsText_->setOpenLinks(false);
    selectedIndexDetailsText_->setFrameShape(QFrame::NoFrame);
    selectedIndexDetailsText_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    selectedIndexDetailsText_->setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    selectedIndexDetailsText_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    selectedIndexDetailsText_->setMinimumHeight(200);
    selectedIndexDetailsText_->setFocusPolicy(Qt::NoFocus);
    selectedIndexDetailsText_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    selectedIndexDetailsText_->setAutoFillBackground(false);
    selectedIndexDetailsText_->viewport()->setAutoFillBackground(false);
    selectedIndexDetailsText_->setStyleSheet(QStringLiteral(
        "QTextBrowser {"
        "  background: transparent;"
        "  border: none;"
        "}"
        "QTextBrowser viewport {"
        "  background: transparent;"
        "}"
    ));
    selectedIndexDetailsText_->document()->setDocumentMargin(0);
    selectedIndexDetailsText_->viewport()->installEventFilter(this);
    if (selectedIndexDetailsText_->verticalScrollBar()) {
        selectedIndexDetailsText_->verticalScrollBar()->installEventFilter(this);
    }

    detailsLayout->addWidget(selectedIndexDetailsText_);

    auto* buttonLayout = new QHBoxLayout();

    refreshIndexButton_ = new QPushButton(QStringLiteral("Refresh Index"), detailsGroup);
    refreshStaleIndexesButton_ = new QPushButton(QStringLiteral("Refresh Stale Indexes"), detailsGroup);
    forgetIndexButton_ = new QPushButton(QStringLiteral("Forget Index"), detailsGroup);
    deleteSavedIndexButton_ = new QPushButton(QStringLiteral("Delete Saved Index"), detailsGroup);

    setButtonIcon(refreshIndexButton_, QStringLiteral("view-refresh"), QStringLiteral("reload"));
    setButtonIcon(refreshStaleIndexesButton_, QStringLiteral("view-refresh"), QStringLiteral("reload"));
    setButtonIcon(forgetIndexButton_, QStringLiteral("edit-delete"), QStringLiteral("list-remove"));
    setButtonIcon(deleteSavedIndexButton_, QStringLiteral("edit-delete"), QStringLiteral("list-remove"));

    refreshIndexButton_->setEnabled(false);
    refreshStaleIndexesButton_->setEnabled(false);
    forgetIndexButton_->setEnabled(false);
    deleteSavedIndexButton_->setEnabled(false);

    buttonLayout->addWidget(refreshIndexButton_);
    buttonLayout->addWidget(refreshStaleIndexesButton_);
    buttonLayout->addWidget(forgetIndexButton_);
    buttonLayout->addWidget(deleteSavedIndexButton_);
    buttonLayout->addStretch();

    detailsLayout->addLayout(buttonLayout);

    splitter->addWidget(detailsGroup);
    splitter->setStretchFactor(0, 3);
    splitter->setStretchFactor(1, 2);
    splitter->setSizes({360, 260});

    layout->addWidget(splitter, 1);

    auto updateIndexButtonStates = [this]() {
        const int row = indexTable_ ? indexTable_->currentRow() : -1;
        const bool hasSelection = row >= 0 && row < indexTable_->rowCount();

        QString deviceId;
        bool savedIndexAvailable = false;

        if (hasSelection) {
            if (const auto* item = indexTable_->item(row, IndexNameColumn)) {
                deviceId = item->data(IndexDeviceIdRole).toString();
                savedIndexAvailable = item->data(IndexSavedAvailableRole).toBool();
            }
        }

        const bool knownDeviceAvailable =
                !deviceId.isEmpty() &&
                knownDeviceById_.contains(deviceId);

        bool hasRefreshableStaleIndex = false;
        if (indexTable_) {
            for (int staleRow = 0; staleRow < indexTable_->rowCount(); ++staleRow) {
                const auto* staleNameItem = indexTable_->item(staleRow, IndexNameColumn);
                if (!staleNameItem ||
                    !staleNameItem->data(IndexStaleRole).toBool()) {
                    continue;
                }

                const QString staleDeviceId =
                    staleNameItem->data(IndexDeviceIdRole).toString();

                if (!staleDeviceId.isEmpty() &&
                    knownDeviceById_.contains(staleDeviceId)) {
                    hasRefreshableStaleIndex = true;
                    break;
                }
            }
        }

        if (refreshIndexButton_) {
            refreshIndexButton_->setEnabled(knownDeviceAvailable);
            refreshIndexButton_->setToolTip(
                knownDeviceAvailable
                    ? QStringLiteral("Refresh this index by rescanning its device.")
                    : QStringLiteral("This index cannot be refreshed because its device is no longer available.")
            );
        }

        if (refreshStaleIndexesButton_) {
            refreshStaleIndexesButton_->setEnabled(hasRefreshableStaleIndex);
            refreshStaleIndexesButton_->setToolTip(
                hasRefreshableStaleIndex
                    ? QStringLiteral("Refresh all stale indexes by rescanning their devices.")
                    : QStringLiteral("No stale indexes can currently be refreshed.")
            );
        }

        if (forgetIndexButton_) {
            forgetIndexButton_->setEnabled(hasSelection && !deviceId.isEmpty());
            forgetIndexButton_->setToolTip(
                QStringLiteral("Forget this in-memory index and remove its files from search results.")
            );
        }

        if (deleteSavedIndexButton_) {
            deleteSavedIndexButton_->setEnabled(hasSelection && !deviceId.isEmpty() && savedIndexAvailable);
            deleteSavedIndexButton_->setToolTip(
                savedIndexAvailable
                    ? QStringLiteral(
                        "Delete this device's saved index from disk.\n"
                        "This does not forget the current in-memory index."
                    )
                    : QStringLiteral("No saved index is available for this device.")
            );
        }
    };

    connect(indexTable_, &QTableWidget::currentCellChanged, this, [this, updateIndexButtonStates]() {
        scheduleSelectedIndexDetailsUpdate();
        updateIndexButtonStates();
    });

    connect(refreshIndexButton_, &QPushButton::clicked, this, [this]() {
        if (!indexTable_) {
            return;
        }

        const int row = indexTable_->currentRow();
        const auto* item = row >= 0 ? indexTable_->item(row, IndexNameColumn) : nullptr;
        const QString deviceId = item ? item->data(IndexDeviceIdRole).toString() : QString();

        if (!deviceId.isEmpty()) {
            Q_EMIT refreshIndexRequested(deviceId);
        }
    });

    connect(refreshStaleIndexesButton_, &QPushButton::clicked, this, [this]() {
        Q_EMIT refreshStaleIndexesRequested();
    });

    connect(forgetIndexButton_, &QPushButton::clicked, this, [this]() {
        if (!indexTable_) {
            return;
        }

        const int row = indexTable_->currentRow();
        const auto* item = row >= 0 ? indexTable_->item(row, IndexNameColumn) : nullptr;
        const QString deviceId = item ? item->data(IndexDeviceIdRole).toString() : QString();
        const QString name = item ? item->text() : QStringLiteral("this index");

        if (deviceId.isEmpty()) {
            return;
        }

        const bool knownDevice = knownDeviceById_.contains(deviceId);

        const QString rescanText = knownDevice
            ? QStringLiteral(
                "You can rescan this device later from the Devices page, or by pressing F5."
            )
            : QStringLiteral(
                "This device is not currently available. If you reconnect or mount it again, "
                "Kerything can index it again once the device is discovered."
            );

        QMessageBox confirmBox(this);
        confirmBox.setIcon(QMessageBox::Question);
        confirmBox.setWindowTitle(QStringLiteral("Forget Index?"));
        confirmBox.setText(
            QStringLiteral(
                "Forget the index for %1?\n\n"
                "Its files will be removed from search results. "
                "This does not delete files from disk and does not change device preferences.\n\n"
                "%2"
            ).arg(name, rescanText)
        );
        confirmBox.setStandardButtons(QMessageBox::Discard | QMessageBox::Cancel);
        confirmBox.setDefaultButton(QMessageBox::Cancel);
        confirmBox.button(QMessageBox::Discard)->setText(QStringLiteral("Forget"));

        if (confirmBox.exec() != QMessageBox::Discard) {
            return;
        }

        Q_EMIT forgetIndexRequested(deviceId);
    });

    connect(deleteSavedIndexButton_, &QPushButton::clicked, this, [this]() {
        if (!indexTable_) {
            return;
        }

        const int row = indexTable_->currentRow();
        const auto* item = row >= 0 ? indexTable_->item(row, IndexNameColumn) : nullptr;
        const QString deviceId = item ? item->data(IndexDeviceIdRole).toString() : QString();
        const QString name = item ? item->text() : QStringLiteral("this device");

        if (deviceId.isEmpty()) {
            return;
        }

        QMessageBox confirmBox(this);
        confirmBox.setIcon(QMessageBox::Warning);
        confirmBox.setWindowTitle(QStringLiteral("Delete Saved Index?"));
        confirmBox.setText(
            QStringLiteral(
                "Delete the saved index for %1 from disk?\n\n"
                "This does not delete files from the device and does not forget the current in-memory index."
            ).arg(name)
        );
        confirmBox.setStandardButtons(QMessageBox::Discard | QMessageBox::Cancel);
        confirmBox.setDefaultButton(QMessageBox::Cancel);
        confirmBox.button(QMessageBox::Discard)->setText(QStringLiteral("Delete Saved Index"));

        if (confirmBox.exec() != QMessageBox::Discard) {
            return;
        }

        Q_EMIT deleteSavedIndexRequested(deviceId);
    });

    if (indexTable_->rowCount() > 0) {
        indexTable_->setCurrentCell(0, IndexNameColumn);
    }

    QTimer::singleShot(0, this, [this, updateIndexButtonStates]() {
        scheduleSelectedIndexDetailsUpdate();
        updateIndexButtonStates();
    });

    return page;
}

QWidget* PreferencesDialog::createFiltersPage()
{
    auto* page = new QWidget(this);
    auto* layout = new QVBoxLayout(page);

    auto* title = new QLabel(
        QStringLiteral(
            "<h2>Filters</h2>"
            "<p>Create and manage the filter presets shown in the Filter menu. "
            "Filters are saved search shortcuts that are added to your current search text. "
            "Optional macros let you type a keyword followed by a colon, such as <tt>audio:</tt>, "
            "directly in the search box to apply that filter to the search query. "
            "To edit a filter, double-click a name, macro, or query cell, or select a cell and press F2.</p>"
        ),
        page
    );
    title->setWordWrap(true);
    layout->addWidget(title);

    filterTable_ = new QTableWidget(page);
    filterTable_->setColumnCount(FilterColumnCount);
    filterTable_->setHorizontalHeaderLabels({
        QStringLiteral("Name"),
        QStringLiteral("Macro"),
        QStringLiteral("Query"),
    });

    filterTable_->setSelectionBehavior(QAbstractItemView::SelectRows);
    filterTable_->setSelectionMode(QAbstractItemView::ExtendedSelection);
    filterTable_->setEditTriggers(
        QAbstractItemView::DoubleClicked |
        QAbstractItemView::EditKeyPressed |
        QAbstractItemView::SelectedClicked
    );
    filterTable_->setAlternatingRowColors(true);
    filterTable_->setShowGrid(false);
    filterTable_->setWordWrap(false);
    filterTable_->verticalHeader()->setVisible(false);
    filterTable_->horizontalHeader()->setSectionResizeMode(FilterNameColumn, QHeaderView::ResizeToContents);
    filterTable_->horizontalHeader()->setSectionResizeMode(FilterMacroColumn, QHeaderView::ResizeToContents);
    filterTable_->horizontalHeader()->setSectionResizeMode(FilterQueryColumn, QHeaderView::Stretch);
    installHoverRowHighlight(filterTable_);
    filterTable_->installEventFilter(this);

    populateFilterTable();

    layout->addWidget(filterTable_, 1);

    auto* buttonLayout = new QHBoxLayout();

    addFilterButton_ = new QPushButton(QStringLiteral("Add"), page);
    duplicateFilterButton_ = new QPushButton(QStringLiteral("Duplicate"), page);
    removeFilterButton_ = new QPushButton(QStringLiteral("Remove"), page);
    moveFilterUpButton_ = new QPushButton(QStringLiteral("Move Up"), page);
    moveFilterDownButton_ = new QPushButton(QStringLiteral("Move Down"), page);
    restoreDefaultFiltersButton_ = new QPushButton(QStringLiteral("Restore Defaults"), page);
    filterMoreButton_ = new QToolButton(page);
    filterMoreButton_->setText(QStringLiteral("More"));
    filterMoreButton_->setPopupMode(QToolButton::InstantPopup);

    auto* filterMoreMenu = new QMenu(filterMoreButton_);
    QAction* importFiltersAction = filterMoreMenu->addAction(
        themedIcon(QStringLiteral("document-import"), QStringLiteral("document-open")),
        QStringLiteral("Import Filters…")
    );
    QAction* exportFiltersAction = filterMoreMenu->addAction(
        themedIcon(QStringLiteral("document-export"), QStringLiteral("document-save-as")),
        QStringLiteral("Export Filters…")
    );
    filterMoreButton_->setMenu(filterMoreMenu);

    setButtonIcon(addFilterButton_, QStringLiteral("list-add"), QStringLiteral("document-new"));
    setButtonIcon(duplicateFilterButton_, QStringLiteral("edit-copy"), QStringLiteral("document-duplicate"));
    setButtonIcon(removeFilterButton_, QStringLiteral("list-remove"), QStringLiteral("edit-delete"));
    setButtonIcon(moveFilterUpButton_, QStringLiteral("go-up"), QStringLiteral("arrow-up"));
    setButtonIcon(moveFilterDownButton_, QStringLiteral("go-down"), QStringLiteral("arrow-down"));
    setButtonIcon(restoreDefaultFiltersButton_, QStringLiteral("document-revert"), QStringLiteral("edit-undo"));

    duplicateFilterButton_->setEnabled(false);
    removeFilterButton_->setEnabled(false);
    moveFilterUpButton_->setEnabled(false);
    moveFilterDownButton_->setEnabled(false);

    buttonLayout->addWidget(addFilterButton_);
    buttonLayout->addWidget(duplicateFilterButton_);
    buttonLayout->addWidget(removeFilterButton_);
    buttonLayout->addWidget(moveFilterUpButton_);
    buttonLayout->addWidget(moveFilterDownButton_);
    buttonLayout->addWidget(filterMoreButton_);
    buttonLayout->addStretch();
    buttonLayout->addWidget(restoreDefaultFiltersButton_);

    layout->addLayout(buttonLayout);

    connect(filterTable_, &QTableWidget::itemChanged, this, [this](QTableWidgetItem* item) {
        const bool hadValidationState = hasFilterValidationState();

        if (item) {
            clearFilterValidationState();

            const QSignalBlocker blocker(filterTable_);

            if (item->column() == FilterMacroColumn) {
                const QString macro = SearchFilterUtils::normalizedSearchFilterMacro(item->text());
                item->setToolTip(
                    macro.isEmpty()
                        ? QStringLiteral("Optional macro. Example: audio lets you type audio: in the search box.")
                        : QStringLiteral("%1:").arg(macro)
                );
            } else if (item->column() == FilterQueryColumn) {
                item->setToolTip(item->text().trimmed());
            }
        }

        if (hadValidationState) {
            validateFilters(nullptr, false);
        }

        updateApplyButtonEnabled();
    });

    connect(filterTable_->selectionModel(), &QItemSelectionModel::selectionChanged, this, [this]() {
        updateFilterButtonStates();
    });

    connect(importFiltersAction, &QAction::triggered, this, &PreferencesDialog::importFilters);
    connect(exportFiltersAction, &QAction::triggered, this, &PreferencesDialog::exportFilters);

    connect(addFilterButton_, &QPushButton::clicked, this, [this]() {
        const int row = filterTable_->rowCount();
        filterTable_->insertRow(row);

        auto* nameItem = new QTableWidgetItem(SearchFilterUtils::uniqueSearchFilterName(
            QStringLiteral("New Filter"),
            filtersFromTable()
        ));
        nameItem->setData(FilterIdRole, SearchFilterUtils::newCustomSearchFilterId());

        auto* macroItem = new QTableWidgetItem();
        macroItem->setToolTip(QStringLiteral("Optional macro, such as audio. Type audio: in search to use this filter."));

        auto* queryItem = new QTableWidgetItem(QStringLiteral("ext:"));

        filterTable_->setItem(row, FilterNameColumn, nameItem);
        filterTable_->setItem(row, FilterMacroColumn, macroItem);
        filterTable_->setItem(row, FilterQueryColumn, queryItem);
        filterTable_->setCurrentCell(row, FilterNameColumn);
        filterTable_->editItem(nameItem);

        updateFilterButtonStates();
        updateApplyButtonEnabled();
    });

    connect(duplicateFilterButton_, &QPushButton::clicked, this, [this]() {
        const QModelIndexList selectedRows = filterTable_->selectionModel()->selectedRows();
        if (selectedRows.isEmpty()) {
            return;
        }

        const int sourceRow = selectedRows.first().row();
        const auto* sourceNameItem = filterTable_->item(sourceRow, FilterNameColumn);
        const auto* sourceMacroItem = filterTable_->item(sourceRow, FilterMacroColumn);
        const auto* sourceQueryItem = filterTable_->item(sourceRow, FilterQueryColumn);

        if (!sourceNameItem || !sourceQueryItem) {
            return;
        }

        const int row = filterTable_->rowCount();
        filterTable_->insertRow(row);

        auto* nameItem = new QTableWidgetItem(SearchFilterUtils::uniqueSearchFilterName(
            sourceNameItem->text() + QStringLiteral(" Copy"),
            filtersFromTable()
        ));
        nameItem->setData(FilterIdRole, SearchFilterUtils::newCustomSearchFilterId());

        auto* macroItem = new QTableWidgetItem();
        macroItem->setToolTip(QStringLiteral("Optional macro, such as audio. Type audio: in search to use this filter."));

        auto* queryItem = new QTableWidgetItem(sourceQueryItem->text());

        filterTable_->setItem(row, FilterNameColumn, nameItem);
        filterTable_->setItem(row, FilterMacroColumn, macroItem);
        filterTable_->setItem(row, FilterQueryColumn, queryItem);
        filterTable_->setCurrentCell(row, FilterNameColumn);
        filterTable_->editItem(nameItem);

        updateFilterButtonStates();
        updateApplyButtonEnabled();
    });

    connect(removeFilterButton_, &QPushButton::clicked, this, [this]() {
        QModelIndexList selectedRows = filterTable_->selectionModel()->selectedRows();
        if (selectedRows.isEmpty()) {
            return;
        }

        std::ranges::sort(selectedRows, [](const QModelIndex& lhs, const QModelIndex& rhs) {
            return lhs.row() > rhs.row();
        });

        const QString message = selectedRows.size() == 1
            ? QStringLiteral("Remove the selected filter?")
            : QStringLiteral("Remove %1 selected filters?").arg(selectedRows.size());

        const QString title = selectedRows.size() == 1
            ? QStringLiteral("Remove Filter?")
            : QStringLiteral("Remove Filters?");

        QMessageBox confirmBox(this);
        confirmBox.setIcon(QMessageBox::Question);
        confirmBox.setWindowTitle(title);
        confirmBox.setText(message);
        confirmBox.setStandardButtons(QMessageBox::Discard | QMessageBox::Cancel);
        confirmBox.setDefaultButton(QMessageBox::Cancel);
        confirmBox.button(QMessageBox::Discard)->setText(QStringLiteral("Remove"));

        if (confirmBox.exec() != QMessageBox::Discard) {
            return;
        }

        for (const QModelIndex& index : selectedRows) {
            filterTable_->removeRow(index.row());
        }

        updateFilterButtonStates();
        updateApplyButtonEnabled();
    });

    connect(moveFilterUpButton_, &QPushButton::clicked, this, [this]() {
        moveSelectedFilters(-1);
    });

    connect(moveFilterDownButton_, &QPushButton::clicked, this, [this]() {
        moveSelectedFilters(1);
    });

    connect(restoreDefaultFiltersButton_, &QPushButton::clicked, this, [this]() {
        QMessageBox messageBox(this);
        messageBox.setIcon(QMessageBox::Question);
        messageBox.setWindowTitle(QStringLiteral("Restore Default Filters?"));
        messageBox.setText(QStringLiteral(
            "This will restore the default filters and keep any custom filters you created.\n\n"
            "Existing default filters will be reset to their original names and queries.\n\n"
            "The change will not be saved until you click Apply or OK."
        ));

        QPushButton* restoreButton = messageBox.addButton(
            QStringLiteral("Restore Defaults"),
            QMessageBox::AcceptRole
        );
        messageBox.addButton(QMessageBox::Cancel);
        messageBox.setDefaultButton(QMessageBox::Cancel);
        messageBox.setEscapeButton(QMessageBox::Cancel);

        messageBox.exec();

        if (messageBox.clickedButton() != restoreButton) {
            return;
        }

        std::vector<SearchFilterPreference> filters = filtersFromTable();
        const std::vector<SearchFilterPreference> defaults = Preferences::defaultSearchFilters();

        for (const SearchFilterPreference& defaultFilter : defaults) {
            auto existing = std::ranges::find_if(
                filters,
                [&](const SearchFilterPreference& filter) {
                    return filter.id == defaultFilter.id;
                }
            );

            if (existing == filters.end()) {
                filters.push_back(defaultFilter);
            } else {
                *existing = defaultFilter;
            }
        }

        populateFilterTable(filters);
        updateApplyButtonEnabled();
        updateFilterButtonStates();
    });

    updateFilterButtonStates();

    return page;
}

QWidget* PreferencesDialog::createSearchBehaviorPage()
{
    const auto preference = preferences_.searchInteraction();

    auto* page = new QWidget(this);
    auto* pageLayout = new QVBoxLayout(page);

    auto* heading = new QLabel(QStringLiteral(
        "<h2>Search Behavior</h2>"
        "<p>Configure when searches run and what happens with an empty query.</p>"
    ), page);
    heading->setWordWrap(true);
    pageLayout->addWidget(heading);

    auto* scrollArea = new QScrollArea(page);
    scrollArea->setWidgetResizable(true);
    scrollArea->setFrameShape(QFrame::NoFrame);

    auto* content = new QWidget(scrollArea);
    auto* layout = new QVBoxLayout(content);
    layout->setContentsMargins(0, 0, 0, 0);

    auto* typingGroup = new QGroupBox(
        QStringLiteral("Search as you type"), content);
    auto* typingLayout = new QVBoxLayout(typingGroup);

    debounceEnabledCheckBox_ = new QCheckBox(
        QStringLiteral("Delay searches while typing"), typingGroup);
    debounceEnabledCheckBox_->setChecked(preference.debounceEnabled);
    typingLayout->addWidget(debounceEnabledCheckBox_);

    auto* delayRow = new QWidget(typingGroup);
    auto* delayLayout = new QHBoxLayout(delayRow);
    delayLayout->setContentsMargins(0, 0, 0, 0);

    auto* delayLabel = new QLabel(QStringLiteral("Typing delay:"), delayRow);
    debounceDelaySpinBox_ = new QSpinBox(delayRow);
    debounceDelaySpinBox_->setRange(1, 2000);
    debounceDelaySpinBox_->setSuffix(QStringLiteral(" ms"));
    debounceDelaySpinBox_->setValue(preference.debounceDelayMs);
    delayLabel->setBuddy(debounceDelaySpinBox_);

    delayLayout->addWidget(delayLabel);
    delayLayout->addWidget(debounceDelaySpinBox_);
    delayLayout->addStretch();
    typingLayout->addWidget(delayRow);

    debounceShortQueriesOnlyCheckBox_ = new QCheckBox(
        QStringLiteral("Apply the delay only to short queries"), typingGroup);
    debounceShortQueriesOnlyCheckBox_->setChecked(
        preference.debounceShortQueriesOnly);
    typingLayout->addWidget(debounceShortQueriesOnlyCheckBox_);

    auto* thresholdRow = new QWidget(typingGroup);
    auto* thresholdLayout = new QHBoxLayout(thresholdRow);
    thresholdLayout->setContentsMargins(0, 0, 0, 0);

    auto* thresholdLabel = new QLabel(
        QStringLiteral("Search immediately with at least:"), thresholdRow);
    immediateSearchMinCharactersSpinBox_ = new QSpinBox(thresholdRow);
    immediateSearchMinCharactersSpinBox_->setRange(2, 100);
    immediateSearchMinCharactersSpinBox_->setSuffix(QStringLiteral(" characters"));
    immediateSearchMinCharactersSpinBox_->setValue(
        preference.immediateSearchMinCharacters);
    thresholdLabel->setBuddy(immediateSearchMinCharactersSpinBox_);

    thresholdLayout->addWidget(thresholdLabel);
    thresholdLayout->addWidget(immediateSearchMinCharactersSpinBox_);
    thresholdLayout->addStretch();
    typingLayout->addWidget(thresholdRow);

    auto* typingDescription = new QLabel(QStringLiteral(
        "The delay restarts whenever the search text changes. This can avoid "
        "expensive searches for short fragments while you continue typing. "
        "Results are cleared while waiting for a delayed search."
        "\n\n"
        "The character limit counts search-box text without leading or trailing "
        "whitespace. It does not count expanded filters or estimate search cost. "
        "Clearing the search box is handled immediately."
    ), typingGroup);
    typingDescription->setWordWrap(true);
    typingLayout->addWidget(typingDescription);

    layout->addWidget(typingGroup);

    auto* emptyGroup = new QGroupBox(QStringLiteral("Empty query"), content);
    auto* emptyLayout = new QVBoxLayout(emptyGroup);

    showEmptyQueryResultsCheckBox_ = new QCheckBox(
        QStringLiteral("Show results when the search query is empty"), emptyGroup);
    showEmptyQueryResultsCheckBox_->setChecked(preference.showEmptyQueryResults);
    emptyLayout->addWidget(showEmptyQueryResultsCheckBox_);

    auto* emptyDescription = new QLabel(QStringLiteral(
        "When disabled, an empty search with no active filter shows no results. "
        "An active filter still shows filter-only results."
    ), emptyGroup);
    emptyDescription->setWordWrap(true);
    emptyLayout->addWidget(emptyDescription);

    layout->addWidget(emptyGroup);
    layout->addStretch();

    scrollArea->setWidget(content);
    pageLayout->addWidget(scrollArea, 1);

    auto updateStates = [this, delayRow, thresholdRow]() {
        const bool enabled = debounceEnabledCheckBox_->isChecked();
        delayRow->setEnabled(enabled);
        debounceShortQueriesOnlyCheckBox_->setEnabled(enabled);
        thresholdRow->setEnabled(
            enabled && debounceShortQueriesOnlyCheckBox_->isChecked());
    };

    for (auto* checkBox : {
             debounceEnabledCheckBox_,
             debounceShortQueriesOnlyCheckBox_,
             showEmptyQueryResultsCheckBox_}) {
        connect(checkBox, &QCheckBox::toggled, this, [this, updateStates]() {
            updateStates();
            updateApplyButtonEnabled();
        });
    }

    for (auto* spinBox : {
             debounceDelaySpinBox_,
             immediateSearchMinCharactersSpinBox_}) {
        connect(spinBox, &QSpinBox::valueChanged, this, [this]() {
            updateApplyButtonEnabled();
        });
    }

    updateStates();
    return page;
}

SearchInteractionPreferences PreferencesDialog::searchInteractionFromWidgets() const
{
    return {
        .debounceEnabled = debounceEnabledCheckBox_->isChecked(),
        .debounceDelayMs = debounceDelaySpinBox_->value(),
        .debounceShortQueriesOnly = debounceShortQueriesOnlyCheckBox_->isChecked(),
        .immediateSearchMinCharacters = immediateSearchMinCharactersSpinBox_->value(),
        .showEmptyQueryResults = showEmptyQueryResultsCheckBox_->isChecked(),
    };
}

bool PreferencesDialog::hasSearchBehaviorChanges() const
{
    return searchInteractionFromWidgets() != preferences_.searchInteraction();
}

QWidget* PreferencesDialog::createWindowsPage()
{
    auto* page = new QWidget(this);
    auto* pageLayout = new QVBoxLayout(page);

    auto* label = new QLabel(
        QStringLiteral(
            "<h2>Windows</h2>"
            "<p>Configure how Kerything opens, creates, and closes search windows, including system tray behavior.</p>"
        ),
        page
    );
    label->setWordWrap(true);

    pageLayout->addWidget(label);

    auto* scrollArea = new QScrollArea(page);
    scrollArea->setWidgetResizable(true);
    scrollArea->setFrameShape(QFrame::NoFrame);

    auto* content = new QWidget(scrollArea);
    auto* layout = new QVBoxLayout(content);
    layout->setContentsMargins(0, 0, 0, 0);

    auto* launchGroup = new QGroupBox(QStringLiteral("Launch"), content);
    auto* launchLayout = new QVBoxLayout(launchGroup);

    createNewWindowOnLaunchCheckBox_ = new QCheckBox(
        QStringLiteral("Create a new window when running Kerything"),
        launchGroup
    );
    createNewWindowOnLaunchCheckBox_->setChecked(preferences_.createNewWindowOnLaunch());
    createNewWindowOnLaunchCheckBox_->setToolTip(
        QStringLiteral(
            "When enabled, launching Kerything while it is already running opens another search window.\n"
            "When disabled, Kerything tries to present the last active window instead.\n"
            "If windows were hidden with the tray menu, they are restored first."
        )
    );

    auto* createNewWindowOnLaunchDescription = new QLabel(
        QStringLiteral(
            "When enabled, launching Kerything while it is already running opens another search window. "
            "When disabled, Kerything tries to present an existing window instead. "
            "If windows were hidden with the tray menu, launching Kerything restores them first. "
            "Some Wayland compositors may ignore requests to raise or activate existing windows."
        ),
        launchGroup
    );
    createNewWindowOnLaunchDescription->setWordWrap(true);

    launchLayout->addWidget(createNewWindowOnLaunchCheckBox_);
    launchLayout->addWidget(createNewWindowOnLaunchDescription);

    layout->addWidget(launchGroup);

    auto* newWindowsGroup = new QGroupBox(QStringLiteral("New windows"), content);
    auto* newWindowsLayout = new QVBoxLayout(newWindowsGroup);

    carryFilterToNewWindowsCheckBox_ = new QCheckBox(
        QStringLiteral("Carry over the active filter to new windows"),
        newWindowsGroup
    );
    carryFilterToNewWindowsCheckBox_->setChecked(preferences_.carryFilterToNewWindows());
    carryFilterToNewWindowsCheckBox_->setToolTip(
        QStringLiteral(
            "When enabled, File > New Window and Ctrl+N copy the current window’s active filter\n"
            "into the new search window."
        )
    );

    carrySearchOptionsToNewWindowsCheckBox_ = new QCheckBox(
        QStringLiteral("Carry over search options to new windows"),
        newWindowsGroup
    );
    carrySearchOptionsToNewWindowsCheckBox_->setChecked(preferences_.carrySearchOptionsToNewWindows());
    carrySearchOptionsToNewWindowsCheckBox_->setToolTip(
        QStringLiteral(
            "When enabled, File > New Window and Ctrl+N copy the current window's Match Case,\n"
            "Match Whole Word, and Regex into the new search window."
        )
    );

    carrySearchTextToNewWindowsCheckBox_ = new QCheckBox(
        QStringLiteral("Carry over the search text to new windows"),
        newWindowsGroup
    );
    carrySearchTextToNewWindowsCheckBox_->setChecked(preferences_.carrySearchTextToNewWindows());
    carrySearchTextToNewWindowsCheckBox_->setToolTip(
        QStringLiteral(
            "When enabled, File > New Window and Ctrl+N copy the current search text\n"
            "into the new search window."
        )
    );

    carryResultSortingToNewWindowsCheckBox_ = new QCheckBox(
        QStringLiteral("Carry over result sorting to new windows"),
        newWindowsGroup
    );
    carryResultSortingToNewWindowsCheckBox_->setChecked(preferences_.carryResultSortingToNewWindows());
    carryResultSortingToNewWindowsCheckBox_->setToolTip(
        QStringLiteral(
            "When enabled, File > New Window and Ctrl+N copy the current result sort column\n"
            "and direction into the new search window."
        )
    );

    carryWindowSizeAndColumnWidthsToNewWindowsCheckBox_ = new QCheckBox(
        QStringLiteral("Carry over window size and column widths to new windows"),
        newWindowsGroup
    );
    carryWindowSizeAndColumnWidthsToNewWindowsCheckBox_->setChecked(preferences_.carryWindowSizeAndColumnWidthsToNewWindows());
    carryWindowSizeAndColumnWidthsToNewWindowsCheckBox_->setToolTip(
        QStringLiteral(
            "When enabled, File > New Window and Ctrl+N use the current window's width,\n"
            "height, and search result column widths for the new search window."
        )
    );

    auto* newWindowStateDescription = new QLabel(
        QStringLiteral(
            "These options control what is copied from the current window when you open another window "
            "using File > New Window or Ctrl+N."
        ),
        newWindowsGroup
    );
    newWindowStateDescription->setWordWrap(true);

    newWindowsLayout->addWidget(carryFilterToNewWindowsCheckBox_);
    newWindowsLayout->addWidget(carrySearchOptionsToNewWindowsCheckBox_);
    newWindowsLayout->addWidget(carrySearchTextToNewWindowsCheckBox_);
    newWindowsLayout->addWidget(carryResultSortingToNewWindowsCheckBox_);
    newWindowsLayout->addWidget(carryWindowSizeAndColumnWidthsToNewWindowsCheckBox_);
    newWindowsLayout->addWidget(newWindowStateDescription);

    layout->addWidget(newWindowsGroup);

    auto* trayGroup = new QGroupBox(QStringLiteral("System tray"), content);
    auto* trayLayout = new QVBoxLayout(trayGroup);

    showTrayIconCheckBox_ = new QCheckBox(
        QStringLiteral("Show system tray icon"),
        trayGroup
    );
    showTrayIconCheckBox_->setChecked(preferences_.showTrayIcon());
    showTrayIconCheckBox_->setToolTip(
        QStringLiteral(
            "Show a Kerything icon in the desktop environment's system tray when available.\n"
            "The tray menu can hide and restore all search windows, open Preferences, or quit Kerything."
        )
    );

    closeToTrayCheckBox_ = new QCheckBox(
        QStringLiteral("Keep running in tray when the last window is closed"),
        trayGroup
    );
    closeToTrayCheckBox_->setChecked(preferences_.closeToTray());
    closeToTrayCheckBox_->setToolTip(
        QStringLiteral(
            "When enabled, closing the last Kerything search window keeps the application running in the tray.\n"
            "Closing extra search windows still closes those windows normally.\n"
            "Use Quit from the tray menu or File menu to exit completely."
        )
    );

    showCloseToTrayNotificationCheckBox_ = new QCheckBox(
        QStringLiteral("Show a notification once per session when Kerything keeps running in the tray"),
        trayGroup
    );
    showCloseToTrayNotificationCheckBox_->setChecked(preferences_.showCloseToTrayNotification());
    showCloseToTrayNotificationCheckBox_->setToolTip(
        QStringLiteral(
            "When enabled, Kerything shows a notification once per session when the last window is closed\n"
            "and the application continues running in the system tray."
        )
    );

    auto* trayDescription = new QLabel(
        QStringLiteral(
            "Tray availability depends on your Linux desktop environment. If no system tray is available, "
            "Kerything will close normally instead of continuing in the background."
        ),
        trayGroup
    );
    trayDescription->setWordWrap(true);

    trayLayout->addWidget(showTrayIconCheckBox_);
    trayLayout->addWidget(closeToTrayCheckBox_);
    trayLayout->addWidget(showCloseToTrayNotificationCheckBox_);
    trayLayout->addWidget(trayDescription);

    layout->addWidget(trayGroup);

    auto syncTrayOptionStates = [this]() {
        if (!showTrayIconCheckBox_ ||
            !closeToTrayCheckBox_ ||
            !showCloseToTrayNotificationCheckBox_) {
            return;
        }

        if (closeToTrayCheckBox_->isChecked() && !showTrayIconCheckBox_->isChecked()) {
            const QSignalBlocker blocker(showTrayIconCheckBox_);
            showTrayIconCheckBox_->setChecked(true);
        }

        showTrayIconCheckBox_->setEnabled(!closeToTrayCheckBox_->isChecked());
        showTrayIconCheckBox_->setToolTip(
            closeToTrayCheckBox_->isChecked()
                ? QStringLiteral("The tray icon is required when Kerything keeps running after the last window is closed.")
                : QStringLiteral(
                    "Show a Kerything icon in the desktop environment's system tray when available.\n"
                    "The tray menu can hide and restore all search windows, open Preferences, or quit Kerything."
                )
        );

        showCloseToTrayNotificationCheckBox_->setEnabled(closeToTrayCheckBox_->isChecked());
        showCloseToTrayNotificationCheckBox_->setToolTip(
            closeToTrayCheckBox_->isChecked()
                ? QStringLiteral(
                    "When enabled, Kerything shows a notification once per session when the last window is closed\n"
                    "and the application continues running in the system tray."
                )
                : QStringLiteral("This notification is only used when Kerything keeps running in the tray.")
        );
    };

    syncTrayOptionStates();
    layout->addStretch();

    scrollArea->setWidget(content);
    pageLayout->addWidget(scrollArea, 1);

    connect(createNewWindowOnLaunchCheckBox_, &QCheckBox::toggled, this, [this]() {
        updateApplyButtonEnabled();
    });

    connect(carryFilterToNewWindowsCheckBox_, &QCheckBox::toggled, this, [this]() {
        updateApplyButtonEnabled();
    });

    connect(carrySearchOptionsToNewWindowsCheckBox_, &QCheckBox::toggled, this, [this]() {
        updateApplyButtonEnabled();
    });

    connect(carrySearchTextToNewWindowsCheckBox_, &QCheckBox::toggled, this, [this]() {
        updateApplyButtonEnabled();
    });

    connect(carryResultSortingToNewWindowsCheckBox_, &QCheckBox::toggled, this, [this]() {
        updateApplyButtonEnabled();
    });

    connect(carryWindowSizeAndColumnWidthsToNewWindowsCheckBox_, &QCheckBox::toggled, this, [this]() {
        updateApplyButtonEnabled();
    });

    connect(showTrayIconCheckBox_, &QCheckBox::toggled, this, [this]() {
        updateApplyButtonEnabled();
    });

    connect(closeToTrayCheckBox_, &QCheckBox::toggled, this, [this](bool checked) {
        if (checked && showTrayIconCheckBox_ && !showTrayIconCheckBox_->isChecked()) {
            const QSignalBlocker blocker(showTrayIconCheckBox_);
            showTrayIconCheckBox_->setChecked(true);
        }

        if (showTrayIconCheckBox_) {
            showTrayIconCheckBox_->setEnabled(!checked);
            showTrayIconCheckBox_->setToolTip(
                checked
                    ? QStringLiteral("The tray icon is required when Kerything keeps running after the last window is closed.")
                    : QStringLiteral(
                        "Show a Kerything icon in the desktop environment's system tray when available.\n"
                        "The tray menu can hide and restore all search windows, open Preferences, or quit Kerything."
                    )
            );
        }

        if (showCloseToTrayNotificationCheckBox_) {
            showCloseToTrayNotificationCheckBox_->setEnabled(checked);
            showCloseToTrayNotificationCheckBox_->setToolTip(
                checked
                    ? QStringLiteral(
                        "When enabled, Kerything shows a notification once per session when the last window is closed\n"
                        "and the application continues running in the system tray."
                    )
                    : QStringLiteral("This notification is only used when Kerything keeps running in the tray.")
            );
        }

        updateApplyButtonEnabled();
    });

    connect(showCloseToTrayNotificationCheckBox_, &QCheckBox::toggled, this, [this]() {
        updateApplyButtonEnabled();
    });

    return page;
}

QWidget* PreferencesDialog::createInterfacePage()
{
    auto* page = new QWidget(this);
    auto* pageLayout = new QVBoxLayout(page);

    auto* label = new QLabel(
        QStringLiteral(
            "<h2>Interface</h2>"
            "<p>Configure user-interface behavior.</p>"
        ),
        page
    );
    label->setWordWrap(true);

    pageLayout->addWidget(label);

    auto* scrollArea = new QScrollArea(page);
    scrollArea->setWidgetResizable(true);
    scrollArea->setFrameShape(QFrame::NoFrame);

    auto* content = new QWidget(scrollArea);
    auto* layout = new QVBoxLayout(content);
    layout->setContentsMargins(0, 0, 0, 0);

    // --- Window title group ---
    auto* windowTitleGroup = new QGroupBox(QStringLiteral("Window title"), content);
    auto* windowTitleLayout = new QVBoxLayout(windowTitleGroup);

    showSearchTextInWindowTitlesCheckBox_ = new QCheckBox(
        QStringLiteral("Show search text in window titles"),
        windowTitleGroup
    );
    showSearchTextInWindowTitlesCheckBox_->setChecked(preferences_.showSearchTextInWindowTitles());
    showSearchTextInWindowTitlesCheckBox_->setToolTip(
        QStringLiteral(
            "When enabled, the current search text is shown in the window's title.\n"
            "Disable this to keep search text out of window titles."
        )
    );

    auto* windowTitleDescription = new QLabel(
        QStringLiteral(
            "Show search text in window titles to help distinguish windows in the task switcher."
        ),
        windowTitleGroup
    );
    windowTitleDescription->setWordWrap(true);

    windowTitleLayout->addWidget(showSearchTextInWindowTitlesCheckBox_);
    windowTitleLayout->addWidget(windowTitleDescription);
    layout->addWidget(windowTitleGroup);

    connect(showSearchTextInWindowTitlesCheckBox_, &QCheckBox::toggled, this, [this]() {
        updateApplyButtonEnabled();
    });

    // --- Filters group ---
    auto* filtersGroup = new QGroupBox(QStringLiteral("Filters"), content);
    auto* filtersLayout = new QVBoxLayout(filtersGroup);

    showFiltersDropdownCheckBox_ = new QCheckBox(
        QStringLiteral("Show filter dropdown next to the search box"),
        filtersGroup
    );
    showFiltersDropdownCheckBox_->setChecked(preferences_.showFiltersDropdown());
    showFiltersDropdownCheckBox_->setToolTip(
        QStringLiteral(
            "When enabled, each search window shows a filter dropdown on the right side of the search box."
        )
    );

    auto* filtersDescription = new QLabel(
        QStringLiteral(
            "The dropdown contains the same filter choices as the Filter menu and lets you switch filters without opening the menu."
        ),
        filtersGroup
    );
    filtersDescription->setWordWrap(true);

    filtersLayout->addWidget(showFiltersDropdownCheckBox_);
    filtersLayout->addWidget(filtersDescription);

    layout->addWidget(filtersGroup);

    // --- Preview pane group ---
    auto* previewPaneGroup = new QGroupBox(QStringLiteral("Preview pane"), content);
    auto* previewPaneLayout = new QVBoxLayout(previewPaneGroup);

    showPreviewPaneCheckBox_ = new QCheckBox(
        QStringLiteral("Show preview pane"),
        previewPaneGroup
    );
    showPreviewPaneCheckBox_->setChecked(preferences_.showPreviewPane());
    showPreviewPaneCheckBox_->setToolTip(
        QStringLiteral("When enabled, the preview pane is shown on the right side of every search window.")
    );

    auto* previewPaneDescription = new QLabel(
        QStringLiteral(
            "The preview pane shows a preview and file details for the selected search result."
        ),
        previewPaneGroup
    );
    previewPaneDescription->setWordWrap(true);

    previewPaneLayout->addWidget(showPreviewPaneCheckBox_);
    previewPaneLayout->addWidget(previewPaneDescription);

    layout->addWidget(previewPaneGroup);

    // --- Search results group ---
    auto* searchResultsGroup = new QGroupBox(QStringLiteral("Search results"), content);
    auto* searchResultsLayout = new QVBoxLayout(searchResultsGroup);

    showInFileManagerOnPathDoubleClickCheckBox_ = new QCheckBox(
        QStringLiteral("Show in file manager when double-clicking the Path column"),
        searchResultsGroup
    );
    showInFileManagerOnPathDoubleClickCheckBox_->setChecked(
        preferences_.showInFileManagerOnPathDoubleClick()
    );
    showInFileManagerOnPathDoubleClickCheckBox_->setToolTip(
        QStringLiteral(
            "When enabled, double-clicking the Path cell of a search result opens the item’s location\n"
            "in the file manager instead of opening the file."
        )
    );

    auto* showInFileManagerOnPathDoubleClickDescription = new QLabel(
        QStringLiteral(
            "When enabled, the Path column can be used as a shortcut for locating files in your file manager."
        ),
        searchResultsGroup
    );
    showInFileManagerOnPathDoubleClickDescription->setWordWrap(true);

    searchResultsLayout->addWidget(showInFileManagerOnPathDoubleClickCheckBox_);
    searchResultsLayout->addWidget(showInFileManagerOnPathDoubleClickDescription);

    showHighlightedSearchTermsCheckBox_ = new QCheckBox(
        QStringLiteral("Show highlighted search terms in result names"),
        searchResultsGroup
    );
    showHighlightedSearchTermsCheckBox_->setChecked(
        preferences_.showHighlightedSearchTerms()
    );
    showHighlightedSearchTermsCheckBox_->setToolTip(
        QStringLiteral(
            "When enabled, matching search text is shown in bold in the Name column."
        )
    );

    auto* showHighlightedSearchTermsDescription = new QLabel(
        QStringLiteral(
            "When enabled, matching search text is shown in bold in the Name column. Search term highlighting "
            "only affects visible result text and does not change sorting or matching."
        ),
        searchResultsGroup
    );
    showHighlightedSearchTermsDescription->setWordWrap(true);

    searchResultsLayout->addWidget(showHighlightedSearchTermsCheckBox_);
    searchResultsLayout->addWidget(showHighlightedSearchTermsDescription);

    layout->addWidget(searchResultsGroup);
    layout->addStretch();

    scrollArea->setWidget(content);
    pageLayout->addWidget(scrollArea, 1);

    connect(showFiltersDropdownCheckBox_, &QCheckBox::toggled, this, [this]() {
        updateApplyButtonEnabled();
    });

    connect(showInFileManagerOnPathDoubleClickCheckBox_, &QCheckBox::toggled, this, [this]() {
        updateApplyButtonEnabled();
    });

    connect(showHighlightedSearchTermsCheckBox_, &QCheckBox::toggled, this, [this]() {
        updateApplyButtonEnabled();
    });

    return page;
}

QWidget* PreferencesDialog::createSortingPage()
{
    auto* page = new QWidget(this);
    auto* pageLayout = new QVBoxLayout(page);

    auto* label = new QLabel(
        QStringLiteral(
            "<h2>Sorting</h2>"
            "<p>Configure search-result sorting behavior.</p>"
        ),
        page
    );
    label->setWordWrap(true);

    pageLayout->addWidget(label);

    auto* scrollArea = new QScrollArea(page);
    scrollArea->setWidgetResizable(true);
    scrollArea->setFrameShape(QFrame::NoFrame);

    auto* content = new QWidget(scrollArea);
    auto* layout = new QVBoxLayout(content);
    layout->setContentsMargins(0, 0, 0, 0);

    auto* sortingGroup = new QGroupBox(QStringLiteral("Sorting"), content);
    auto* sortingLayout = new QVBoxLayout(sortingGroup);

    auto* defaultSortRow = new QWidget(sortingGroup);
    auto* defaultSortLayout = new QHBoxLayout(defaultSortRow);
    defaultSortLayout->setContentsMargins(0, 0, 0, 0);

    auto* defaultSortColumnLabel = new QLabel(QStringLiteral("Default sort column:"), defaultSortRow);

    defaultSortColumnComboBox_ = new QComboBox(defaultSortRow);
    defaultSortColumnComboBox_->addItem(QStringLiteral("Name"), SearchResultColumn::Name);
    defaultSortColumnComboBox_->addItem(QStringLiteral("Path"), SearchResultColumn::Path);
    defaultSortColumnComboBox_->addItem(QStringLiteral("Size"), SearchResultColumn::Size);
    defaultSortColumnComboBox_->addItem(QStringLiteral("Date Modified"), SearchResultColumn::DateModified);

    const int defaultSortColumnIndex = defaultSortColumnComboBox_->findData(preferences_.defaultSortColumn());
    defaultSortColumnComboBox_->setCurrentIndex(defaultSortColumnIndex >= 0 ? defaultSortColumnIndex : 0);
    defaultSortColumnComboBox_->setToolTip(
        QStringLiteral("Choose the sort column used when a new search window does not carry sorting from another window.")
    );

    auto* defaultSortOrderLabel = new QLabel(QStringLiteral("Direction:"), defaultSortRow);

    defaultSortOrderComboBox_ = new QComboBox(defaultSortRow);
    defaultSortOrderComboBox_->addItem(
        QStringLiteral("Ascending"),
        static_cast<int>(Qt::AscendingOrder)
    );
    defaultSortOrderComboBox_->addItem(
        QStringLiteral("Descending"),
        static_cast<int>(Qt::DescendingOrder)
    );

    const int defaultSortOrderIndex = defaultSortOrderComboBox_->findData(
        static_cast<int>(preferences_.defaultSortOrder())
    );
    defaultSortOrderComboBox_->setCurrentIndex(defaultSortOrderIndex >= 0 ? defaultSortOrderIndex : 0);
    defaultSortOrderComboBox_->setToolTip(
        QStringLiteral("Choose the sort direction used when a new search window does not carry sorting from another window.")
    );

    defaultSortLayout->addWidget(defaultSortColumnLabel);
    defaultSortLayout->addWidget(defaultSortColumnComboBox_);
    defaultSortLayout->addSpacing(12);
    defaultSortLayout->addWidget(defaultSortOrderLabel);
    defaultSortLayout->addWidget(defaultSortOrderComboBox_);
    defaultSortLayout->addStretch();

    sortDateDescendingFirstCheckBox_ = new QCheckBox(
        QStringLiteral("Sort Date Modified descending (newest files) first"),
        sortingGroup
    );
    sortDateDescendingFirstCheckBox_->setChecked(preferences_.sortDateDescendingFirst());
    sortDateDescendingFirstCheckBox_->setToolTip(
        QStringLiteral(
            "When enabled, the first click on the Date Modified column sorts newest files first."
        )
    );

    sortSizeDescendingFirstCheckBox_ = new QCheckBox(
        QStringLiteral("Sort Size descending (largest files) first"),
        sortingGroup
    );
    sortSizeDescendingFirstCheckBox_->setChecked(preferences_.sortSizeDescendingFirst());
    sortSizeDescendingFirstCheckBox_->setToolTip(
        QStringLiteral(
            "When enabled, the first click on the Size column sorts largest files first."
        )
    );

    sortingLayout->addWidget(defaultSortRow);
    sortingLayout->addWidget(sortDateDescendingFirstCheckBox_);
    sortingLayout->addWidget(sortSizeDescendingFirstCheckBox_);

    auto* sortingDescription = new QLabel(
        QStringLiteral(
            "The default sort is used for new search windows unless result sorting is carried over from an existing window. "
            "The first-click options only affect the first click when changing to the Size or Date Modified column. "
            "Further clicks continue toggling the sort direction normally."
        ),
        sortingGroup
    );
    sortingDescription->setWordWrap(true);
    sortingLayout->addWidget(sortingDescription);

    layout->addWidget(sortingGroup);
    layout->addStretch();

    scrollArea->setWidget(content);
    pageLayout->addWidget(scrollArea, 1);

    connect(defaultSortColumnComboBox_, &QComboBox::currentIndexChanged, this, [this]() {
        updateApplyButtonEnabled();
    });

    connect(defaultSortOrderComboBox_, &QComboBox::currentIndexChanged, this, [this]() {
        updateApplyButtonEnabled();
    });

    connect(sortDateDescendingFirstCheckBox_, &QCheckBox::toggled, this, [this]() {
        updateApplyButtonEnabled();
    });

    connect(sortSizeDescendingFirstCheckBox_, &QCheckBox::toggled, this, [this]() {
        updateApplyButtonEnabled();
    });

    return page;
}

QWidget* PreferencesDialog::createAdvancedPage()
{
    auto* page = new QWidget(this);
    auto* pageLayout = new QVBoxLayout(page);

    auto* label = new QLabel(
        QStringLiteral(
            "<h2>Advanced</h2>"
            "<p>Advanced maintenance actions and application-wide preferences for Kerything.</p>"
        ),
        page
    );
    label->setWordWrap(true);

    pageLayout->addWidget(label);

    auto* scrollArea = new QScrollArea(page);
    scrollArea->setWidgetResizable(true);
    scrollArea->setFrameShape(QFrame::NoFrame);

    auto* content = new QWidget(scrollArea);
    auto* layout = new QVBoxLayout(content);
    layout->setContentsMargins(0, 0, 0, 0);

    auto* liveUpdatesGroup = new QGroupBox(QStringLiteral("Live updates"), content);
    auto* liveUpdatesLayout = new QVBoxLayout(liveUpdatesGroup);

    autoRefreshLiveUpdatesCheckBox_ = new QCheckBox(
        QStringLiteral("Automatically refresh and re-sort visible search results as live updates arrive"),
        liveUpdatesGroup
    );
    autoRefreshLiveUpdatesCheckBox_->setChecked(preferences_.autoRefreshResultsForLiveUpdates());
    autoRefreshLiveUpdatesCheckBox_->setToolTip(
        QStringLiteral(
            "When disabled, Kerything still keeps the internal index up to date,\n"
            "but visible search results are not automatically refreshed or re-sorted\n"
            "until you search again or re-enable this option."
        )
    );

    auto* liveUpdatesDescription = new QLabel(
        QStringLiteral(
            "Disable this if many filesystem changes are occurring and you want the visible results list to stay still while you browse it. "
            "The internal index will continue receiving live updates."
        ),
        liveUpdatesGroup
    );
    liveUpdatesDescription->setWordWrap(true);

    liveUpdatesLayout->addWidget(autoRefreshLiveUpdatesCheckBox_);
    liveUpdatesLayout->addWidget(liveUpdatesDescription);

    layout->addWidget(liveUpdatesGroup);

    auto* firstRunGroup = new QGroupBox(QStringLiteral("First-run setup"), content);
    auto* firstRunLayout = new QVBoxLayout(firstRunGroup);

    auto* firstRunDescription = new QLabel(
        QStringLiteral(
            "Resetting first-run setup will make Kerything show the initial device selection "
            "setup again the next time it starts. Your saved device preferences are not deleted."
        ),
        firstRunGroup
    );
    firstRunDescription->setWordWrap(true);

    auto* resetFirstRunButton = new QPushButton(QStringLiteral("Reset first-run setup"), firstRunGroup);

    firstRunLayout->addWidget(firstRunDescription);
    firstRunLayout->addWidget(resetFirstRunButton, 0, Qt::AlignLeft);

    layout->addWidget(firstRunGroup);
    layout->addStretch();

    scrollArea->setWidget(content);
    pageLayout->addWidget(scrollArea, 1);

    connect(resetFirstRunButton, &QPushButton::clicked, this, [this]() {
        const QMessageBox::StandardButton result = QMessageBox::question(
            this,
            QStringLiteral("Reset first-run setup?"),
            QStringLiteral(
                "Kerything will show the initial device selection setup again the next time it starts.\n\n"
                "This will not delete your saved device preferences.\n\n"
                "Do you want to continue?"
            ),
            QMessageBox::Reset | QMessageBox::Cancel,
            QMessageBox::Cancel
        );

        if (result != QMessageBox::Reset) {
            return;
        }

        preferences_.setInitialDeviceSelectionCompleted(false);

        QMessageBox::information(
            this,
            QStringLiteral("First-run setup reset"),
            QStringLiteral("First-run setup has been reset and will appear again the next time Kerything starts.")
        );
    });

    connect(autoRefreshLiveUpdatesCheckBox_, &QCheckBox::toggled, this, [this]() {
        updateApplyButtonEnabled();
    });

    return page;
}

void PreferencesDialog::populateDeviceTable()
{
    if (!deviceTable_) {
        return;
    }

    const QSignalBlocker blocker(deviceTable_);

    std::vector<BlockDevice> sortedDevices = knownDevices_;
    std::sort(
        sortedDevices.begin(),
        sortedDevices.end(),
        BlockDeviceDisplayUtils::deviceLessThan
    );

    deviceTable_->clearContents();
    deviceTable_->setRowCount(static_cast<int>(sortedDevices.size()));

    const QPalette palette = deviceTable_->palette();
    const QBrush unmountedForeground = palette.brush(QPalette::PlaceholderText);

    int row = 0;
    for (const BlockDevice& blockDevice : sortedDevices) {
        const IndexedDevicePreference preference =
            preferences_.indexedDevicePreference(blockDevice.deviceId).value_or(IndexedDevicePreference{
                .deviceId = blockDevice.deviceId
            });

        auto* enabledItem = new QTableWidgetItem();
        enabledItem->setFlags(Qt::ItemIsUserCheckable | Qt::ItemIsEnabled | Qt::ItemIsSelectable);
        enabledItem->setCheckState(preference.enabled ? Qt::Checked : Qt::Unchecked);
        enabledItem->setData(DeviceIdRole, blockDevice.deviceId);
        enabledItem->setData(InitialEnabledRole, preference.enabled);
        enabledItem->setData(
            ScanWhenUnmountedRole,
            DeviceCapabilities::deviceSupportsUnmountedScanning(blockDevice) && preference.scanWhenUnmounted
        );
        enabledItem->setData(ShowOfflineResultsRole, preference.showOfflineResults);
        enabledItem->setData(
            LiveUpdatesEnabledRole,
            DeviceCapabilities::deviceSupportsLiveUpdates(blockDevice) && preference.liveUpdatesEnabled
        );
        enabledItem->setData(SaveIndexToDiskRole, preference.saveIndexToDisk);
        enabledItem->setData(RefreshOnStartupRole, preference.refreshOnStartup);
        enabledItem->setData(RefreshIndexBeforeEnablingLiveUpdatesRole, true);
        deviceTable_->setItem(row, DeviceEnabledColumn, enabledItem);

        auto* nameItem = new QTableWidgetItem(BlockDeviceDisplayUtils::displayNameForBlockDevice(blockDevice));
        nameItem->setToolTip(blockDevice.deviceId);
        deviceTable_->setItem(row, DeviceNameColumn, nameItem);

        auto* statusItem = new QTableWidgetItem(blockDevice.mounted ? QStringLiteral("Mounted") : QStringLiteral("Not mounted"));

        if (blockDevice.mounted &&
            blockDevice.mountedFsType.trimmed().toLower() == QStringLiteral("fuseblk")) {
            if (deviceTable_ && deviceTable_->style()) {
                statusItem->setData(
                    Qt::DecorationRole,
                    deviceTable_->style()
                        ->standardIcon(QStyle::SP_MessageBoxWarning)
                        .pixmap(16, 16)
                );
            }
            statusItem->setToolTip(
                QStringLiteral(
                    "This device is mounted as fuseblk, which usually means it is using a FUSE driver such as ntfs-3g.\n\n"
                    "Kerything can index the mounted files, but live updates are not expected to work for this mount.\n\n"
                    "For NTFS, live updates require a kernel driver such as ntfs3 or the newer kernel ntfs driver."
                )
            );
        }
        else if (blockDevice.mounted && !blockDevice.mountedFsType.trimmed().isEmpty()) {
            statusItem->setToolTip(
                QStringLiteral("Mounted as %1").arg(blockDevice.mountedFsType.trimmed())
            );
        }

        deviceTable_->setItem(row, DeviceStatusColumn, statusItem);

        auto* fsTypeItem = new QTableWidgetItem(
            BlockDeviceDisplayUtils::filesystemDisplayTextForBlockDevice(blockDevice)
        );
        fsTypeItem->setToolTip(
            BlockDeviceDisplayUtils::filesystemToolTipForBlockDevice(blockDevice)
        );
        deviceTable_->setItem(row, DeviceFsTypeColumn, fsTypeItem);

        const QString mountPointText =
            BlockDeviceDisplayUtils::mountPointSummaryForBlockDevice(blockDevice);

        auto* mountPointItem = new QTableWidgetItem(mountPointText);
        mountPointItem->setToolTip(
            BlockDeviceDisplayUtils::mountPointToolTipForBlockDevice(blockDevice)
        );
        deviceTable_->setItem(row, DeviceMountPointColumn, mountPointItem);

        auto* devNodeItem = new QTableWidgetItem(BlockDeviceDisplayUtils::displayOrDash(blockDevice.devNode));
        devNodeItem->setToolTip(blockDevice.deviceId);
        deviceTable_->setItem(row, DeviceNodeColumn, devNodeItem);

        auto* modelItem = new QTableWidgetItem(BlockDeviceDisplayUtils::displayOrDash(blockDevice.diskModel));
        deviceTable_->setItem(row, DeviceModelColumn, modelItem);

        if (!blockDevice.mounted) {
            for (int column = 0; column < DeviceColumnCount; ++column) {
                if (auto* item = deviceTable_->item(row, column)) {
                    item->setForeground(unmountedForeground);
                }
            }
        }

        ++row;
    }
}

void PreferencesDialog::populateIndexTable()
{
    if (!indexTable_) {
        return;
    }

    const QSignalBlocker blocker(indexTable_);

    indexTable_->clearContents();
    indexTable_->setRowCount(static_cast<int>(indexSummaries_.size()));

    const QLocale locale;
    const QPalette palette = indexTable_->palette();
    const QBrush unavailableForeground = palette.brush(QPalette::PlaceholderText);

    int row = 0;
    for (const IndexSummary& summary : indexSummaries_) {
        const bool knownDevice = !summary.deviceId.isEmpty() && knownDeviceById_.contains(summary.deviceId);
        const QString status = statusTextForIndexSummary(summary, knownDevice);
        const QString indexName = displayNameForIndexSummary(summary, knownDeviceById_);

        auto* nameItem = new QTableWidgetItem(indexName);
        nameItem->setData(IndexDeviceIdRole, summary.deviceId);
        nameItem->setData(IndexIdRole, summary.indexId);
        nameItem->setData(IndexSavedAvailableRole, summary.savedIndexAvailable);
        nameItem->setData(IndexStaleRole, summary.stale);
        nameItem->setToolTip(summary.deviceId);
        indexTable_->setItem(row, IndexNameColumn, nameItem);

        auto* statusItem = new QTableWidgetItem(status);
        if (summary.stale) {
            if (indexTable_ && indexTable_->style()) {
                statusItem->setData(
                    Qt::DecorationRole,
                    indexTable_->style()
                        ->standardIcon(QStyle::SP_MessageBoxWarning)
                        .pixmap(16, 16)
                );
            }

            statusItem->setToolTip(
                staleReasonExplanation(
                    primaryIndexStaleReason(summary.staleReasons)
                )
            );
        }
        else if (!knownDevice) {
            if (indexTable_ && indexTable_->style()) {
                statusItem->setData(
                    Qt::DecorationRole,
                    indexTable_->style()
                        ->standardIcon(QStyle::SP_MessageBoxWarning)
                        .pixmap(16, 16)
                );
            }

            statusItem->setToolTip(
                QStringLiteral(
                    "The indexed device is no longer visible in the current device list.\n"
                    "You can keep using offline results or forget this index."
                )
            );
        }
        indexTable_->setItem(row, IndexStatusColumn, statusItem);

        const qsizetype liveRecords = std::max<qsizetype>(
            0,
            summary.recordCount - summary.deletedRecordCount
        );

        auto* recordsItem = new QTableWidgetItem(locale.toString(liveRecords));
        recordsItem->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
        recordsItem->setToolTip(
            summary.deletedRecordCount > 0
                ? QStringLiteral("%1 live records, %2 deleted/tombstoned records, %3 total stored records")
                    .arg(locale.toString(liveRecords))
                    .arg(locale.toString(summary.deletedRecordCount))
                    .arg(locale.toString(summary.recordCount))
                : QStringLiteral("%1 records").arg(locale.toString(liveRecords))
        );
        indexTable_->setItem(row, IndexRecordsColumn, recordsItem);

        indexTable_->setItem(
            row,
            IndexFilesystemColumn,
            new QTableWidgetItem(summary.fsType.trimmed().isEmpty() ? QStringLiteral("—") : summary.fsType)
        );

        indexTable_->setItem(
            row,
            IndexLastIndexedColumn,
            new QTableWidgetItem(formatIndexTime(summary.lastIndexedTime))
        );

        auto* lastUpdatedItem = new QTableWidgetItem(formatIndexTime(summary.lastUpdatedTime));
        lastUpdatedItem->setToolTip(
            summary.lastUpdatedTime > 0
                ? QStringLiteral("Last time this index changed due to a full scan or live updates.")
                : QStringLiteral("No update time is known for this index.")
        );
        indexTable_->setItem(row, IndexLastUpdatedColumn, lastUpdatedItem);

        if (!knownDevice) {
            for (int column = 0; column < IndexColumnCount; ++column) {
                if (auto* item = indexTable_->item(row, column)) {
                    item->setForeground(unavailableForeground);
                }
            }
        }

        ++row;
    }
}

void PreferencesDialog::populateFilterTable()
{
    populateFilterTable(preferences_.searchFilters());
}

void PreferencesDialog::populateFilterTable(const std::vector<SearchFilterPreference>& filters)
{
    if (!filterTable_) {
        return;
    }

    const QSignalBlocker blocker(filterTable_);

    filterTable_->clearContents();
    filterTable_->setRowCount(static_cast<int>(filters.size()));

    int row = 0;
    for (const SearchFilterPreference& filter : filters) {
        auto* nameItem = new QTableWidgetItem(filter.name);
        nameItem->setData(FilterIdRole, filter.id);

        auto* macroItem = new QTableWidgetItem(filter.macro);
        macroItem->setToolTip(
            filter.macro.trimmed().isEmpty()
                ? QStringLiteral("Optional macro. Example: audio lets you type audio: in the search box.")
                : QStringLiteral("%1:").arg(filter.macro.trimmed())
        );

        auto* queryItem = new QTableWidgetItem(filter.query);
        queryItem->setToolTip(filter.query);

        filterTable_->setItem(row, FilterNameColumn, nameItem);
        filterTable_->setItem(row, FilterMacroColumn, macroItem);
        filterTable_->setItem(row, FilterQueryColumn, queryItem);

        ++row;
    }

    if (filterTable_->rowCount() > 0) {
        filterTable_->setCurrentCell(0, FilterNameColumn);
    }

    updateFilterButtonStates();
}

QStringList PreferencesDialog::enabledDeviceIdsFromTable() const
{
    QStringList out;

    if (!deviceTable_) {
        return out;
    }

    for (int row = 0; row < deviceTable_->rowCount(); ++row) {
        const auto* item = deviceTable_->item(row, DeviceEnabledColumn);
        if (!item || item->checkState() != Qt::Checked) {
            continue;
        }

        const QString deviceId = item->data(DeviceIdRole).toString();
        if (!deviceId.isEmpty()) {
            out << deviceId;
        }
    }

    return out;
}

bool PreferencesDialog::scanWhenUnmountedForDevice(const QString& deviceId) const
{
    if (!unmountedScanningSupportedForDevice(deviceId)) {
        return false;
    }

    if (!deviceTable_) {
        return true;
    }

    for (int row = 0; row < deviceTable_->rowCount(); ++row) {
        const auto* item = deviceTable_->item(row, DeviceEnabledColumn);
        if (item && item->data(DeviceIdRole).toString() == deviceId) {
            return item->data(ScanWhenUnmountedRole).toBool();
        }
    }

    return true;
}

bool PreferencesDialog::showOfflineResultsForDevice(const QString& deviceId) const
{
    if (!deviceTable_) {
        return true;
    }

    for (int row = 0; row < deviceTable_->rowCount(); ++row) {
        const auto* item = deviceTable_->item(row, DeviceEnabledColumn);
        if (item && item->data(DeviceIdRole).toString() == deviceId) {
            return item->data(ShowOfflineResultsRole).toBool();
        }
    }

    return true;
}

bool PreferencesDialog::saveIndexToDiskForDevice(const QString& deviceId) const
{
    if (!deviceTable_) {
        return true;
    }

    for (int row = 0; row < deviceTable_->rowCount(); ++row) {
        const auto* item = deviceTable_->item(row, DeviceEnabledColumn);
        if (item && item->data(DeviceIdRole).toString() == deviceId) {
            return item->data(SaveIndexToDiskRole).toBool();
        }
    }

    return true;
}

bool PreferencesDialog::refreshOnStartupForDevice(const QString& deviceId) const
{
    if (!deviceTable_) {
        return true;
    }

    for (int row = 0; row < deviceTable_->rowCount(); ++row) {
        const auto* item = deviceTable_->item(row, DeviceEnabledColumn);
        if (item && item->data(DeviceIdRole).toString() == deviceId) {
            return item->data(RefreshOnStartupRole).toBool();
        }
    }

    return true;
}

bool PreferencesDialog::isBtrfsDevice(const QString& deviceId) const
{
    const auto knownDeviceIt = knownDeviceById_.constFind(deviceId);
    if (knownDeviceIt != knownDeviceById_.constEnd()) {
        return BlockDeviceDisplayUtils::isBtrfsDevice(knownDeviceIt.value());
    }

    const IndexedDevicePreference preference =
        originalPreferencesByDeviceId_.value(
            deviceId,
            IndexedDevicePreference{ .deviceId = deviceId }
        );

    return preference.fsType.trimmed().compare(
        QStringLiteral("btrfs"),
        Qt::CaseInsensitive
    ) == 0;
}

bool PreferencesDialog::unmountedScanningSupportedForDevice(const QString& deviceId) const
{
    const auto knownDeviceIt = knownDeviceById_.constFind(deviceId);
    if (knownDeviceIt != knownDeviceById_.constEnd()) {
        return DeviceCapabilities::deviceSupportsUnmountedScanning(knownDeviceIt.value());
    }

    const IndexedDevicePreference preference =
        originalPreferencesByDeviceId_.value(
            deviceId,
            IndexedDevicePreference{ .deviceId = deviceId }
        );

    return DeviceCapabilities::preferenceSupportsUnmountedScanning(preference);
}

bool PreferencesDialog::liveUpdatesEnabledForDevice(const QString& deviceId) const
{
    if (!liveUpdatesSupportedForDevice(deviceId)) {
        return false;
    }

    if (!deviceTable_) {
        return true;
    }

    for (int row = 0; row < deviceTable_->rowCount(); ++row) {
        const auto* item = deviceTable_->item(row, DeviceEnabledColumn);
        if (item && item->data(DeviceIdRole).toString() == deviceId) {
            return item->data(LiveUpdatesEnabledRole).toBool();
        }
    }

    return true;
}

bool PreferencesDialog::liveUpdatesSupportedForDevice(const QString& deviceId) const
{
    const auto knownDeviceIt = knownDeviceById_.constFind(deviceId);
    if (knownDeviceIt != knownDeviceById_.constEnd()) {
        return DeviceCapabilities::deviceSupportsLiveUpdates(knownDeviceIt.value());
    }

    const IndexedDevicePreference preference =
        originalPreferencesByDeviceId_.value(
            deviceId,
            IndexedDevicePreference{ .deviceId = deviceId }
        );

    return DeviceCapabilities::preferenceSupportsLiveUpdates(preference);
}

bool PreferencesDialog::refreshIndexBeforeEnablingLiveUpdatesForDevice(const QString& deviceId) const
{
    if (!deviceTable_) {
        return true;
    }

    for (int row = 0; row < deviceTable_->rowCount(); ++row) {
        const auto* item = deviceTable_->item(row, DeviceEnabledColumn);
        if (item && item->data(DeviceIdRole).toString() == deviceId) {
            return item->data(RefreshIndexBeforeEnablingLiveUpdatesRole).toBool();
        }
    }

    return true;
}

bool PreferencesDialog::shouldShowRefreshIndexBeforeEnablingLiveUpdatesForDevice(const QString& deviceId) const
{
    if (deviceId.isEmpty() || !liveUpdatesSupportedForDevice(deviceId)) {
        return false;
    }

    const IndexedDevicePreference original =
        originalPreferencesByDeviceId_.value(
            deviceId,
            IndexedDevicePreference{ .deviceId = deviceId }
        );

    return original.enabled &&
           !original.liveUpdatesEnabled &&
           liveUpdatesEnabledForDevice(deviceId);
}

void PreferencesDialog::toggleDeviceRowChecked(int row)
{
    if (!deviceTable_ || row < 0 || row >= deviceTable_->rowCount()) {
        return;
    }

    auto* item = deviceTable_->item(row, DeviceEnabledColumn);
    if (!item) {
        return;
    }

    item->setCheckState(
        item->checkState() == Qt::Checked
            ? Qt::Unchecked
            : Qt::Checked
    );

    updateApplyButtonEnabled();
}

QString PreferencesDialog::displayNameForIndexSummary(
        const IndexSummary& summary,
        const QHash<QString, BlockDevice>& knownDeviceById
    ) {
    if (!summary.deviceId.isEmpty()) {
        const auto knownDeviceIt = knownDeviceById.constFind(summary.deviceId);

        if (knownDeviceIt != knownDeviceById.constEnd()) {
            return BlockDeviceDisplayUtils::displayNameForBlockDevice(knownDeviceIt.value());
        }
    }

    const QString label = summary.label.trimmed();
    if (!label.isEmpty()) {
        return label;
    }

    const QString mountPoint = summary.primaryMountPoint.trimmed();
    if (!mountPoint.isEmpty()) {
        if (mountPoint == QStringLiteral("/")) {
            return QStringLiteral("Root filesystem");
        }

        const QStringList parts = mountPoint.split(
            QStringLiteral("/"),
            Qt::SkipEmptyParts
        );

        if (!parts.isEmpty()) {
            return parts.last();
        }

        return mountPoint;
    }

    const QString devNode = summary.devNode.trimmed();
    if (!devNode.isEmpty()) {
        return devNode;
    }

    const QString deviceId = summary.deviceId.trimmed();
    if (!deviceId.isEmpty()) {
        return deviceId;
    }

    return QStringLiteral("Unknown volume");
}

std::vector<SearchFilterPreference> PreferencesDialog::filtersFromTable() const
{
    std::vector<SearchFilterPreference> filters;

    if (!filterTable_) {
        return filters;
    }

    filters.reserve(static_cast<std::size_t>(filterTable_->rowCount()));

    for (int row = 0; row < filterTable_->rowCount(); ++row) {
        const auto* nameItem = filterTable_->item(row, FilterNameColumn);
        const auto* macroItem = filterTable_->item(row, FilterMacroColumn);
        const auto* queryItem = filterTable_->item(row, FilterQueryColumn);

        if (!nameItem || !queryItem) {
            continue;
        }

        SearchFilterPreference filter;
        filter.id = nameItem->data(FilterIdRole).toString().trimmed();

        if (filter.id.isEmpty()) {
            filter.id = QStringLiteral("custom-") + QUuid::createUuid().toString(QUuid::WithoutBraces);
        }

        filter.name = nameItem->text().trimmed();
        filter.macro = SearchFilterUtils::normalizedSearchFilterMacro(macroItem ? macroItem->text() : QString());
        filter.query = SearchFilterUtils::normalizedSearchFilterQuery(queryItem->text());

        filters.push_back(std::move(filter));
    }

    return filters;
}

QList<int> PreferencesDialog::selectedFilterRows() const
{
    QList<int> rows;

    if (!filterTable_ || !filterTable_->selectionModel()) {
        return rows;
    }

    const QModelIndexList selectedRows = filterTable_->selectionModel()->selectedRows();
    rows.reserve(selectedRows.size());

    for (const QModelIndex& index : selectedRows) {
        rows << index.row();
    }

    std::ranges::sort(rows);
    return rows;
}

void PreferencesDialog::updateFilterButtonStates()
{
    const QList<int> rows = selectedFilterRows();
    const bool hasSelection = !rows.isEmpty();
    const int rowCount = filterTable_ ? filterTable_->rowCount() : 0;
    const bool canReorder = hasSelection && rowCount > 1;

    if (duplicateFilterButton_) {
        duplicateFilterButton_->setEnabled(hasSelection);
    }

    if (removeFilterButton_) {
        removeFilterButton_->setEnabled(hasSelection);
    }

    if (moveFilterUpButton_) {
        moveFilterUpButton_->setEnabled(canReorder && rows.first() > 0);
    }

    if (moveFilterDownButton_) {
        moveFilterDownButton_->setEnabled(canReorder && rows.last() < rowCount - 1);
    }
}

void PreferencesDialog::moveSelectedFilters(int direction)
{
    if (!filterTable_ || direction == 0) {
        return;
    }

    QList<int> rows = selectedFilterRows();
    if (rows.isEmpty()) {
        return;
    }

    const int rowCount = filterTable_->rowCount();

    if (direction < 0 && rows.first() <= 0) {
        return;
    }

    if (direction > 0 && rows.last() >= rowCount - 1) {
        return;
    }

    filterTable_->clearSelection();

    if (direction > 0) {
        std::ranges::reverse(rows);
    }

    QList<int> movedRows;
    movedRows.reserve(rows.size());

    for (const int row : rows) {
        const int destinationRow = row + direction;

        QList<QTableWidgetItem*> movedItems;
        movedItems.reserve(FilterColumnCount);

        for (int column = 0; column < FilterColumnCount; ++column) {
            movedItems << filterTable_->takeItem(row, column);
        }

        filterTable_->removeRow(row);
        filterTable_->insertRow(destinationRow);

        for (int column = 0; column < FilterColumnCount; ++column) {
            filterTable_->setItem(destinationRow, column, movedItems.at(column));
        }

        movedRows << destinationRow;
    }

    std::ranges::sort(movedRows);

    if (auto* selectionModel = filterTable_->selectionModel()) {
        const int currentRow = direction < 0 ? movedRows.first() : movedRows.last();
        const QModelIndex currentIndex = filterTable_->model()->index(currentRow, FilterNameColumn);

        selectionModel->setCurrentIndex(currentIndex, QItemSelectionModel::NoUpdate);

        for (const int row : movedRows) {
            const QModelIndex left = filterTable_->model()->index(row, 0);
            const QModelIndex right = filterTable_->model()->index(row, FilterColumnCount - 1);

            selectionModel->select(
                QItemSelection(left, right),
                QItemSelectionModel::Select | QItemSelectionModel::Rows
            );
        }

        filterTable_->scrollTo(currentIndex, QAbstractItemView::EnsureVisible);
    }

    updateFilterButtonStates();
    updateApplyButtonEnabled();
}

QString PreferencesDialog::filterImportIssueSummary(
    const std::vector<SearchFilterUtils::SearchFilterValidationIssue>& issues,
    const std::vector<SearchFilterPreference>& filters
) {
    std::vector<SearchFilterUtils::SearchFilterValidationIssue> sortedIssues = issues;

    std::ranges::sort(
        sortedIssues,
        [](const auto& lhs, const auto& rhs) {
            if (lhs.row != rhs.row) {
                return lhs.row < rhs.row;
            }

            return static_cast<int>(lhs.column) < static_cast<int>(rhs.column);
        }
    );

    QStringList lines;

    for (const SearchFilterUtils::SearchFilterValidationIssue& issue : sortedIssues) {
        QString filterName;

        if (issue.row >= 0 &&
            static_cast<std::size_t>(issue.row) < filters.size()) {
            filterName = filters[static_cast<std::size_t>(issue.row)].name.trimmed();
        }

        if (filterName.isEmpty()) {
            lines << QStringLiteral("- Filter %1: %2")
                .arg(issue.row + 1)
                .arg(issue.message);
        } else {
            lines << QStringLiteral("- Filter %1 (%2): %3")
                .arg(issue.row + 1)
                .arg(filterName)
                .arg(issue.message);
        }
    }

    return lines.join(QLatin1Char('\n'));
}

bool PreferencesDialog::validateImportedFilters(
    std::vector<SearchFilterPreference>& filters,
    QString* errorText
) {
    const std::vector<SearchFilterUtils::SearchFilterValidationIssue> issues =
        SearchFilterUtils::validateAndNormalizeSearchFilters(filters);

    if (issues.empty()) {
        return true;
    }

    if (errorText) {
        *errorText = filterImportIssueSummary(issues, filters);
    }

    return false;
}

QString PreferencesDialog::importedFilterConflictSummary(
    const std::vector<SearchFilterPreference>& existingFilters,
    const std::vector<SearchFilterPreference>& importedFilters
) {
    QHash<QString, QString> existingNameByFoldedName;
    QHash<QString, QString> existingNameByFoldedMacro;

    for (const SearchFilterPreference& filter : existingFilters) {
        const QString name = filter.name.trimmed();
        if (!name.isEmpty()) {
            existingNameByFoldedName.insert(name.toCaseFolded(), name);
        }

        const QString macro = SearchFilterUtils::normalizedSearchFilterMacro(filter.macro);
        if (!macro.isEmpty()) {
            existingNameByFoldedMacro.insert(macro.toCaseFolded(), filter.name.trimmed());
        }
    }

    QStringList lines;

    for (std::size_t i = 0; i < importedFilters.size(); ++i) {
        const SearchFilterPreference& filter = importedFilters[i];
        const int filterNumber = static_cast<int>(i + 1);
        const QString importedName = filter.name.trimmed();
        const QString importedMacro = SearchFilterUtils::normalizedSearchFilterMacro(filter.macro);

        if (!importedName.isEmpty()) {
            const QString existingFilterName =
                existingNameByFoldedName.value(importedName.toCaseFolded());

            if (!existingFilterName.isEmpty()) {
                lines << QStringLiteral(
                    "- Filter %1 (%2): name already exists in your current filters."
                )
                    .arg(filterNumber)
                    .arg(importedName);
            }
        }

        if (!importedMacro.isEmpty()) {
            const QString existingFilterName =
                existingNameByFoldedMacro.value(importedMacro.toCaseFolded());

            if (!existingFilterName.isEmpty()) {
                lines << QStringLiteral(
                    "- Filter %1 (%2): macro \"%3\" is already used by existing filter \"%4\"."
                )
                    .arg(filterNumber)
                    .arg(importedName.isEmpty() ? QStringLiteral("Unnamed") : importedName)
                    .arg(importedMacro)
                    .arg(existingFilterName.isEmpty() ? QStringLiteral("Unnamed") : existingFilterName);
            }
        }
    }

    return lines.join(QLatin1Char('\n'));
}

void PreferencesDialog::exportFilters()
{
    if (!filterTable_) {
        return;
    }

    QString filterError;
    if (!validateFilters(&filterError)) {
        QMessageBox::warning(
            this,
            QStringLiteral("Invalid Filters"),
            QStringLiteral(
                "The filters cannot be exported because they contain validation errors.\n\n%1"
            ).arg(filterError)
        );
        return;
    }

    const QString selectedPath = QFileDialog::getSaveFileName(
        this,
        QStringLiteral("Export Filters"),
        QStringLiteral("kerything-filters.json"),
        QStringLiteral("JSON files (*.json);;All files (*)")
    );

    if (selectedPath.isEmpty()) {
        return;
    }

    const QString path = withJsonSuffix(selectedPath);

    QJsonArray filtersArray;
    for (const SearchFilterPreference& filter : filtersFromTable()) {
        QJsonObject filterObject;
        filterObject.insert(QStringLiteral("name"), filter.name);
        filterObject.insert(QStringLiteral("macro"), filter.macro);
        filterObject.insert(QStringLiteral("query"), filter.query);
        filtersArray.append(filterObject);
    }

    QJsonObject root;
    root.insert(QStringLiteral("version"), SearchFiltersJsonVersion);
    root.insert(QStringLiteral("filters"), filtersArray);

    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
        QMessageBox::warning(
            this,
            QStringLiteral("Export Filters Failed"),
            QStringLiteral("Could not write to %1:\n\n%2")
                .arg(path, file.errorString())
        );
        return;
    }

    const QJsonDocument document(root);
    if (file.write(document.toJson(QJsonDocument::Indented)) < 0) {
        QMessageBox::warning(
            this,
            QStringLiteral("Export Filters Failed"),
            QStringLiteral("Could not write to %1:\n\n%2")
                .arg(path, file.errorString())
        );
        return;
    }

    QMessageBox::information(
        this,
        QStringLiteral("Filters Exported"),
        QStringLiteral("Exported %1 filters to:\n\n%2")
            .arg(filtersArray.size())
            .arg(path)
    );
}

void PreferencesDialog::importFilters()
{
    if (!filterTable_) {
        return;
    }

    const QString path = QFileDialog::getOpenFileName(
        this,
        QStringLiteral("Import Filters"),
        QString(),
        QStringLiteral("JSON files (*.json);;All files (*)")
    );

    if (path.isEmpty()) {
        return;
    }

    QFile file(path);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        QMessageBox::warning(
            this,
            QStringLiteral("Import Filters Failed"),
            QStringLiteral("Could not read %1:\n\n%2")
                .arg(path, file.errorString())
        );
        return;
    }

    const QByteArray bytes = file.read(MaxFilterImportBytes + 1);
    if (bytes.size() > MaxFilterImportBytes) {
        QMessageBox::warning(
            this,
            QStringLiteral("Import Filters Failed"),
            QStringLiteral("The selected file is too large to be a Kerything filters export.")
        );
        return;
    }

    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(bytes, &parseError);

    if (parseError.error != QJsonParseError::NoError) {
        QMessageBox::warning(
            this,
            QStringLiteral("Import Filters Failed"),
            QStringLiteral(
                "The selected file is not valid JSON. No changes have been made.\n\n%1"
            )
                .arg(parseError.errorString())
        );
        return;
    }

    if (!document.isObject()) {
        QMessageBox::warning(
            this,
            QStringLiteral("Import Filters Failed"),
            QStringLiteral(
                "The selected file must contain a JSON object. No changes have been made."
            )
        );
        return;
    }

    const QJsonObject root = document.object();

    const QJsonValue versionValue = root.value(QStringLiteral("version"));
    if (!versionValue.isUndefined()) {
        if (!versionValue.isDouble() ||
            versionValue.toInt(-1) != SearchFiltersJsonVersion) {
            QMessageBox::warning(
                this,
                QStringLiteral("Import Filters Failed"),
                QStringLiteral(
                    "This filters file uses an unsupported format version. No changes have been made.\n\n"
                    "Supported version: %1\n\n"
                    "If this file was exported from a newer version of Kerything, update Kerything and try again."
                ).arg(SearchFiltersJsonVersion)
            );
            return;
        }
    }

    const QJsonValue filtersValue = root.value(QStringLiteral("filters"));
    if (!filtersValue.isArray()) {
        QMessageBox::warning(
            this,
            QStringLiteral("Import Filters Failed"),
            QStringLiteral(
                "The selected file does not contain a \"filters\" array. No changes have been made."
            )
        );
        return;
    }

    const QJsonArray filtersArray = filtersValue.toArray();
    std::vector<SearchFilterPreference> importedFilters;
    importedFilters.reserve(static_cast<std::size_t>(filtersArray.size()));

    QStringList structureErrors;

    for (qsizetype i = 0; i < filtersArray.size(); ++i) {
        const QJsonValue value = filtersArray.at(i);

        if (!value.isObject()) {
            structureErrors << QStringLiteral("- Filter %1 is not an object.").arg(i + 1);
            continue;
        }

        const QJsonObject filterObject = value.toObject();
        const QJsonValue nameValue = filterObject.value(QStringLiteral("name"));
        const QJsonValue macroValue = filterObject.value(QStringLiteral("macro"));
        const QJsonValue queryValue = filterObject.value(QStringLiteral("query"));

        if (!nameValue.isString()) {
            structureErrors << QStringLiteral("- Filter %1 is missing a string \"name\" field.").arg(i + 1);
        }

        if (!macroValue.isUndefined() && !macroValue.isString()) {
            structureErrors << QStringLiteral("- Filter %1 has a non-string \"macro\" field.").arg(i + 1);
        }

        if (!queryValue.isString()) {
            structureErrors << QStringLiteral("- Filter %1 is missing a string \"query\" field.").arg(i + 1);
        }

        if (!nameValue.isString() || !queryValue.isString() ||
            (!macroValue.isUndefined() && !macroValue.isString())) {
            continue;
        }

        importedFilters.push_back(SearchFilterPreference{
            .id = SearchFilterUtils::newCustomSearchFilterId(),
            .name = nameValue.toString(),
            .macro = macroValue.toString(),
            .query = queryValue.toString(),
        });
    }

    if (!structureErrors.isEmpty()) {
        QMessageBox::warning(
            this,
            QStringLiteral("Import Filters Failed"),
            QStringLiteral(
                "The selected file contains invalid filter definitions. No changes have been made.\n\n"
                "Each filter must be an object with string \"name\" and \"query\" fields. "
                "The \"macro\" field is optional, but must be a string when present.\n\n"
                "Edit the JSON file to correct the filter definitions, then try importing it again.\n\n%1"
            )
                .arg(structureErrors.join(QLatin1Char('\n')))
        );
        return;
    }

    QString importValidationError;
    if (!validateImportedFilters(importedFilters, &importValidationError)) {
        QMessageBox::warning(
            this,
            QStringLiteral("Import Filters Failed"),
            QStringLiteral(
                "The imported filters are invalid. No changes have been made.\n\n"
                "Edit the JSON file to correct the filter definitions, then try importing it again.\n\n%1"
            )
                .arg(importValidationError)
        );
        return;
    }

    const qsizetype importedCount = static_cast<qsizetype>(importedFilters.size());

    QMessageBox modeBox(this);
    modeBox.setIcon(QMessageBox::Question);
    modeBox.setWindowTitle(QStringLiteral("Import Filters"));
    modeBox.setText(
        QStringLiteral(
            "The selected file contains %1 filters.\n\n"
            "How would you like to import them?"
        ).arg(importedFilters.size())
    );

    QPushButton* addButton = modeBox.addButton(
        QStringLiteral("Add Imported Filters"),
        QMessageBox::AcceptRole
    );
    QPushButton* replaceButton = modeBox.addButton(
        QStringLiteral("Replace Existing Filters"),
        QMessageBox::DestructiveRole
    );
    modeBox.addButton(QMessageBox::Cancel);
    modeBox.setDefaultButton(addButton);
    modeBox.setEscapeButton(QMessageBox::Cancel);

    modeBox.exec();

    std::vector<SearchFilterPreference> finalFilters;

    if (modeBox.clickedButton() == addButton) {
        const std::vector<SearchFilterPreference> existingFilters = filtersFromTable();
        const QString conflictSummary =
            importedFilterConflictSummary(existingFilters, importedFilters);

        if (!conflictSummary.isEmpty()) {
            QMessageBox::warning(
                this,
                QStringLiteral("Import Filters Failed"),
                QStringLiteral(
                    "The imported filters conflict with your existing filters. No changes have been made.\n\n"
                    "To add these filters, edit the JSON file so each imported filter has a unique name and "
                    "any non-empty macro is unique, or import again and choose Replace Existing Filters.\n\n%1"
                ).arg(conflictSummary)
            );
            return;
        }

        finalFilters = existingFilters;
        finalFilters.insert(
            finalFilters.end(),
            importedFilters.begin(),
            importedFilters.end()
        );
    }
    else if (modeBox.clickedButton() == replaceButton) {
        finalFilters = std::move(importedFilters);
    }
    else {
        return;
    }

    populateFilterTable(finalFilters);
    updateApplyButtonEnabled();
    updateFilterButtonStates();

    QMessageBox::information(
        this,
        QStringLiteral("Filters Imported"),
        QStringLiteral(
            "Imported %1 filters.\n\n"
            "The change has not been saved yet. Click Apply or OK to save it."
        ).arg(importedCount)
    );
}

void PreferencesDialog::clearFilterValidationState() const
{
    if (!filterTable_) {
        return;
    }

    const QSignalBlocker blocker(filterTable_);

    for (int row = 0; row < filterTable_->rowCount(); ++row) {
        for (int column = 0; column < FilterColumnCount; ++column) {
            auto* item = filterTable_->item(row, column);

            if (!item) {
                continue;
            }

            item->setData(Qt::BackgroundRole, QVariant());
            item->setData(Qt::ForegroundRole, QVariant());
            item->setIcon(QIcon());

            if (column == FilterMacroColumn) {
                const QString macro = SearchFilterUtils::normalizedSearchFilterMacro(item->text());
                item->setToolTip(
                    macro.isEmpty()
                        ? QStringLiteral("Optional macro. Example: audio lets you type audio: in the search box.")
                        : QStringLiteral("%1:").arg(macro)
                );
            } else if (column == FilterQueryColumn) {
                item->setToolTip(item->text().trimmed());
            }
        }
    }
}

void PreferencesDialog::markFilterCellInvalid(int row, int column, const QString& message) const
{
    if (!filterTable_ ||
        row < 0 ||
        row >= filterTable_->rowCount() ||
        column < 0 ||
        column >= FilterColumnCount) {
        return;
    }

    const QSignalBlocker blocker(filterTable_);

    auto* item = filterTable_->item(row, column);

    if (!item) {
        item = new QTableWidgetItem();
        filterTable_->setItem(row, column, item);
    }

    const QIcon warningIcon = QIcon::fromTheme(
        QStringLiteral("dialog-warning"),
        QIcon::fromTheme(QStringLiteral("emblem-warning"))
    );

    const QPalette palette = filterTable_->palette();
    const QColor baseColor = palette.color(QPalette::Base);
    const bool darkMode = baseColor.lightness() < 128;

    QColor errorBackground = darkMode
        ? QColor(170, 35, 35)
        : QColor(255, 210, 210);

    QColor errorForeground = darkMode
        ? QColor(255, 235, 235)
        : QColor(110, 0, 0);

    errorBackground.setAlpha(darkMode ? 115 : 190);

    item->setIcon(warningIcon);
    item->setBackground(errorBackground);
    item->setForeground(errorForeground);
    item->setToolTip(message);
}

void PreferencesDialog::focusFilterCell(int row, int column) const
{
    if (!filterTable_ ||
        row < 0 ||
        row >= filterTable_->rowCount() ||
        column < 0 ||
        column >= FilterColumnCount) {
        return;
    }

    filterTable_->setCurrentCell(row, column);
    filterTable_->scrollToItem(
        filterTable_->item(row, column),
        QAbstractItemView::PositionAtCenter
    );
    filterTable_->setFocus();
}

bool PreferencesDialog::hasFilterValidationState() const
{
    if (!filterTable_) {
        return false;
    }

    for (int row = 0; row < filterTable_->rowCount(); ++row) {
        for (int column = 0; column < FilterColumnCount; ++column) {
            const auto* item = filterTable_->item(row, column);

            if (item && !item->icon().isNull()) {
                return true;
            }
        }
    }

    return false;
}

bool PreferencesDialog::validateFilters(QString* errorText, bool focusFirstInvalid)
{
    if (!filterTable_) {
        return true;
    }

    clearFilterValidationState();

    std::vector<SearchFilterPreference> filters;
    filters.reserve(static_cast<std::size_t>(filterTable_->rowCount()));

    for (int row = 0; row < filterTable_->rowCount(); ++row) {
        const auto* nameItem = filterTable_->item(row, FilterNameColumn);
        const auto* macroItem = filterTable_->item(row, FilterMacroColumn);
        const auto* queryItem = filterTable_->item(row, FilterQueryColumn);

        SearchFilterPreference filter;
        filter.id = nameItem ? nameItem->data(FilterIdRole).toString() : QString();
        filter.name = nameItem ? nameItem->text() : QString();
        filter.macro = macroItem ? macroItem->text() : QString();
        filter.query = queryItem ? queryItem->text() : QString();
        filters.push_back(std::move(filter));
    }

    const std::vector<SearchFilterUtils::SearchFilterValidationIssue> issues =
        SearchFilterUtils::validateAndNormalizeSearchFilters(filters);

    {
        const QSignalBlocker blocker(filterTable_);

        for (std::size_t rowIndex = 0; rowIndex < filters.size(); ++rowIndex) {
            const int row = static_cast<int>(rowIndex);
            const SearchFilterPreference& filter = filters[rowIndex];

            if (auto* macroItem = filterTable_->item(row, FilterMacroColumn)) {
                macroItem->setText(filter.macro);
                macroItem->setToolTip(
                    filter.macro.isEmpty()
                        ? QStringLiteral("Optional macro. Example: audio lets you type audio: in the search box.")
                        : QStringLiteral("%1:").arg(filter.macro)
                );
            }

            if (auto* queryItem = filterTable_->item(row, FilterQueryColumn)) {
                queryItem->setText(filter.query);
                queryItem->setToolTip(filter.query);
            }
        }
    }

    if (issues.empty()) {
        return true;
    }

    for (const SearchFilterUtils::SearchFilterValidationIssue& issue : issues) {
        const int column = static_cast<int>(issue.column);
        markFilterCellInvalid(issue.row, column, issue.message);
    }

    const SearchFilterUtils::SearchFilterValidationIssue& firstIssue = issues.front();

    if (focusFirstInvalid) {
        setCurrentPage(PreferencesDialogPage::Filters);
        focusFilterCell(firstIssue.row, static_cast<int>(firstIssue.column));
    }

    if (errorText) {
        *errorText = firstIssue.message;
    }

    return false;
}

bool PreferencesDialog::hasChanges() const
{
    return hasDeviceChanges() ||
           hasFilterChanges() ||
           hasSearchBehaviorChanges() ||
           hasWindowChanges() ||
           hasInterfaceChanges() ||
           hasGeneralChanges();
}

bool PreferencesDialog::hasGeneralChanges() const
{
    bool changed = false;

    if (autoRefreshLiveUpdatesCheckBox_) {
        changed = changed ||
            autoRefreshLiveUpdatesCheckBox_->isChecked() !=
            preferences_.autoRefreshResultsForLiveUpdates();
    }

    return changed;
}

bool PreferencesDialog::hasDeviceChanges() const
{
    if (!deviceTable_) {
        return false;
    }

    for (int row = 0; row < deviceTable_->rowCount(); ++row) {
        const auto* item = deviceTable_->item(row, DeviceEnabledColumn);
        if (!item) {
            continue;
        }

        const QString deviceId = item->data(DeviceIdRole).toString();
        const bool enabled = item->checkState() == Qt::Checked;
        const bool originalEnabled = item->data(InitialEnabledRole).toBool();

        if (enabled != originalEnabled) {
            return true;
        }

        const IndexedDevicePreference original =
            originalPreferencesByDeviceId_.value(deviceId, IndexedDevicePreference{ .deviceId = deviceId });

        const bool unmountedScanningSupported = unmountedScanningSupportedForDevice(deviceId);
        const bool scanWhenUnmounted =
            unmountedScanningSupported && item->data(ScanWhenUnmountedRole).toBool();

        if (scanWhenUnmounted != original.scanWhenUnmounted) {
            return true;
        }

        if (item->data(ShowOfflineResultsRole).toBool() != original.showOfflineResults) {
            return true;
        }

        if (item->data(SaveIndexToDiskRole).toBool() != original.saveIndexToDisk) {
            return true;
        }

        if (item->data(RefreshOnStartupRole).toBool() != original.refreshOnStartup) {
            return true;
        }

        const bool liveUpdatesSupported = liveUpdatesSupportedForDevice(deviceId);
        const bool liveUpdatesEnabled =
            liveUpdatesSupported && item->data(LiveUpdatesEnabledRole).toBool();

        if (liveUpdatesEnabled != original.liveUpdatesEnabled) {
            return true;
        }
    }

    return false;
}

bool PreferencesDialog::hasFilterChanges() const
{
    const std::vector<SearchFilterPreference> current = filtersFromTable();

    if (current.size() != originalSearchFilters_.size()) {
        return true;
    }

    for (std::size_t i = 0; i < current.size(); ++i) {
        if (current[i].id != originalSearchFilters_[i].id ||
            current[i].name != originalSearchFilters_[i].name ||
            current[i].macro != originalSearchFilters_[i].macro ||
            current[i].query != originalSearchFilters_[i].query) {
            return true;
        }
    }

    return false;
}

bool PreferencesDialog::hasWindowChanges() const
{
    bool changed = false;

    if (createNewWindowOnLaunchCheckBox_) {
        changed = changed ||
            createNewWindowOnLaunchCheckBox_->isChecked() !=
            preferences_.createNewWindowOnLaunch();
    }

    if (carryFilterToNewWindowsCheckBox_) {
        changed = changed ||
            carryFilterToNewWindowsCheckBox_->isChecked() !=
            preferences_.carryFilterToNewWindows();
    }

    if (carrySearchOptionsToNewWindowsCheckBox_) {
        changed = changed ||
            carrySearchOptionsToNewWindowsCheckBox_->isChecked() !=
            preferences_.carrySearchOptionsToNewWindows();
    }

    if (carrySearchTextToNewWindowsCheckBox_) {
        changed = changed ||
            carrySearchTextToNewWindowsCheckBox_->isChecked() !=
            preferences_.carrySearchTextToNewWindows();
    }

    if (carryResultSortingToNewWindowsCheckBox_) {
        changed = changed ||
            carryResultSortingToNewWindowsCheckBox_->isChecked() !=
            preferences_.carryResultSortingToNewWindows();
    }

    if (carryWindowSizeAndColumnWidthsToNewWindowsCheckBox_) {
        changed = changed ||
            carryWindowSizeAndColumnWidthsToNewWindowsCheckBox_->isChecked() !=
            preferences_.carryWindowSizeAndColumnWidthsToNewWindows();
    }

    const bool effectiveShowTrayIcon =
        showTrayIconCheckBox_ &&
        (showTrayIconCheckBox_->isChecked() ||
         (closeToTrayCheckBox_ && closeToTrayCheckBox_->isChecked()));

    if (showTrayIconCheckBox_) {
        changed = changed ||
            effectiveShowTrayIcon !=
            preferences_.showTrayIcon();
    }

    if (closeToTrayCheckBox_) {
        changed = changed ||
            closeToTrayCheckBox_->isChecked() !=
            preferences_.closeToTray();
    }

    if (showCloseToTrayNotificationCheckBox_) {
        changed = changed ||
            showCloseToTrayNotificationCheckBox_->isChecked() !=
            preferences_.showCloseToTrayNotification();
    }

    return changed;
}

bool PreferencesDialog::hasInterfaceChanges() const
{
    bool changed = false;

    if (defaultSortColumnComboBox_) {
        changed = changed ||
            defaultSortColumnComboBox_->currentData().toInt() !=
            preferences_.defaultSortColumn();
    }

    if (defaultSortOrderComboBox_) {
        changed = changed ||
            defaultSortOrderComboBox_->currentData().toInt() !=
            static_cast<int>(preferences_.defaultSortOrder());
    }

    if (sortDateDescendingFirstCheckBox_) {
        changed = changed ||
            sortDateDescendingFirstCheckBox_->isChecked() !=
            preferences_.sortDateDescendingFirst();
    }

    if (sortSizeDescendingFirstCheckBox_) {
        changed = changed ||
            sortSizeDescendingFirstCheckBox_->isChecked() !=
            preferences_.sortSizeDescendingFirst();
    }

    if (showInFileManagerOnPathDoubleClickCheckBox_) {
        changed = changed ||
            showInFileManagerOnPathDoubleClickCheckBox_->isChecked() !=
            preferences_.showInFileManagerOnPathDoubleClick();
    }

    if (showHighlightedSearchTermsCheckBox_) {
        changed = changed ||
            showHighlightedSearchTermsCheckBox_->isChecked() !=
            preferences_.showHighlightedSearchTerms();
    }

    if (showSearchTextInWindowTitlesCheckBox_) {
        changed = changed ||
            showSearchTextInWindowTitlesCheckBox_->isChecked() !=
            preferences_.showSearchTextInWindowTitles();
    }

    if (showFiltersDropdownCheckBox_) {
        changed = changed ||
            showFiltersDropdownCheckBox_->isChecked() !=
            preferences_.showFiltersDropdown();
    }

    if (showPreviewPaneCheckBox_) {
        changed = changed ||
            showPreviewPaneCheckBox_->isChecked() !=
            preferences_.showPreviewPane();
    }

    return changed;
}

void PreferencesDialog::updateApplyButtonEnabled()
{
    if (applyButton_) {
        applyButton_->setEnabled(hasChanges());
    }
}

bool PreferencesDialog::applyChanges()
{
    QString filterError;
    if (!validateFilters(&filterError)) {
        QMessageBox::warning(
            this,
            QStringLiteral("Invalid Filters"),
            filterError
        );
        return false;
    }

    updateApplyButtonEnabled();

    const bool autoRefreshChanged =
        autoRefreshLiveUpdatesCheckBox_ &&
        autoRefreshLiveUpdatesCheckBox_->isChecked() !=
        preferences_.autoRefreshResultsForLiveUpdates();

    const bool autoRefreshEnabled =
        autoRefreshLiveUpdatesCheckBox_
            ? autoRefreshLiveUpdatesCheckBox_->isChecked()
            : preferences_.autoRefreshResultsForLiveUpdates();

    const bool filtersChanged = hasFilterChanges();

    if (filtersChanged) {
        preferences_.saveSearchFilters(filtersFromTable());
        originalSearchFilters_ = preferences_.searchFilters();
        populateFilterTable();
    }

    const bool interfaceChanged = hasInterfaceChanges();
    const bool windowChanged = hasWindowChanges();

    if (hasSearchBehaviorChanges()) {
        preferences_.setSearchInteraction(searchInteractionFromWidgets());
        Q_EMIT searchInteractionApplied();
    }

    const bool trayPreferencesChanged =
        (showTrayIconCheckBox_ &&
         (showTrayIconCheckBox_->isChecked() ||
          (closeToTrayCheckBox_ && closeToTrayCheckBox_->isChecked())) !=
         preferences_.showTrayIcon()) ||
        (closeToTrayCheckBox_ &&
         closeToTrayCheckBox_->isChecked() !=
         preferences_.closeToTray());

    const bool trayShowIconEnabled =
        showTrayIconCheckBox_
            ? showTrayIconCheckBox_->isChecked() ||
              (closeToTrayCheckBox_ && closeToTrayCheckBox_->isChecked())
            : preferences_.showTrayIcon();

    const bool trayCloseToTrayEnabled =
        closeToTrayCheckBox_
            ? closeToTrayCheckBox_->isChecked()
            : preferences_.closeToTray();

    const bool searchResultHighlightingChanged =
        showHighlightedSearchTermsCheckBox_ &&
        showHighlightedSearchTermsCheckBox_->isChecked() !=
        preferences_.showHighlightedSearchTerms();

    const bool searchResultHighlightingEnabled =
        showHighlightedSearchTermsCheckBox_
            ? showHighlightedSearchTermsCheckBox_->isChecked()
            : preferences_.showHighlightedSearchTerms();

    const bool showFiltersDropdownChanged =
        showFiltersDropdownCheckBox_ &&
        showFiltersDropdownCheckBox_->isChecked() !=
        preferences_.showFiltersDropdown();

    const bool showFiltersDropdownEnabled =
        showFiltersDropdownCheckBox_
            ? showFiltersDropdownCheckBox_->isChecked()
            : preferences_.showFiltersDropdown();

    const bool showPreviewPaneChanged =
        showPreviewPaneCheckBox_ &&
        showPreviewPaneCheckBox_->isChecked() !=
        preferences_.showPreviewPane();

    const bool showPreviewPaneEnabled =
        showPreviewPaneCheckBox_
            ? showPreviewPaneCheckBox_->isChecked()
            : preferences_.showPreviewPane();

    /*
     * NOTE: The following preferences are only written to in AppController, NOT from here:
     * - Interface - showFiltersDropdown
     * - Interface - showPreviewPane
     * - Advanced - autoRefreshResultsForLiveUpdates
     *
     * This is because these preferences can be changed from the MainWindow OR from the PreferencesDialog,
     * so the AppController is used as a central location to save them. Therefore, we don't want to
     * overwrite them here.
     */

    if (windowChanged) {
        if (createNewWindowOnLaunchCheckBox_) {
            preferences_.setCreateNewWindowOnLaunch(
                createNewWindowOnLaunchCheckBox_->isChecked()
            );
        }

        if (carryFilterToNewWindowsCheckBox_) {
            preferences_.setCarryFilterToNewWindows(
                carryFilterToNewWindowsCheckBox_->isChecked()
            );
        }

        if (carrySearchOptionsToNewWindowsCheckBox_) {
            preferences_.setCarrySearchOptionsToNewWindows(
                carrySearchOptionsToNewWindowsCheckBox_->isChecked()
            );
        }

        if (carrySearchTextToNewWindowsCheckBox_) {
            preferences_.setCarrySearchTextToNewWindows(
                carrySearchTextToNewWindowsCheckBox_->isChecked()
            );
        }

        if (carryResultSortingToNewWindowsCheckBox_) {
            preferences_.setCarryResultSortingToNewWindows(
                carryResultSortingToNewWindowsCheckBox_->isChecked()
            );
        }

        if (carryWindowSizeAndColumnWidthsToNewWindowsCheckBox_) {
            preferences_.setCarryWindowSizeToNewWindows(
                carryWindowSizeAndColumnWidthsToNewWindowsCheckBox_->isChecked()
            );
        }

        if (showTrayIconCheckBox_) {
            preferences_.setShowTrayIcon(trayShowIconEnabled);
        }

        if (closeToTrayCheckBox_) {
            preferences_.setCloseToTray(trayCloseToTrayEnabled);
        }

        if (showCloseToTrayNotificationCheckBox_) {
            preferences_.setShowCloseToTrayNotification(
                showCloseToTrayNotificationCheckBox_->isChecked()
            );
        }
    }

    if (interfaceChanged) {
        if (showSearchTextInWindowTitlesCheckBox_ &&
            showSearchTextInWindowTitlesCheckBox_->isChecked() !=
            preferences_.showSearchTextInWindowTitles()) {
            preferences_.setShowSearchTextInWindowTitles(
                showSearchTextInWindowTitlesCheckBox_->isChecked()
            );
            Q_EMIT windowTitlePreferenceApplied();
        }

        if (defaultSortColumnComboBox_) {
            preferences_.setDefaultSortColumn(
                defaultSortColumnComboBox_->currentData().toInt()
            );
        }

        if (defaultSortOrderComboBox_) {
            const Qt::SortOrder order =
                defaultSortOrderComboBox_->currentData().toInt() ==
                static_cast<int>(Qt::DescendingOrder)
                    ? Qt::DescendingOrder
                    : Qt::AscendingOrder;

            preferences_.setDefaultSortOrder(order);
        }

        if (sortDateDescendingFirstCheckBox_) {
            preferences_.setSortDateDescendingFirst(
                sortDateDescendingFirstCheckBox_->isChecked()
            );
        }

        if (sortSizeDescendingFirstCheckBox_) {
            preferences_.setSortSizeDescendingFirst(
                sortSizeDescendingFirstCheckBox_->isChecked()
            );
        }

        if (showInFileManagerOnPathDoubleClickCheckBox_) {
            preferences_.setShowInFileManagerOnPathDoubleClick(
                showInFileManagerOnPathDoubleClickCheckBox_->isChecked()
            );
        }

        if (showHighlightedSearchTermsCheckBox_) {
            preferences_.setShowHighlightedSearchTerms(
                showHighlightedSearchTermsCheckBox_->isChecked()
            );
        }
    }

    if (!deviceTable_) {
        if (filtersChanged) {
            Q_EMIT searchFiltersApplied();
        }

        if (autoRefreshChanged) {
            Q_EMIT autoRefreshResultsForLiveUpdatesApplied(autoRefreshEnabled);
        }

        if (searchResultHighlightingChanged) {
            Q_EMIT searchResultHighlightingApplied(searchResultHighlightingEnabled);
        }

        if (showFiltersDropdownChanged) {
            Q_EMIT showFiltersDropdownApplied(showFiltersDropdownEnabled);
        }

        if (showPreviewPaneChanged) {
            Q_EMIT showPreviewPaneApplied(showPreviewPaneEnabled);
        }

        if (trayPreferencesChanged) {
            Q_EMIT trayPreferencesApplied(trayShowIconEnabled, trayCloseToTrayEnabled);
        }

        updateApplyButtonEnabled();
        return true;
    }

    QList<DevicePreferenceChange> changes;

    for (int row = 0; row < deviceTable_->rowCount(); ++row) {
        auto* item = deviceTable_->item(row, DeviceEnabledColumn);
        if (!item) {
            continue;
        }

        const QString deviceId = item->data(DeviceIdRole).toString();
        if (deviceId.isEmpty()) {
            continue;
        }

        const auto blockDeviceIt = knownDeviceById_.constFind(deviceId);
        if (blockDeviceIt == knownDeviceById_.constEnd()) {
            continue;
        }

        const bool enabled = item->checkState() == Qt::Checked;

        const IndexedDevicePreference original =
            originalPreferencesByDeviceId_.value(deviceId, IndexedDevicePreference{ .deviceId = deviceId });

        const bool originallyEnabled = original.enabled;
        const bool unmountedScanningSupported = unmountedScanningSupportedForDevice(deviceId);
        const bool scanWhenUnmounted =
            unmountedScanningSupported && item->data(ScanWhenUnmountedRole).toBool();
        const bool showOfflineResults = item->data(ShowOfflineResultsRole).toBool();
        const bool saveIndexToDisk = item->data(SaveIndexToDiskRole).toBool();
        const bool refreshOnStartup = item->data(RefreshOnStartupRole).toBool();
        const bool liveUpdatesSupported = liveUpdatesSupportedForDevice(deviceId);
        const bool liveUpdatesEnabled =
            liveUpdatesSupported && item->data(LiveUpdatesEnabledRole).toBool();
        const bool refreshIndexBeforeEnablingLiveUpdates =
            refreshIndexBeforeEnablingLiveUpdatesForDevice(deviceId);

        const BlockDevice& blockDevice = blockDeviceIt.value();

        IndexedDevicePreference preference =
            preferences_.indexedDevicePreference(deviceId).value_or(IndexedDevicePreference{ .deviceId = deviceId });

        preference.deviceId = blockDevice.deviceId;
        preference.enabled = enabled;
        preference.displayName = BlockDeviceDisplayUtils::displayNameForBlockDevice(blockDevice);
        preference.fsType = blockDevice.fsType;
        preference.uuid = blockDevice.uuid;
        preference.partuuid = blockDevice.partuuid;
        preference.lastKnownDevNode = blockDevice.devNode;
        preference.lastKnownPrimaryMountPoint = blockDevice.primaryMountPoint;
        preference.lastKnownMountPoints = blockDevice.mountPoints;
        preference.lastSeenAt = QDateTime::currentDateTimeUtc();
        preference.scanWhenUnmounted = scanWhenUnmounted;
        preference.showOfflineResults = showOfflineResults;
        preference.liveUpdatesEnabled = liveUpdatesEnabled;
        preference.saveIndexToDisk = saveIndexToDisk;
        preference.refreshOnStartup = refreshOnStartup;

        preferences_.saveIndexedDevicePreference(preference);

        if (enabled != original.enabled ||
            scanWhenUnmounted != original.scanWhenUnmounted ||
            showOfflineResults != original.showOfflineResults ||
            liveUpdatesEnabled != original.liveUpdatesEnabled ||
            saveIndexToDisk != original.saveIndexToDisk ||
            refreshOnStartup != original.refreshOnStartup) {
            changes.append(DevicePreferenceChange{
                .deviceId = deviceId,
                .wasEnabled = originallyEnabled,
                .enabled = enabled,
                .wasScanWhenUnmounted = original.scanWhenUnmounted,
                .scanWhenUnmounted = scanWhenUnmounted,
                .wasShowOfflineResults = original.showOfflineResults,
                .showOfflineResults = showOfflineResults,
                .wasLiveUpdatesEnabled = original.liveUpdatesEnabled,
                .liveUpdatesEnabled = liveUpdatesEnabled,
                .refreshIndexBeforeEnablingLiveUpdates = refreshIndexBeforeEnablingLiveUpdates,
                .wasSaveIndexToDisk = original.saveIndexToDisk,
                .saveIndexToDisk = saveIndexToDisk,
                .wasRefreshOnStartup = original.refreshOnStartup,
                .refreshOnStartup = refreshOnStartup,
            });
        }

        item->setData(InitialEnabledRole, enabled);
        item->setData(ScanWhenUnmountedRole, scanWhenUnmounted);
        item->setData(ShowOfflineResultsRole, showOfflineResults);
        item->setData(LiveUpdatesEnabledRole, liveUpdatesEnabled);
        item->setData(SaveIndexToDiskRole, saveIndexToDisk);
        item->setData(RefreshOnStartupRole, refreshOnStartup);
        item->setData(RefreshIndexBeforeEnablingLiveUpdatesRole, true);
    }

    originalPreferencesByDeviceId_.clear();
    for (const IndexedDevicePreference& preference : preferences_.indexedDevicePreferences()) {
        if (!preference.deviceId.isEmpty()) {
            originalPreferencesByDeviceId_.insert(preference.deviceId, preference);
        }
    }

    updateApplyButtonEnabled();

    if (filtersChanged) {
        Q_EMIT searchFiltersApplied();
    }

    if (!changes.isEmpty()) {
        Q_EMIT preferencesApplied(changes);
    }

    if (autoRefreshChanged) {
        Q_EMIT autoRefreshResultsForLiveUpdatesApplied(autoRefreshEnabled);
    }

    if (searchResultHighlightingChanged) {
        Q_EMIT searchResultHighlightingApplied(searchResultHighlightingEnabled);
    }

    if (showFiltersDropdownChanged) {
        Q_EMIT showFiltersDropdownApplied(showFiltersDropdownEnabled);
    }

    if (showPreviewPaneChanged) {
        Q_EMIT showPreviewPaneApplied(showPreviewPaneEnabled);
    }

    if (trayPreferencesChanged) {
        Q_EMIT trayPreferencesApplied(trayShowIconEnabled, trayCloseToTrayEnabled);
    }

    return true;
}