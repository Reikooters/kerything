// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026  Reikooters <https://github.com/Reikooters>

#ifndef KERYTHING_PREFERENCES_H
#define KERYTHING_PREFERENCES_H

#include <QDateTime>
#include <QHash>
#include <QSettings>
#include <QString>
#include <QStringList>
#include <Qt>
#include <vector>

#include "BlockDevice.h"

struct IndexedDevicePreference {
    QString deviceId;
    bool enabled = false;

    QString displayName;
    QString fsType;
    QString uuid;
    QString partuuid;
    QString lastKnownDevNode;
    QString lastKnownPrimaryMountPoint;
    QStringList lastKnownMountPoints;

    bool scanWhenUnmounted = true;
    bool showOfflineResults = true;
    bool liveUpdatesEnabled = true;
    bool saveIndexToDisk = true;
    bool refreshOnStartup = true;

    QDateTime lastSeenAt;
    QDateTime lastIndexedAt;
};

struct SearchFilterPreference {
    QString id;
    QString name;
    QString macro;
    QString query;
};

struct SearchInteractionPreferences {
    bool debounceEnabled = false;
    int debounceDelayMs = 500;
    bool debounceShortQueriesOnly = true;
    int immediateSearchMinCharacters = 3;
    bool showEmptyQueryResults = true;

    bool operator==(const SearchInteractionPreferences&) const = default;
};

class Preferences final {
public:
    Preferences();

    // General
    [[nodiscard]] bool autoRefreshResultsForLiveUpdates() const;
    void setAutoRefreshResultsForLiveUpdates(bool enabled);

    // Windows
    [[nodiscard]] bool createNewWindowOnLaunch() const;
    void setCreateNewWindowOnLaunch(bool enabled);
    [[nodiscard]] bool carryFilterToNewWindows() const;
    void setCarryFilterToNewWindows(bool enabled);
    [[nodiscard]] bool carrySearchOptionsToNewWindows() const;
    void setCarrySearchOptionsToNewWindows(bool enabled);
    [[nodiscard]] bool carrySearchTextToNewWindows() const;
    void setCarrySearchTextToNewWindows(bool enabled);
    [[nodiscard]] bool carryResultSortingToNewWindows() const;
    void setCarryResultSortingToNewWindows(bool enabled);
    [[nodiscard]] bool carryWindowSizeAndColumnWidthsToNewWindows() const;
    void setCarryWindowSizeToNewWindows(bool enabled);
    [[nodiscard]] bool showTrayIcon() const;
    void setShowTrayIcon(bool enabled);
    [[nodiscard]] bool closeToTray() const;
    void setCloseToTray(bool enabled);
    [[nodiscard]] bool showCloseToTrayNotification() const;
    void setShowCloseToTrayNotification(bool enabled);

    // Interface
    [[nodiscard]] bool showSearchTextInWindowTitles() const;
    void setShowSearchTextInWindowTitles(bool enabled);
    [[nodiscard]] bool showFiltersDropdown() const;
    void setShowFiltersDropdown(bool enabled);
    [[nodiscard]] bool showPreviewPane() const;
    void setShowPreviewPane(bool enabled);
    [[nodiscard]] bool showInFileManagerOnPathDoubleClick() const;
    void setShowInFileManagerOnPathDoubleClick(bool enabled);
    [[nodiscard]] bool showHighlightedSearchTerms() const;
    void setShowHighlightedSearchTerms(bool enabled);

    // Sorting
    [[nodiscard]] int defaultSortColumn() const;
    void setDefaultSortColumn(int column);
    [[nodiscard]] Qt::SortOrder defaultSortOrder() const;
    void setDefaultSortOrder(Qt::SortOrder order);
    [[nodiscard]] bool sortDateDescendingFirst() const;
    void setSortDateDescendingFirst(bool enabled);
    [[nodiscard]] bool sortSizeDescendingFirst() const;
    void setSortSizeDescendingFirst(bool enabled);

    // Devices
    [[nodiscard]] bool hasAnyIndexedDevicePreferences() const;
    [[nodiscard]] bool isDeviceEnabled(const QString& deviceId) const;
    [[nodiscard]] std::vector<IndexedDevicePreference> indexedDevicePreferences() const;
    [[nodiscard]] std::optional<IndexedDevicePreference> indexedDevicePreference(const QString& deviceId) const;
    [[nodiscard]] bool initialDeviceSelectionCompleted() const;
    void setInitialDeviceSelectionCompleted(bool completed);

    void setDeviceEnabled(const BlockDevice& blockDevice, bool enabled);
    void saveIndexedDevicePreference(const IndexedDevicePreference& preference);
    void updateKnownDevices(const std::vector<BlockDevice>& blockDevices);
    void markDeviceIndexed(const QString& deviceId);

    // Filters
    [[nodiscard]] std::vector<SearchFilterPreference> searchFilters() const;
    void saveSearchFilters(const std::vector<SearchFilterPreference>& filters);
    void restoreDefaultSearchFilters();
    static std::vector<SearchFilterPreference> defaultSearchFilters();

    // Search Behavior
    [[nodiscard]] SearchInteractionPreferences searchInteraction() const;
    void setSearchInteraction(SearchInteractionPreferences preference);

private:
    // Devices
    static QString displayNameForBlockDevice(const BlockDevice& blockDevice);
    static QString devicePreferenceKey(const QString& deviceId, const QString& key);

    [[nodiscard]] QStringList deviceIds() const;
    void setDeviceIds(const QStringList& ids);

    [[nodiscard]] IndexedDevicePreference loadDevicePreference(const QString& deviceId) const;
    void saveDevicePreference(const IndexedDevicePreference& preference);

    // Filters
    static QString searchFilterKey(const QString& filterId, const QString& key);

    void ensureDefaultSearchFilters();
    void migrateDefaultSearchFilters();

    QSettings settings_;
};

#endif // KERYTHING_PREFERENCES_H