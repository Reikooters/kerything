// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026  Reikooters <https://github.com/Reikooters>

#include "AppController.h"

#include <algorithm>
#include <iostream>
#include <sys/stat.h>
#include <QApplication>
#include <QAction>
#include <QDialog>
#include <QDialogButtonBox>
#include <QIcon>
#include <QLabel>
#include <QLocale>
#include <QMenu>
#include <QPointer>
#include <QProgressBar>
#include <QPushButton>
#include <QSystemTrayIcon>
#include <QTimer>
#include <QWidget>
#include <QVBoxLayout>
#include <QtConcurrent/QtConcurrentRun>

#include "BlockDeviceDisplayUtils.h"
#include "DaemonClient.h"
#include "DeviceCapabilities.h"
#include "DevicePickerDialog.h"
#include "FileRecord.h"
#include "LiveUpdateEvent.h"
#include "MainWindow.h"
#include "PreferencesDialog.h"
#include "SingleInstanceServer.h"

namespace {
    struct LiveUpdateBatchSummary {
        qsizetype created = 0;
        qsizetype deleted = 0;
        qsizetype movedFrom = 0;
        qsizetype movedTo = 0;
        qsizetype metadataChanged = 0;
        qsizetype selfDeletedOrMoved = 0;
        qsizetype unknown = 0;
    };

    LiveUpdateBatchSummary summarizeLiveUpdateBatch(const std::vector<LiveUpdateEvent>& events)
    {
        LiveUpdateBatchSummary summary;

        for (const LiveUpdateEvent& event : events) {
            const NormalizedLiveUpdateEvent normalized = normalizeLiveUpdateEvent(event);

            switch (normalized.kind) {
                case NormalizedLiveUpdateKind::Created:
                    ++summary.created;
                    break;
                case NormalizedLiveUpdateKind::Deleted:
                    ++summary.deleted;
                    break;
                case NormalizedLiveUpdateKind::MovedFrom:
                    ++summary.movedFrom;
                    break;
                case NormalizedLiveUpdateKind::MovedTo:
                    ++summary.movedTo;
                    break;
                case NormalizedLiveUpdateKind::MetadataChanged:
                    ++summary.metadataChanged;
                    break;
                case NormalizedLiveUpdateKind::SelfDeletedOrMoved:
                    ++summary.selfDeletedOrMoved;
                    break;
                case NormalizedLiveUpdateKind::Unknown:
                default:
                    ++summary.unknown;
                    break;
            }
        }

        return summary;
    }
}

AppController::AppController(QApplication& app, QObject* parent)
    : QObject(parent),
      app_(app) {
    // Create the IPC/single-instance manager and make this controller its parent
    // so Qt cleans it up automatically with the controller.
    instanceServer_ = new SingleInstanceServer(QStringLiteral("kerything.single_instance_server"), this);

    // Debounce/rate-limit live update refreshes to avoid excessive full
    // search/sort refreshes when a busy filesystem such as "/" is watched.
    //
    // This is intentionally a leading-edge throttle rather than a pure
    // trailing-edge debounce: on a continuously busy OS drive, a pure debounce
    // could postpone visible live updates forever.
    liveUpdateRefreshTimer_.setSingleShot(true);
    liveUpdateRefreshTimer_.setInterval(1000);
    connect(&liveUpdateRefreshTimer_, &QTimer::timeout,
            this, &AppController::requestRefreshAllWindows);

    // Metadata-only live updates do not affect filename search membership.
    // They only need existing visible rows to refresh their displayed metadata
    // unless a window is currently sorted by size/date.
    liveMetadataRefreshTimer_.setSingleShot(true);
    liveMetadataRefreshTimer_.setInterval(1000);
    connect(&liveMetadataRefreshTimer_, &QTimer::timeout,
                this, &AppController::requestLiveMetadataRefreshAllWindows);

    // Set a timer to save indexes when there have been no live updates for a while.
    dirtyIndexSaveQuietTimer_.setSingleShot(true);
    dirtyIndexSaveQuietTimer_.setInterval(60'000);
    connect(&dirtyIndexSaveQuietTimer_, &QTimer::timeout,
            this, &AppController::saveDirtyIndexesNow);

    // Set a timer to ensure indexes are always eventually saved, even when there
    // have been continuous live updates.
    dirtyIndexSaveMaxTimer_.setSingleShot(true);
    dirtyIndexSaveMaxTimer_.setInterval(10 * 60'000);
    connect(&dirtyIndexSaveMaxTimer_, &QTimer::timeout,
            this, &AppController::saveDirtyIndexesNow);

    // Coalesce routine live-update summary refreshes for an open PreferencesDialog.
    preferencesDialogRefreshTimer_.setSingleShot(true);
    preferencesDialogRefreshTimer_.setInterval(1000);
    connect(&preferencesDialogRefreshTimer_, &QTimer::timeout,
            this, &AppController::updateOpenPreferencesDialog);

    // When another launch asks the primary instance to open a window, route that
    // request into application logic here.
    connect(instanceServer_, &SingleInstanceServer::requestOpenWindow,
            this, &AppController::onPrimaryRequestedOpenWindow);

    // Generic command hook for future extension of additional application features.
    connect(instanceServer_, &SingleInstanceServer::requestCommand,
            this, &AppController::onPrimaryRequestedCommand);
}

/**
 * Starts the main application controller.
 *
 * This function initializes and manages the main components of the application, handling interactions
 * with the primary instance, creating services, and establishing connections for UI and backend updates.
 *
 * @return True if the application starts successfully, otherwise false if it's intended to exit due to
 *         being a secondary instance or other issues.
 *
 * Behavior:
 * - If the current process is not the primary instance, it tries to notify the primary instance. If
 *   successful, the function exits with false. If the notification fails, the process attempts to
 *   become the primary instance.
 * - Initializes the `IndexController` for managing device indexing and file-related operations.
 * - Establishes connections with `IndexController` to handle device removal and refresh the UI.
 * - Initializes the `DaemonClient` for handling backend operations and connects signals for:
 *     - Backend availability/unavailability updates.
 *     - Backend readiness and known device requests.
 *     - File scan initiation, progress, and completion events.
 * - Handles scan lifecycle events:
 *     - Tracks scan progress and updates the UI with status messages.
 *     - Logs file record and string pool data chunks received from the backend.
 *     - On scan completion, performs post-scan operations such as building indexes, updating preferences,
 *       and marking devices as indexed.
 *
 * Notes:
 * - UI refresh methods (`requestRefreshAllWindows`, `requestWindowStatusMessage`) are invoked to update
 *   visual components.
 * - Multiple connections and lambda functions are used to organize responses to backend signals for
 *   processing and indexing devices, as well as resolving scanning operations.
 * - Temporary demo code and sample request payloads are commented out but illustrate intended use cases
 *   for scanning devices.
 */
bool AppController::start() {
    // If this process is not primary, try to notify the primary instance and exit.
    if (!instanceServer_->isPrimary()) {
        if (instanceServer_->notifyPrimary()) {
            return false;
        }

        // If the primary instance cannot be reached, fall back to becoming primary.
    }

    // Setup tray icon
    setupTrayIcon();

    // Create index controller
    indexController_ = new IndexController(this);
    indexPersistenceManager_ = new IndexPersistenceManager(this);

    const QPointer<IndexPersistenceManager> persistenceManager = indexPersistenceManager_;

    indexController_->setSavedIndexInfoProvider([persistenceManager](const QString& deviceId) {
        if (!persistenceManager) {
            return IndexController::SavedIndexInfo{};
        }

        const IndexPersistenceManager::SavedIndexInfo savedInfo =
            persistenceManager->savedIndexInfo(deviceId);

        return IndexController::SavedIndexInfo{
            .available = savedInfo.available,
            .sizeBytes = savedInfo.sizeBytes,
            .modifiedAt = savedInfo.modifiedAt,
        };
    });

    loadSavedIndexes();

    connect(indexController_, &IndexController::deviceRemoved,
        this, [this](quint64 indexId) {
            Q_UNUSED(indexId);
            trimSortScratchAllWindows();
            updateOpenPreferencesDialog();
            Q_EMIT indexesChanged();
            requestRefreshAllWindows();
        });

    // Start the daemon client
    daemonClient_ = new DaemonClient(this, this);

    connect(daemonClient_, &DaemonClient::daemonAvailable,
            this, [this]() {
                // Update UI: daemon is connected, waiting for "ready" signal
                requestRefreshAllWindows();
            });

    connect(daemonClient_, &DaemonClient::daemonReady,
            this, [this]() {
                syncLiveUpdateDevices();

                // Update UI: daemon is ready
                requestRefreshAllWindows();
            });

    connect(daemonClient_, &DaemonClient::daemonUnavailable,
            this, [this]() {
                for (const QString& deviceId : liveUpdateIndexedDeviceIds_) {
                    markIndexLiveUpdatesNotContinuous(
                        deviceId,
                        IndexStaleReason::DaemonDisconnected
                    );
                }

                // Any in-flight daemon requests are no longer valid after disconnect.
                for (const quint32 requestId : scanRequestDeviceIds_.keys()) {
                    indexController_->removeDeviceByRequestId(requestId);
                }

                scanRequestDeviceIds_.clear();
                activeScanDeviceIds_.clear();
                manualRefreshKnownDeviceRequestIds_.clear();

                trimSortScratchAllWindows();

                // Update UI: backend not available
                requestRefreshAllWindows();
            });

    connect(daemonClient_, &DaemonClient::connectedChanged,
            this, [this](bool connected) {
                // Use this for a status bar / indicator
                requestRefreshAllWindows();
            });

    connect(daemonClient_, &DaemonClient::scanStarted,
            this, [this](
                quint32 requestId,
                const QString& deviceId,
                const QString& devNode,
                const QString& fsType,
                const QString& label,
                const QStringList& mountPoints,
                const QString& primaryMountPoint
            ) {
                const bool deviceIdMatches = validateScanDeviceId(requestId, deviceId, "scanStarted");

#ifdef KERYTHING_ENABLE_LOGGING
                if (!deviceIdMatches) {
                    std::cerr << "GUI: continuing scanStarted handling despite deviceId mismatch requestId="
                              << requestId
                              << "\n";
                }

                std::cout << "GUI: scan started requestId=" << requestId
                          << " deviceId=" << deviceId.toStdString()
                          << " devNode=" << devNode.toStdString()
                          << " fsType=" << fsType.toStdString()
                          << " label=" << label.toStdString()
                          << " primaryMountPoint=" << primaryMountPoint.toStdString()
                          << "\n";
#endif

                std::vector<BlockDeviceMountInfo> mounts;
                if (const std::optional<BlockDevice> blockDevice = knownDeviceById(deviceId)) {
                    mounts = blockDevice->mounts;
                }

                indexController_->addDevice(
                    deviceId,
                    devNode,
                    fsType,
                    label,
                    mountPoints,
                    primaryMountPoint,
                    mounts,
                    requestId
                );

                updateOpenPreferencesDialog();
                Q_EMIT indexesChanged();

                const auto preference = preferences_.indexedDevicePreference(deviceId);
                indexController_->updateDeviceRuntimeStateByDeviceId(
                    deviceId,
                    !mountPoints.isEmpty(),
                    !preference || preference->showOfflineResults,
                    mountPoints,
                    primaryMountPoint,
                    mounts
                );

                requestRefreshAllWindows();
            });

    connect(daemonClient_, &DaemonClient::scanProgress,
            this, [this](quint32 requestId, const Protocol::ScanProgress& progress) {
#ifdef KERYTHING_ENABLE_LOGGING
                std::cout << "GUI: scan progress requestId=" << requestId
                          << " phase=" << progress.phase.toStdString()
                          << " processed=" << progress.processed
                          << " total=" << progress.total
                          << " unit=" << progress.unit.toStdString()
                          << "\n";
#endif

                const QString deviceId = scanRequestDeviceIds_.value(requestId);
                QString deviceText = QStringLiteral("device");

                if (const std::optional<BlockDevice> blockDevice = knownDeviceById(deviceId)) {
                    const QString primaryMountPoint = blockDevice->primaryMountPoint.trimmed();
                    const QString label = blockDevice->label.trimmed();
                    const QString devNode = blockDevice->devNode.trimmed();

                    if (blockDevice->mounted && !primaryMountPoint.isEmpty()) {
                        deviceText = primaryMountPoint;
                    }
                    else if (!label.isEmpty()) {
                        deviceText = label;
                    }
                    else if (!devNode.isEmpty()) {
                        deviceText = devNode;
                    }
                    else if (!deviceId.isEmpty()) {
                        deviceText = deviceId;
                    }
                }
                else if (!deviceId.isEmpty()) {
                    deviceText = deviceId;
                }

                const QLocale locale;

                const QString phaseText = progress.phase.trimmed().isEmpty()
                    ? QStringLiteral("Indexing")
                    : progress.phase.trimmed();

                const QString unitText = progress.unit.trimmed().isEmpty()
                    ? QStringLiteral("items")
                    : progress.unit.trimmed();

                QString message;
                int timeoutMs = 0;

                if (progress.total > 0) {
                    const quint64 clampedProcessed = std::min(progress.processed, progress.total);

                    // Calculate percentage progress with rounding.
                    const quint64 pct64 = (clampedProcessed * 100 + progress.total / 2) / progress.total;
                    const quint8 pct = static_cast<quint8>(std::min<quint64>(pct64, 100));

                    message = QStringLiteral("%1 %2: %3 of %4 %5 (%6%)")
                        .arg(phaseText)
                        .arg(deviceText)
                        .arg(locale.toString(static_cast<qulonglong>(clampedProcessed)))
                        .arg(locale.toString(static_cast<qulonglong>(progress.total)))
                        .arg(unitText)
                        .arg(pct);

                    timeoutMs = clampedProcessed < progress.total ? 0 : 3000;
                }
                else {
                    message = QStringLiteral("%1 %2: %3 %4")
                        .arg(phaseText)
                        .arg(deviceText)
                        .arg(locale.toString(static_cast<qulonglong>(progress.processed)))
                        .arg(unitText);

                    timeoutMs = progress.processed > 0 ? 3000 : 0;
                }

                requestWindowStatusMessage(message, timeoutMs);
            });

    connect(daemonClient_, &DaemonClient::scanFileRecordChunkReceived,
            this, [this](quint32 requestId, const std::vector<FileRecord>& chunk) {
#ifdef KERYTHING_ENABLE_LOGGING
                std::cout << "GUI: received scan file record chunk requestId=" << requestId
                          << " size=" << chunk.size() << "\n";
#endif

                indexController_->appendDeviceFileRecordsByRequestId(requestId, chunk);

                // requestRefreshAllWindows();
            });

    connect(daemonClient_, &DaemonClient::scanFileRecordNamespaceChunkReceived,
            this, [this](quint32 requestId, const std::vector<FileRecordNamespace>& chunk) {
#ifdef KERYTHING_ENABLE_LOGGING
                std::cout << "GUI: received scan file record namespace chunk requestId=" << requestId
                          << " size=" << chunk.size() << "\n";
#endif

                indexController_->appendDeviceFileRecordNamespacesByRequestId(requestId, chunk);
            });

    connect(daemonClient_, &DaemonClient::scanStringPoolChunkReceived,
            this, [this](quint32 requestId, const QByteArray& chunk) {
#ifdef KERYTHING_ENABLE_LOGGING
                std::cout << "GUI: received scan string pool chunk requestId=" << requestId
                          << " size=" << chunk.size() << "\n";
#endif

                indexController_->appendDeviceStringPoolByRequestId(
                    requestId,
                    QByteArrayView(chunk)
                );

                // requestRefreshAllWindows();
            });

    connect(daemonClient_, &DaemonClient::scanCompleted,
            this, [this](quint32 requestId, const QString& deviceId, const QString& devNode, const QString& fsType) {
                const bool deviceIdMatches = validateScanDeviceId(requestId, deviceId, "scanCompleted");

#ifdef KERYTHING_ENABLE_LOGGING
                std::cout << "GUI: scan completed successfully requestId=" << requestId
                          << " deviceId=" << deviceId.toStdString()
                          << " devNode=" << devNode.toStdString()
                          << " fsType=" << fsType.toStdString()
                          << "\n";
#endif

                // Validate scan sidecars
                QString sidecarError;
                if (!indexController_->validateScanSidecarsByRequestId(requestId, &sidecarError)) {
                    std::cerr << "GUI: scan sidecar validation failed requestId="
                              << requestId
                              << " deviceId=" << deviceId.toStdString()
                              << " error=" << sidecarError.toStdString()
                              << "\n";

                    takeTrackedScanDeviceId(requestId, deviceId);
                    indexController_->removeDeviceByRequestId(requestId);
                    requestRefreshAllWindows();
                    return;
                }

                // Build lowercase string pool
                indexController_->buildLowercaseStringPoolByRequestId(requestId);

                // Sort by name ascending
                indexController_->sortByNameAscendingParallelByRequestId(requestId);

                // Resolve parent pointers
                indexController_->resolveParentPointersByRequestId(requestId);

                // Build trigram index
                indexController_->buildTrigramIndexParallelByRequestId(requestId);

                // Build bigram index
                indexController_->buildBigramIndexParallelByRequestId(requestId);

                // Build extension index
                indexController_->buildExtensionIndexByRequestId(requestId);

                // Mark ready
                indexController_->setReadyState(requestId, true);

                // Mark device indexed in preferences so we persist the lastIndexedAt
                if (deviceIdMatches) {
                    preferences_.markDeviceIndexed(deviceId);
                    addLiveUpdateIndexedDevice(deviceId);

                    if (!liveUpdatesEnabledForDevice(deviceId)) {
                        markIndexLiveUpdatesNotContinuous(
                            deviceId,
                            IndexStaleReason::LiveUpdatesDisabled
                        );
                    }
                }

                // Update indexed device runtime state again after scan completion,
                // to help keep state consistent if preferences changed during the scan
                if (const std::optional<BlockDevice> blockDevice = knownDeviceById(deviceId)) {
                    updateIndexedDeviceRuntimeState(*blockDevice);
                }

                takeTrackedScanDeviceId(requestId, deviceId);

                // Clean up the requestId as the scan has completed successfully
                indexController_->removeRequestId(requestId);

                if (deviceIdMatches) {
                    markIndexDirtyForDevice(deviceId);
                    saveDirtyIndexesNow();
                }

                updateOpenPreferencesDialog();
                Q_EMIT indexesChanged();

                requestRefreshAllWindows();
            });

    connect(daemonClient_, &DaemonClient::scanCancelled,
            this, [this](quint32 requestId, const QString& deviceId) {
                const bool deviceIdMatches = validateScanDeviceId(requestId, deviceId, "scanCancelled");

                if (!deviceIdMatches) {
                    std::cerr << "GUI: continuing scanCancelled cleanup despite deviceId mismatch requestId="
                              << requestId
                              << "\n";
                }

                takeTrackedScanDeviceId(requestId, deviceId);

                // Clean up the requestId and any device associated with it,
                // as the scan was cancelled.
                indexController_->removeDeviceByRequestId(requestId);

                requestRefreshAllWindows();
            });

    connect(daemonClient_, &DaemonClient::scanFailed,
            this, [this](quint32 requestId, const QString& errorText) {
                const QString deviceId = takeTrackedScanDeviceId(requestId);

                std::cerr << "GUI: scan failed requestId=" << requestId
                          << " deviceId=" << deviceId.toStdString()
                          << " " << errorText.toStdString()
                          << "\n";

                // Clean up the requestId and any device associated with it,
                // as the scan failed.
                indexController_->removeDeviceByRequestId(requestId);

                requestRefreshAllWindows();
            });

    connect(daemonClient_, &DaemonClient::knownDevices,
            this, [this](quint32 requestId, const std::vector<BlockDevice>& blockDevices) {
#ifdef KERYTHING_ENABLE_LOGGING
                std::cout << "GUI: received known devices requestId=" << requestId
                              << " size=" << blockDevices.size() << "\n";
#endif

                handleKnownDevicesUpdated(requestId, blockDevices);
            });

    connect(daemonClient_, &DaemonClient::liveUpdateBatchReceived,
            this, [this](
                const QString& deviceId,
                const QString& mountPoint,
                const std::vector<LiveUpdateEvent>& events
            ) {
#ifdef KERYTHING_ENABLE_LOGGING
                const LiveUpdateBatchSummary summary = summarizeLiveUpdateBatch(events);

                std::cout << "GUI: live update batch received"
                          << " deviceId=" << deviceId.toStdString()
                          << " mountPoint=" << mountPoint.toStdString()
                          << " count=" << events.size()
                          << " created=" << summary.created
                          << " deleted=" << summary.deleted
                          << " movedFrom=" << summary.movedFrom
                          << " movedTo=" << summary.movedTo
                          << " metadataChanged=" << summary.metadataChanged
                          << " selfDeletedOrMoved=" << summary.selfDeletedOrMoved
                          << " unknown=" << summary.unknown
                          << "\n";

                qsizetype logged = 0;
                for (const LiveUpdateEvent& event : events) {
                    if (logged >= 5) {
                        break;
                    }

                    const NormalizedLiveUpdateEvent normalized = normalizeLiveUpdateEvent(event);

                    std::cout << "  normalized kind="
                              << normalizedLiveUpdateKindToString(normalized.kind).toStdString()
                              << " name=" << normalized.name.toStdString()
                              << " fsid="
                              << QString::fromLatin1(normalized.fsid.toHex()).toStdString()
                              << " parentHandle="
                              << QString::fromLatin1(normalized.parentHandle.toHex()).toStdString()
                              << " objectHandle="
                              << QString::fromLatin1(normalized.objectHandle.toHex()).toStdString()
                              << "\n";

                    ++logged;
                }
#endif
                Q_UNUSED(deviceId);
                Q_UNUSED(mountPoint);
                Q_UNUSED(events);
            });

    connect(daemonClient_, &DaemonClient::liveUpdateStatusChanged,
            this, [this](
                const QString& deviceId,
                LiveUpdateStatus status,
                const QString& reason
            ) {
#ifdef KERYTHING_ENABLE_LOGGING
                std::cout << "GUI: live update status changed"
                          << " deviceId=" << deviceId.toStdString()
                          << " status=" << liveUpdateStatusToString(status).toStdString()
                          << " reason=" << reason.toStdString()
                          << "\n";
#endif

                QString deviceText = deviceId;
                if (const std::optional<BlockDevice> blockDevice = knownDeviceById(deviceId)) {
                    if (blockDevice->mounted && !blockDevice->primaryMountPoint.isEmpty()) {
                        deviceText = blockDevice->primaryMountPoint;
                    }
                    else if (!blockDevice->label.isEmpty()) {
                        deviceText = blockDevice->label;
                    }
                    else if (!blockDevice->devNode.isEmpty()) {
                        deviceText = blockDevice->devNode;
                    }
                }

                switch (status) {
                    case LiveUpdateStatus::Watching:
                        requestWindowStatusMessage(
                            QStringLiteral("Live updates active for %1").arg(deviceText),
                            3000
                        );
                        break;

                    case LiveUpdateStatus::NotWatching:
                        requestWindowStatusMessage(
                            QStringLiteral("Live updates stopped for %1").arg(deviceText),
                            5000
                        );
                        break;

                    case LiveUpdateStatus::StaleNeedsRescan:
                        if (indexController_) {
                            markLiveUpdateFailure(deviceId);
                        }

                        requestWindowStatusMessage(
                            QStringLiteral("Index may be stale for %1: %2")
                                .arg(deviceText, reason),
                            10000
                        );
                        break;
                }
            });

    connect(daemonClient_, &DaemonClient::liveUpdateOperationBatchReceived,
            this, [this](
                const QString& deviceId,
                const QString& mountPoint,
                const std::vector<LiveUpdateOperation>& operations
            ) {
#ifdef KERYTHING_ENABLE_LOGGING
                std::cout << "GUI: live update operation batch received"
                          << " deviceId=" << deviceId.toStdString()
                          << " mountPoint=" << mountPoint.toStdString()
                          << " count=" << operations.size()
                          << "\n";

                for (const LiveUpdateOperation& operation : operations) {
                    std::cout << "  operation kind="
                              << liveUpdateOperationKindToString(operation.kind).toStdString();

                    if (operation.fsNamespace != 0) {
                        std::cout << " fsNamespace=" << operation.fsNamespace;
                    }

                    if (operation.parentFsNamespace != 0) {
                        std::cout << " parentFsNamespace=" << operation.parentFsNamespace;
                    }

                    if (operation.inode != 0) {
                        std::cout << " inode=" << operation.inode;
                    }

                    if (operation.parentInode != 0) {
                        std::cout << " parentInode=" << operation.parentInode;
                    }

                    if (!operation.name.isEmpty()) {
                        std::cout << " name=" << operation.name.toStdString();
                    }

                    if (operation.kind == LiveUpdateOperationKind::MetadataChanged ||
                        operation.kind == LiveUpdateOperationKind::Upsert) {
                        std::cout << " size=" << operation.size
                                  << " mtime=" << operation.modificationTime
                                  << " isDirectory=" << (operation.isDirectory ? "true" : "false")
                                  << " isSymlink=" << (operation.isSymlink ? "true" : "false");
                    }

                    if (!operation.reason.isEmpty()) {
                        std::cout << " reason=" << operation.reason.toStdString();
                    }

                    std::cout << "\n";
                }
#else
                Q_UNUSED(mountPoint);
#endif

                if (!indexController_) {
                    return;
                }

                const IndexController::LiveUpdateApplyResult result =
                    indexController_->applyLiveUpdateOperations(deviceId, operations);

                const bool indexChanged =
                    result.upserted > 0 ||
                    result.deleted > 0 ||
                    result.metadataChanged > 0;

                const bool indexHealthChanged =
                    result.needsRescan > 0 ||
                    result.missingParent > 0 ||
                    result.unsupported > 0;

                if (indexChanged || indexHealthChanged) {
                    if (indexController_->markUpdatedByDeviceId(deviceId)) {
                        schedulePreferencesDialogRefresh();
                        if (indexHealthChanged) {
                            Q_EMIT indexesChanged();
                        }
                    }
                }

                if (indexChanged && !isBatchOnlyOwnPersistenceFiles(deviceId, operations)) {
                    markIndexDirtyForDevice(deviceId);
                }

                if (result.upserted > 0 || result.deleted > 0) {
                    scheduleLiveUpdateRefresh();
                }
                else if (result.metadataChanged > 0) {
                    scheduleLiveMetadataRefresh();
                }

                if (indexHealthChanged) {
                    markLiveUpdateFailure(deviceId);

                    QString deviceText = deviceId;
                    if (const std::optional<BlockDevice> blockDevice = knownDeviceById(deviceId)) {
                        if (blockDevice->mounted && !blockDevice->primaryMountPoint.isEmpty()) {
                            deviceText = blockDevice->primaryMountPoint;
                        }
                        else if (!blockDevice->label.isEmpty()) {
                            deviceText = blockDevice->label;
                        }
                        else if (!blockDevice->devNode.isEmpty()) {
                            deviceText = blockDevice->devNode;
                        }
                    }

                    requestWindowStatusMessage(
                        QStringLiteral("Index may be stale for %1: live update could not be applied safely")
                            .arg(deviceText),
                        10000
                    );
                }

#ifdef KERYTHING_ENABLE_LOGGING
                if (result.metadataChanged > 0 ||
                    result.upserted > 0 ||
                    result.deleted > 0 ||
                    result.needsRescan > 0 ||
                    result.unsupported > 0 ||
                    result.missingDevice > 0 ||
                    result.missingInode > 0 ||
                    result.missingParent > 0 ||
                    result.missingEntry > 0 ||
                    result.ignoredUnindexedNamespace > 0) {
                    std::cout << "GUI: applied live update operation batch"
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
                }
#endif
            });

    // Primary instance opens its first window on startup.
    openNewWindow();

    return true;
}

void AppController::setupTrayIcon()
{
    if (trayIcon_) {
        updateTrayIcon();
        return;
    }

    trayMenu_ = new QMenu();
    trayMenu_->setObjectName(QStringLiteral("kerythingTrayMenu"));

    trayShowAction_ = trayMenu_->addAction(
        QIcon::fromTheme(QStringLiteral("go-home")),
        QStringLiteral("Show Kerything")
    );
    connect(trayShowAction_, &QAction::triggered, this, [this]() {
        restoreTrayHiddenWindows(true);
    });

    trayHideAction_ = trayMenu_->addAction(
        QIcon::fromTheme(QStringLiteral("window-minimize")),
        QStringLiteral("Hide All Windows")
    );
    connect(trayHideAction_, &QAction::triggered, this, &AppController::hideAllWindowsToTray);

    trayMenu_->addSeparator();

    trayPreferencesAction_ = trayMenu_->addAction(
        QIcon::fromTheme(QStringLiteral("configure")),
        QStringLiteral("Preferences...")
    );
    connect(trayPreferencesAction_, &QAction::triggered, this, [this]() {
        showPreferencesDialog();
    });

    trayMenu_->addSeparator();

    trayQuitAction_ = trayMenu_->addAction(
        QIcon::fromTheme(QStringLiteral("application-exit")),
        QStringLiteral("Quit Kerything")
    );
    connect(trayQuitAction_, &QAction::triggered, this, &AppController::quitApplication);

    trayIcon_ = new QSystemTrayIcon(this);
    trayIcon_->setIcon(QIcon::fromTheme(
        QStringLiteral("kerything"),
        QIcon::fromTheme(QStringLiteral("edit-find"))
    ));
    trayIcon_->setToolTip(QStringLiteral("Kerything"));
    trayIcon_->setContextMenu(trayMenu_);

    connect(trayIcon_, &QSystemTrayIcon::activated,
            this, [this](QSystemTrayIcon::ActivationReason reason) {
                if (reason == QSystemTrayIcon::Trigger ||
                    reason == QSystemTrayIcon::DoubleClick) {
                    restoreTrayHiddenWindows(true);
                }
            });

    updateTrayIcon();
    updateTrayActions();
}

void AppController::updateTrayIcon()
{
    if (!trayIcon_) {
        return;
    }

    const bool shouldShow =
        preferences_.showTrayIcon() ||
        preferences_.closeToTray();

    if (!shouldShow && hasTrayHiddenWindows()) {
        restoreTrayHiddenWindows(false);
        raisePreferencesDialogSoon();
    }

    if (shouldShow && QSystemTrayIcon::isSystemTrayAvailable()) {
        trayIcon_->show();
    } else {
        trayIcon_->hide();
    }

    const bool canCloseToTray =
        preferences_.closeToTray() &&
        closeToTrayAvailable();

    app_.setQuitOnLastWindowClosed(!canCloseToTray);

    updateTrayActions();
}

void AppController::hideAllWindowsToTray()
{
    cleanupWindows();
    cleanupTrayHiddenWindows();

    bool hidAnyWindow = false;

    for (auto& window : windows_) {
        if (!window || !window->isVisible()) {
            continue;
        }

        if (!trayHiddenWindows_.contains(window)) {
            trayHiddenWindows_.append(window);
        }

        window->hide();
        hidAnyWindow = true;
    }

    updateTrayActions();

    if (hidAnyWindow) {
        showCloseToTrayMessageOnce();
    }
}

void AppController::cleanupTrayHiddenWindows()
{
    for (auto it = trayHiddenWindows_.begin(); it != trayHiddenWindows_.end(); ) {
        if (it->isNull()) {
            it = trayHiddenWindows_.erase(it);
        } else {
            ++it;
        }
    }
}

void AppController::updateTrayActions()
{
    cleanupWindows();
    cleanupTrayHiddenWindows();

    bool hasVisibleWindow = false;
    for (const auto& window : windows_) {
        if (window && window->isVisible()) {
            hasVisibleWindow = true;
            break;
        }
    }

    if (trayHideAction_) {
        trayHideAction_->setEnabled(hasVisibleWindow);
        trayHideAction_->setToolTip(
            hasVisibleWindow
                ? QStringLiteral("Hide all visible Kerything windows")
                : QStringLiteral("No visible Kerything windows to hide")
        );
    }

    if (!trayShowAction_) {
        return;
    }

    const int hiddenWindowCount = trayHiddenWindowCount();

    if (hiddenWindowCount <= 0) {
        trayShowAction_->setText(QStringLiteral("Show Kerything"));
        trayShowAction_->setToolTip(QStringLiteral("Show or create a Kerything window"));
        return;
    }

    if (hiddenWindowCount == 1) {
        trayShowAction_->setText(QStringLiteral("Show Hidden Window"));
        trayShowAction_->setToolTip(QStringLiteral("Restore the hidden Kerything window"));
        return;
    }

    trayShowAction_->setText(
        QStringLiteral("Show %1 Hidden Windows").arg(hiddenWindowCount)
    );
    trayShowAction_->setToolTip(
        QStringLiteral("Restore %1 hidden Kerything windows").arg(hiddenWindowCount)
    );
}

void AppController::maybeQuitAfterLastWindowClosed()
{
    if (quittingExplicitly_) {
        return;
    }

    cleanupWindows();
    cleanupTrayHiddenWindows();

    if (!windows_.isEmpty()) {
        return;
    }

    const bool canCloseToTray =
        preferences_.closeToTray() &&
        closeToTrayAvailable();

    if (canCloseToTray) {
        return;
    }

    for (QWidget* widget : QApplication::topLevelWidgets()) {
        if (!widget ||
            widget == trayMenu_ ||
            !widget->isVisible() ||
            !widget->isWindow()) {
            continue;
        }

        return;
    }

    app_.setQuitOnLastWindowClosed(true);
    app_.quit();
}

int AppController::trayHiddenWindowCount() const
{
    int count = 0;

    for (const auto& window : trayHiddenWindows_) {
        if (window) {
            ++count;
        }
    }

    return count;
}

bool AppController::hasTrayHiddenWindows() const
{
    return trayHiddenWindowCount() > 0;
}

bool AppController::hasOtherVisibleWindows(const MainWindow* closingWindow) const
{
    for (const auto& window : windows_) {
        if (!window || window == closingWindow) {
            continue;
        }

        if (window->isVisible()) {
            return true;
        }
    }

    return false;
}

bool AppController::restoreTrayHiddenWindows(bool activateRestoredWindow)
{
    cleanupWindows();
    cleanupTrayHiddenWindows();

    bool restoredAnyWindow = false;
    MainWindow* windowToActivate = nullptr;

    for (auto& window : trayHiddenWindows_) {
        if (!window) {
            continue;
        }

        if (window->isMinimized()) {
            window->showNormal();
        } else {
            window->show();
        }

        restoredAnyWindow = true;
        windowToActivate = window;
    }

    trayHiddenWindows_.clear();
    updateTrayActions();

    if (!restoredAnyWindow) {
        presentExistingWindow();
        return false;
    }

    if (activateRestoredWindow && windowToActivate) {
        windowToActivate->raise();
        windowToActivate->activateWindow();
        windowToActivate->focusSearch();
    }

    return true;
}

void AppController::raisePreferencesDialogSoon()
{
    if (!preferencesDialog_) {
        return;
    }

    QPointer<PreferencesDialog> dialog = preferencesDialog_;

    auto raiseDialog = [dialog]() {
        if (!dialog) {
            return;
        }

        dialog->show();
        dialog->raise();
        dialog->activateWindow();
    };

    QTimer::singleShot(0, this, raiseDialog);
    QTimer::singleShot(50, this, raiseDialog);
}

bool AppController::closeToTrayAvailable() const
{
    return trayIcon_ &&
           trayIcon_->isVisible() &&
           QSystemTrayIcon::isSystemTrayAvailable();
}

void AppController::maybeShowCloseToTrayNoticeForClosingWindow(MainWindow* closingWindow)
{
    if (quittingExplicitly_ ||
        !preferences_.closeToTray() ||
        !closeToTrayAvailable() ||
        hasOtherVisibleWindows(closingWindow)) {
        return;
    }

    showCloseToTrayMessageOnce();
}

void AppController::showCloseToTrayMessageOnce()
{
    if (!preferences_.showCloseToTrayNotification() ||
        closeToTrayMessageShown_ ||
        !trayIcon_ ||
        !trayIcon_->isVisible()) {
        return;
    }

    closeToTrayMessageShown_ = true;

    trayIcon_->showMessage(
        QStringLiteral("Kerything is still running"),
        QStringLiteral("Open Kerything again or use the tray icon menu to show a window or quit."),
        QSystemTrayIcon::Information,
        5000
    );
}

void AppController::quitApplication()
{
    if (quittingExplicitly_) {
        return;
    }

    quittingExplicitly_ = true;
    quitAfterPendingIndexSaves_ = true;

    dirtyIndexSaveQuietTimer_.stop();
    dirtyIndexSaveMaxTimer_.stop();

    cleanupWindows();
    cleanupTrayHiddenWindows();

    for (auto& window : windows_) {
        if (window) {
            window->hide();
        }
    }

    saveDirtyIndexesNow();

    if (savingIndexDeviceIds_.isEmpty()) {
        finishQuitApplication();
        return;
    }

    showSavingBeforeQuitDialog();
}

void AppController::finishQuitApplication()
{
    quitAfterPendingIndexSaves_ = false;

    if (savingBeforeQuitDialog_) {
        savingBeforeQuitDialog_->close();
        savingBeforeQuitDialog_ = nullptr;
    }

    app_.setQuitOnLastWindowClosed(true);
    app_.quit();
}

void AppController::showSavingBeforeQuitDialog()
{
    if (savingBeforeQuitDialog_) {
        updateSavingBeforeQuitDialog();
        savingBeforeQuitDialog_->show();
        savingBeforeQuitDialog_->raise();
        savingBeforeQuitDialog_->activateWindow();
        return;
    }

    auto* dialog = new QDialog(nullptr);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setWindowTitle(QStringLiteral("Saving Indexes"));
    dialog->setModal(true);
    dialog->resize(420, 140);

    auto* layout = new QVBoxLayout(dialog);

    savingBeforeQuitLabel_ = new QLabel(dialog);
    savingBeforeQuitLabel_->setWordWrap(true);
    layout->addWidget(savingBeforeQuitLabel_);

    auto* progress = new QProgressBar(dialog);
    progress->setRange(0, 0);
    layout->addWidget(progress);

    auto* buttons = new QDialogButtonBox(dialog);
    savingBeforeQuitNowButton_ = buttons->addButton(
        QStringLiteral("Quit Now"),
        QDialogButtonBox::DestructiveRole
    );
    savingBeforeQuitNowButton_->setVisible(false);
    layout->addWidget(buttons);

    connect(savingBeforeQuitNowButton_, &QPushButton::clicked,
            this, &AppController::quitNowWithoutWaitingForIndexSaves);

    connect(dialog, &QObject::destroyed, this, [this]() {
        savingBeforeQuitDialog_ = nullptr;
        savingBeforeQuitLabel_ = nullptr;
        savingBeforeQuitNowButton_ = nullptr;
    });

    savingBeforeQuitDialog_ = dialog;
    updateSavingBeforeQuitDialog();

    QTimer::singleShot(15'000, this, [this]() {
        if (!savingBeforeQuitDialog_ || !savingBeforeQuitNowButton_) {
            return;
        }

        savingBeforeQuitNowButton_->setVisible(true);
        updateSavingBeforeQuitDialog();
    });

    dialog->show();
    dialog->raise();
    dialog->activateWindow();
}

void AppController::updateSavingBeforeQuitDialog()
{
    if (!savingBeforeQuitLabel_) {
        return;
    }

    QString text = QStringLiteral(
        "<b>Saving indexes before quitting…</b><br>"
        "Kerything is saving updated indexes so searches are available next time it starts."
    );

    if (savingBeforeQuitNowButton_ && savingBeforeQuitNowButton_->isVisible()) {
        text += QStringLiteral(
            "<br><br>"
            "<b>This is taking longer than expected.</b><br>"
            "You can quit now; Kerything will use the previous saved indexes next time."
        );
    }

    savingBeforeQuitLabel_->setText(text);
}

void AppController::quitNowWithoutWaitingForIndexSaves()
{
    if (trayIcon_ && trayIcon_->isVisible()) {
        trayIcon_->showMessage(
            QStringLiteral("Kerything quit before saving all indexes"),
            QStringLiteral("Previous saved indexes will be used next time."),
            QSystemTrayIcon::Warning,
            7000
        );
    }

    finishQuitApplication();
}

void AppController::openNewWindow(MainWindow* sourceWindow) {
    // Clean up any stale pointers before adding a new one.
    cleanupWindows();

    std::optional<MainWindow::NewWindowState> stateToCarry;

    if (sourceWindow) {
        MainWindow::NewWindowState state = sourceWindow->newWindowState();

        if (!preferences_.carryFilterToNewWindows()) {
            state.activeSearchFilterId.clear();
            state.activeSearchFilterName.clear();
            state.activeSearchFilter.clear();
        }

        if (!preferences_.carrySearchOptionsToNewWindows()) {
            state.matchCaseEnabled = false;
            state.matchWholeWordEnabled = false;
            state.regexEnabled = false;
        }

        if (!preferences_.carrySearchTextToNewWindows()) {
            state.searchText.clear();
        }

        if (!preferences_.carryResultSortingToNewWindows()) {
            state.sortColumn = preferences_.defaultSortColumn();
            state.sortOrder = preferences_.defaultSortOrder();
        }

        if (!preferences_.carryWindowSizeAndColumnWidthsToNewWindows()) {
            state.windowSize = QSize();
            state.columnWidths.clear();
            state.splitterSizes.clear();
        }

        stateToCarry = std::move(state);
    }

    // Create a top-level window. The controller is passed in so the window can
    // request app-level actions, but the Qt parent remains null by design.
    auto* window = new MainWindow(this, std::move(stateToCarry));
    windows_.append(window);

    // When the window is destroyed, remove its pointer from the controller list.
    connect(window, &QObject::destroyed, this, [this, window]() {
        windows_.removeAll(window);
        trayHiddenWindows_.removeAll(window);
        updateTrayActions();

        QTimer::singleShot(0, this, [this]() {
            maybeQuitAfterLastWindowClosed();
        });
    });

    // Show the new window and bring it to the front.
    window->show();
    window->raise();
    window->activateWindow();

    updateTrayActions();
}

void AppController::openWindowForLaunchRequest()
{
    const bool restoredHiddenWindows =
        hasTrayHiddenWindows() && restoreTrayHiddenWindows(true);

    if (preferences_.createNewWindowOnLaunch()) {
        openNewWindow();
        return;
    }

    if (restoredHiddenWindows) {
        return;
    }

    presentExistingWindow();
}

void AppController::presentExistingWindow()
{
    cleanupWindows();

    MainWindow* windowToPresent = nullptr;

    if (auto* activeWindow = qobject_cast<MainWindow*>(app_.activeWindow())) {
        windowToPresent = activeWindow;
    }

    if (!windowToPresent) {
        for (auto it = windows_.crbegin(); it != windows_.crend(); ++it) {
            if (*it) {
                windowToPresent = it->data();
                break;
            }
        }
    }

    if (!windowToPresent) {
        openNewWindow();
        return;
    }

    if (windowToPresent->isMinimized()) {
        windowToPresent->showNormal();
    } else {
        windowToPresent->show();
    }

    windowToPresent->raise();
    windowToPresent->activateWindow();
    windowToPresent->focusSearch();
}

void AppController::showPreferencesDialog(PreferencesDialogPage initialPage)
{
    if (preferencesDialog_) {
        preferencesDialog_->setKnownDevices(knownDevices_);
        preferencesDialog_->setCurrentPage(initialPage);
        preferencesDialog_->show();
        preferencesDialog_->raise();
        preferencesDialog_->activateWindow();
        return;
    }

    auto* dialog = new PreferencesDialog(preferences_, knownDevices_, indexSummaries(), nullptr);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setCurrentPage(initialPage);

    preferencesDialog_ = dialog;

    connect(dialog, &QObject::destroyed, this, [this]() {
        preferencesDialog_ = nullptr;
    });

    connect(dialog, &PreferencesDialog::preferencesApplied,
            this, &AppController::applyDevicePreferenceChanges);

    connect(dialog, &PreferencesDialog::refreshIndexRequested,
            this, &AppController::refreshIndex);

    connect(dialog, &PreferencesDialog::refreshStaleIndexesRequested,
            this, &AppController::refreshStaleIndexes);

    connect(dialog, &PreferencesDialog::forgetIndexRequested,
            this, &AppController::forgetIndex);

    connect(dialog, &PreferencesDialog::deleteSavedIndexRequested,
            this, &AppController::deleteSavedIndex);

    connect(dialog, &PreferencesDialog::searchFiltersApplied,
            this, [this]() {
                Q_EMIT searchFiltersChanged();
                requestRefreshAllWindows();
            });

    connect(dialog, &PreferencesDialog::autoRefreshResultsForLiveUpdatesApplied,
            this, &AppController::setAutoRefreshResultsForLiveUpdates);

    connect(dialog, &PreferencesDialog::showFiltersDropdownApplied,
            this, &AppController::setShowFiltersDropdown);

    connect(dialog, &PreferencesDialog::showPreviewPaneApplied,
            this, &AppController::setShowPreviewPane);

    connect(dialog, &PreferencesDialog::searchInteractionApplied,
        this, &AppController::searchInteractionChanged);

    connect(dialog, &PreferencesDialog::windowTitlePreferenceApplied,
            this, &AppController::windowTitlePreferenceChanged);

    connect(dialog, &PreferencesDialog::trayPreferencesApplied,
            this, [this](bool showTrayIcon, bool closeToTray) {
                Q_UNUSED(showTrayIcon);
                Q_UNUSED(closeToTray);

                updateTrayIcon();

                if (preferences_.closeToTray() && !closeToTrayAvailable()) {
                    requestWindowStatusMessage(
                        QStringLiteral("System tray is not available in this desktop session."),
                        6000
                    );
                }
            });

    connect(dialog, &PreferencesDialog::searchResultHighlightingApplied,
            this, [this](bool enabled) {
                requestSearchHighlightRepaintAllWindows();

                requestWindowStatusMessage(
                    enabled
                        ? QStringLiteral("Search term highlighting enabled")
                        : QStringLiteral("Search term highlighting disabled"),
                    3000
                );
            });

    dialog->show();
    dialog->raise();
    dialog->activateWindow();
}

void AppController::refreshIndexes()
{
    if (!daemonClient_ || !daemonClient_->isReady()) {
        requestWindowStatusMessage(
            QStringLiteral("Cannot refresh indexes: daemon is not ready."),
            5000
        );
        return;
    }

    trimSortScratchAllWindows();

    quint32 requestId = 0;
    if (!requestKnownDevices(&requestId)) {
        requestWindowStatusMessage(
            QStringLiteral("Cannot refresh indexes: failed to request device list."),
            5000
        );
        return;
    }

    manualRefreshKnownDeviceRequestIds_.insert(requestId);

    requestWindowStatusMessage(
        QStringLiteral("Refreshing device list before indexing…"),
        3000
    );
}

void AppController::refreshStaleIndexes()
{
    if (!indexController_) {
        return;
    }

    const QStringList staleDeviceIds = indexController_->staleDeviceIds();

    if (staleDeviceIds.isEmpty()) {
        requestWindowStatusMessage(
            QStringLiteral("No stale indexes to refresh."),
            3000
        );
        return;
    }

    qsizetype scansStarted = 0;

    for (const QString& deviceId : staleDeviceIds) {
        if (requestScanForDeviceId(deviceId)) {
            ++scansStarted;
        }
    }

    if (scansStarted <= 0) {
        requestWindowStatusMessage(
            QStringLiteral("No stale indexes could be refreshed."),
            5000
        );
        return;
    }

    requestWindowStatusMessage(
        scansStarted == 1
            ? QStringLiteral("Refreshing 1 stale index…")
            : QStringLiteral("Refreshing %1 stale indexes…").arg(scansStarted),
        3000
    );
}

void AppController::refreshIndex(const QString& deviceId)
{
    if (requestScanForDeviceId(deviceId)) {
        requestWindowStatusMessage(
            QStringLiteral("Refreshing selected index…"),
            3000
        );
    }
}

void AppController::forgetIndex(const QString& deviceId)
{
    if (deviceId.isEmpty() || !indexController_) {
        return;
    }

    cancelActiveScansForDevice(deviceId, false);
    removeLiveUpdateIndexedDevice(deviceId);

    if (!indexController_->removeDeviceByDeviceId(deviceId)) {
        requestWindowStatusMessage(
            QStringLiteral("Index was already removed."),
            3000
        );
        return;
    }

    trimSortScratchAllWindows();
    updateOpenPreferencesDialog();
    Q_EMIT indexesChanged();

    requestWindowStatusMessage(
        QStringLiteral("Index forgotten."),
        3000
    );

    requestRefreshAllWindows();
}

void AppController::deleteSavedIndex(const QString& deviceId)
{
    if (deviceId.isEmpty() || !indexPersistenceManager_) {
        return;
    }

    QString errorText;
    if (!indexPersistenceManager_->removeSavedIndex(deviceId, &errorText)) {
        requestWindowStatusMessage(
            QStringLiteral("Could not delete saved index: %1").arg(errorText),
            7000
        );
        return;
    }

    requestWindowStatusMessage(
        QStringLiteral("Saved index deleted."),
        3000
    );

    updateOpenPreferencesDialog();
}

void AppController::requestWindowStatusMessage(const QString& message, const int timeoutMs) {
    // Remove dead entries first so iteration is safe and clean.
    cleanupWindows();

    // Send message to every live window. QPointer becomes null automatically if a window
    // has already been destroyed.
    for (auto& window : windows_) {
        if (window) {
            window->showTemporaryStatus(message, timeoutMs);
        }
    }
}

void AppController::requestRefreshAllWindows() {
    // Remove dead entries first so iteration is safe and clean.
    cleanupWindows();

    // Refresh every live, visible, non-minimized window. Minimized windows are
    // marked dirty and refreshed once when restored.
    for (auto& window : windows_) {
        if (!window) {
            continue;
        }

        if (window->shouldDeferLiveRefresh()) {
            window->markLiveStructuralRefreshDirty();
        } else {
            window->refresh();
        }
    }
}

void AppController::requestSearchHighlightRepaintAllWindows()
{
    cleanupWindows();

    for (auto& window : windows_) {
        if (window) {
            window->refreshSearchHighlighting();
        }
    }
}

void AppController::requestLiveMetadataRefreshAllWindows()
{
    cleanupWindows();

    for (auto& window : windows_) {
        if (!window) {
            continue;
        }

        if (window->shouldDeferLiveRefresh()) {
            window->markLiveMetadataRefreshDirty();
        } else {
            window->refreshLiveMetadata();
        }
    }
}

int AppController::liveRefreshIntervalMs() const
{
    int intervalMs = 1000;

    for (const auto& window : windows_) {
        if (!window || window->shouldDeferLiveRefresh()) {
            continue;
        }

        intervalMs = std::max(intervalMs, window->preferredLiveRefreshIntervalMs());
    }

    return intervalMs;
}

bool AppController::hasLiveRefreshEligibleWindow() const
{
    for (const auto& window : windows_) {
        if (window && !window->shouldDeferLiveRefresh()) {
            return true;
        }
    }

    return false;
}

void AppController::scheduleLiveUpdateRefresh()
{
    if (!preferences_.autoRefreshResultsForLiveUpdates()) {
        liveUpdateRefreshPausedDirty_ = true;
        return;
    }

    // A structural refresh supersedes any metadata-only refresh.
    // Avoid doing both if metadata and structural live updates arrive close together.
    if (liveMetadataRefreshTimer_.isActive()) {
        liveMetadataRefreshTimer_.stop();
    }

    if (!hasLiveRefreshEligibleWindow()) {
        requestRefreshAllWindows();
        return;
    }

    if (!liveUpdateRefreshTimer_.isActive()) {
        liveUpdateRefreshTimer_.start(liveRefreshIntervalMs());
    }
}

void AppController::scheduleLiveMetadataRefresh()
{
    if (!preferences_.autoRefreshResultsForLiveUpdates()) {
        liveUpdateRefreshPausedDirty_ = true;
        return;
    }

    // If a full structural refresh is already pending, the metadata refresh would
    // be redundant because the full refresh will update the result set and display.
    if (liveUpdateRefreshTimer_.isActive()) {
        return;
    }

    if (!hasLiveRefreshEligibleWindow()) {
        requestLiveMetadataRefreshAllWindows();
        return;
    }

    if (!liveMetadataRefreshTimer_.isActive()) {
        liveMetadataRefreshTimer_.start(liveRefreshIntervalMs());
    }
}

bool AppController::isDaemonConnected() const noexcept {
    if (!daemonClient_) {
        return false;
    }

    return daemonClient_->isConnected();
}

bool AppController::isDaemonReady() const noexcept {
    if (!daemonClient_) {
        return false;
    }

    return daemonClient_->isReady();
}

std::vector<SearchFilterPreference> AppController::searchFilters() const
{
    return preferences_.searchFilters();
}

void AppController::addSearchFilter(const SearchFilterPreference& filter)
{
    std::vector<SearchFilterPreference> filters = preferences_.searchFilters();
    filters.push_back(filter);
    preferences_.saveSearchFilters(filters);

    if (preferencesDialog_) {
        preferencesDialog_->appendSearchFilter(filter);
    }

    Q_EMIT searchFiltersChanged();
    requestRefreshAllWindows();
}

bool AppController::autoRefreshResultsForLiveUpdates() const
{
    return preferences_.autoRefreshResultsForLiveUpdates();
}

void AppController::setAutoRefreshResultsForLiveUpdates(bool enabled)
{
    const bool wasEnabled = preferences_.autoRefreshResultsForLiveUpdates();

    if (wasEnabled == enabled) {
        return;
    }

    preferences_.setAutoRefreshResultsForLiveUpdates(enabled);
    Q_EMIT autoRefreshResultsForLiveUpdatesChanged(enabled);

    if (preferencesDialog_) {
        preferencesDialog_->setAutoRefreshResultsForLiveUpdates(enabled);
    }

    if (!enabled) {
        liveUpdateRefreshTimer_.stop();
        liveMetadataRefreshTimer_.stop();
    }
    else if (liveUpdateRefreshPausedDirty_) {
        liveUpdateRefreshPausedDirty_ = false;
        requestRefreshAllWindows();
    }

    requestWindowStatusMessage(
        enabled
            ? QStringLiteral("Automatic result updates resumed")
            : QStringLiteral("Automatic result updates paused"),
        4000
    );
}

int AppController::defaultSortColumn() const
{
    return preferences_.defaultSortColumn();
}

Qt::SortOrder AppController::defaultSortOrder() const
{
    return preferences_.defaultSortOrder();
}

bool AppController::sortDateDescendingFirst() const
{
    return preferences_.sortDateDescendingFirst();
}

bool AppController::sortSizeDescendingFirst() const
{
    return preferences_.sortSizeDescendingFirst();
}

bool AppController::showInFileManagerOnPathDoubleClick() const
{
    return preferences_.showInFileManagerOnPathDoubleClick();
}

bool AppController::showHighlightedSearchTerms() const
{
    return preferences_.showHighlightedSearchTerms();
}

bool AppController::showFiltersDropdown() const
{
    return preferences_.showFiltersDropdown();
}

bool AppController::showSearchTextInWindowTitles() const
{
    return preferences_.showSearchTextInWindowTitles();
}

bool AppController::showPreviewPane() const
{
    return preferences_.showPreviewPane();
}

[[nodiscard]] SearchInteractionPreferences AppController::searchInteraction() const
{
    return preferences_.searchInteraction();
}

bool AppController::carryFilterToNewWindows() const
{
    return preferences_.carryFilterToNewWindows();
}

bool AppController::carrySearchOptionsToNewWindows() const
{
    return preferences_.carrySearchOptionsToNewWindows();
}

bool AppController::carrySearchTextToNewWindows() const
{
    return preferences_.carrySearchTextToNewWindows();
}

bool AppController::carryResultSortingToNewWindows() const
{
    return preferences_.carryResultSortingToNewWindows();
}

bool AppController::carryWindowSizeAndColumnWidthsToNewWindows() const
{
    return preferences_.carryWindowSizeAndColumnWidthsToNewWindows();
}

std::vector<IndexSummary> AppController::indexSummaries() const
{
    return indexController_ ? indexController_->indexSummaries() : std::vector<IndexSummary>{};
}

bool AppController::hasStaleIndexes() const
{
    return indexController_ && indexController_->hasStaleIndexes();
}

std::vector<IndexSummary> AppController::refreshableIndexSummaries() const
{
    std::vector<IndexSummary> out;
    QHash<QString, IndexSummary> summaryByDeviceId;
    QHash<QString, qsizetype> summaryOrderByDeviceId;

    const std::vector<IndexSummary> summaries =
        indexController_ ? indexController_->indexSummaries(false) : std::vector<IndexSummary>{};

    qsizetype summaryOrder = 0;
    for (const IndexSummary& summary : summaries) {
        if (summary.deviceId.isEmpty()) {
            continue;
        }

        summaryByDeviceId.insert(summary.deviceId, summary);
        summaryOrderByDeviceId.insert(summary.deviceId, summaryOrder);
        ++summaryOrder;
    }

    out.reserve(knownDevices_.size());

    for (const BlockDevice& blockDevice : knownDevices_) {
        if (blockDevice.deviceId.isEmpty()) {
            continue;
        }

        if (!preferences_.isDeviceEnabled(blockDevice.deviceId)) {
            continue;
        }

        IndexSummary summary = summaryByDeviceId.value(blockDevice.deviceId);

        if (summary.deviceId.isEmpty()) {
            summary.deviceId = blockDevice.deviceId;
        }

        summary.displayName = BlockDeviceDisplayUtils::displayNameForBlockDevice(blockDevice);
        summary.label = blockDevice.label;
        summary.devNode = blockDevice.devNode;
        summary.fsType = blockDevice.fsType;
        summary.primaryMountPoint = blockDevice.primaryMountPoint;
        summary.mountPoints = blockDevice.mountPoints;
        summary.mounted = blockDevice.mounted;

        out.push_back(std::move(summary));
    }

    std::ranges::sort(
        out,
        [&summaryOrderByDeviceId](const IndexSummary& lhs, const IndexSummary& rhs) {
            const bool lhsHasIndex = summaryOrderByDeviceId.contains(lhs.deviceId);
            const bool rhsHasIndex = summaryOrderByDeviceId.contains(rhs.deviceId);

            if (lhsHasIndex != rhsHasIndex) {
                return lhsHasIndex;
            }

            if (lhsHasIndex && rhsHasIndex) {
                return summaryOrderByDeviceId.value(lhs.deviceId) <
                       summaryOrderByDeviceId.value(rhs.deviceId);
            }

            const int nameCompare = lhs.displayName.localeAwareCompare(rhs.displayName);
            if (nameCompare != 0) {
                return nameCompare < 0;
            }

            return lhs.deviceId.localeAwareCompare(rhs.deviceId) < 0;
        }
    );

    return out;
}

void AppController::setShowFiltersDropdown(bool enabled)
{
    const bool wasEnabled = preferences_.showFiltersDropdown();

    if (wasEnabled == enabled) {
        return;
    }

    preferences_.setShowFiltersDropdown(enabled);
    Q_EMIT showFiltersDropdownChanged(enabled);

    if (preferencesDialog_) {
        preferencesDialog_->setShowFiltersDropdown(enabled);
    }

    requestWindowStatusMessage(
        enabled
            ? QStringLiteral("Filter dropdown shown")
            : QStringLiteral("Filter dropdown hidden"),
        3000
    );
}

void AppController::setShowPreviewPane(bool enabled)
{
    const bool wasEnabled = preferences_.showPreviewPane();

    if (wasEnabled == enabled) {
        return;
    }

    preferences_.setShowPreviewPane(enabled);
    Q_EMIT showPreviewPaneChanged(enabled);

    if (preferencesDialog_) {
        preferencesDialog_->setShowPreviewPane(enabled);
    }
}

IndexController* AppController::indexController() const noexcept {
    return indexController_;
}

void AppController::onPrimaryRequestedOpenWindow() {
    // IPC request from another process: follow the user's launch behavior preference.
    openWindowForLaunchRequest();
}

void AppController::onPrimaryRequestedCommand(const QString& command) {
    // Very small command router for future extensibility.
    if (command == QStringLiteral("OPEN_WINDOW")) {
        openWindowForLaunchRequest();
    }
}

void AppController::cleanupWindows() {
    // Remove null QPointer entries from the list.
    for (auto it = windows_.begin(); it != windows_.end(); ) {
        if (it->isNull()) {
            it = windows_.erase(it);
        } else {
            ++it;
        }
    }
}

void AppController::trimSortScratchAllWindows()
{
    cleanupWindows();

    for (auto& window : windows_) {
        if (window) {
            window->trimSortScratch();
        }
    }
}

void AppController::updateOpenPreferencesDialog()
{
    preferencesDialogRefreshTimer_.stop();

    if (preferencesDialog_) {
        preferencesDialog_->setKnownDevices(knownDevices_);
        preferencesDialog_->setIndexSummaries(indexSummaries());
    }
}

void AppController::schedulePreferencesDialogRefresh()
{
    if (!preferencesDialog_) {
        return;
    }

    if (!preferencesDialogRefreshTimer_.isActive()) {
        preferencesDialogRefreshTimer_.start();
    }
}

void AppController::invalidatePersistenceDirCache()
{
    persistenceDirDev_ = 0;
    persistenceDirInode_ = 0;
    persistenceDirFsNamespace_ = 0;
    persistenceDirDeviceId_.clear();
    persistenceDirDeviceIdResolved_ = false;
}

bool AppController::isBatchOnlyOwnPersistenceFiles(
    const QString& deviceId,
    const std::vector<LiveUpdateOperation>& operations
) {
    if (!indexPersistenceManager_ || !indexController_ || deviceId.isEmpty() || operations.empty()) {
        return false;
    }

    if (persistenceDirInode_ == 0) {
        const QByteArray dirPath = indexPersistenceManager_->indexDirectory().toUtf8();
        struct stat st{};
        if (::stat(dirPath.constData(), &st) != 0) {
            return false;
        }

        persistenceDirDev_ = static_cast<quint64>(st.st_dev);
        persistenceDirInode_ = static_cast<quint64>(st.st_ino);
        persistenceDirFsNamespace_ = 0;
        persistenceDirDeviceIdResolved_ = false;
    }

    if (!persistenceDirDeviceIdResolved_) {
        persistenceDirDeviceId_.clear();
        persistenceDirFsNamespace_ = 0;

        for (const BlockDevice& device : knownDevices_) {
            if (!device.mounted) {
                continue;
            }

            if (!device.mounts.empty()) {
                for (const BlockDeviceMountInfo& mount : device.mounts) {
                    struct stat mountSt{};
                    if (::stat(mount.mountPoint.toUtf8().constData(), &mountSt) == 0 &&
                        static_cast<quint64>(mountSt.st_dev) == persistenceDirDev_) {
                        persistenceDirDeviceId_ = device.deviceId;
                        persistenceDirFsNamespace_ = mount.btrfsRootId;
                        break;
                    }
                }
            } else {
                for (const QString& mountPoint : device.mountPoints) {
                    struct stat mountSt{};
                    if (::stat(mountPoint.toUtf8().constData(), &mountSt) == 0 &&
                        static_cast<quint64>(mountSt.st_dev) == persistenceDirDev_) {
                        persistenceDirDeviceId_ = device.deviceId;
                        break;
                    }
                }
            }

            if (!persistenceDirDeviceId_.isEmpty()) {
                break;
            }
        }

        persistenceDirDeviceIdResolved_ = hasReceivedKnownDevices_;
    }

    if (persistenceDirDeviceId_.isEmpty() || deviceId != persistenceDirDeviceId_) {
        return false;
    }

    for (const LiveUpdateOperation& op : operations) {
        switch (op.kind) {
            case LiveUpdateOperationKind::Upsert:
            case LiveUpdateOperationKind::DeleteEntry:
                if (op.parentInode != persistenceDirInode_ ||
                    (persistenceDirFsNamespace_ != 0 &&
                     op.parentFsNamespace != persistenceDirFsNamespace_)) {
                    return false;
                }
                break;

            case LiveUpdateOperationKind::MetadataChanged:
                if (persistenceDirFsNamespace_ != 0 &&
                    op.fsNamespace != persistenceDirFsNamespace_) {
                    return false;
                }
                if (op.inode != persistenceDirInode_ &&
                    !indexController_->isInodeDirectChildOfParentInode(
                        deviceId,
                        op.fsNamespace,
                        op.inode,
                        persistenceDirInode_,
                        persistenceDirFsNamespace_
                    )) {
                    return false;
                }
                break;

            default:
                return false;
        }
    }

    return true;
}

void AppController::loadSavedIndexes()
{
    if (!indexController_ || !indexPersistenceManager_) {
        return;
    }

    for (const IndexedDevicePreference& preference : preferences_.indexedDevicePreferences()) {
        if (!preference.enabled || !preference.saveIndexToDisk) {
            continue;
        }

        startAsyncIndexLoad(preference.deviceId);
    }
}

void AppController::startAsyncIndexLoad(const QString& deviceId)
{
    if (!indexPersistenceManager_ ||
        deviceId.isEmpty() ||
        loadingIndexDeviceIds_.contains(deviceId)) {
        return;
    }

    if (!indexPersistenceManager_->hasSavedIndex(deviceId)) {
        return;
    }

    loadingIndexDeviceIds_.insert(deviceId);

    auto* watcher = new QFutureWatcher<IndexLoadResult>(this);
    indexLoadDeviceIdsByWatcher_.insert(watcher, deviceId);

    connect(
        watcher,
        &QFutureWatcher<IndexLoadResult>::finished,
        this,
        &AppController::onAsyncIndexLoadFinished
    );

    IndexPersistenceManager* persistenceManager = indexPersistenceManager_;

    watcher->setFuture(QtConcurrent::run([persistenceManager, deviceId]() {
        IndexLoadResult result;
        result.deviceId = deviceId;

        QString errorText;
        result.snapshot = persistenceManager->loadCoreSnapshot(deviceId, &errorText);
        result.success = result.snapshot.has_value();
        result.errorText = errorText;

        return result;
    }));
}

void AppController::onAsyncIndexLoadFinished()
{
    QObject* senderObject = sender();
    if (!qobject_cast<QFutureWatcherBase*>(senderObject)) {
        return;
    }

    auto* watcher = static_cast<QFutureWatcher<IndexLoadResult>*>(senderObject);

    const QString trackedDeviceId = indexLoadDeviceIdsByWatcher_.take(watcher);
    loadingIndexDeviceIds_.remove(trackedDeviceId);

    IndexLoadResult result = watcher->result();
    watcher->deleteLater();

    if (!result.success || !result.snapshot) {
#ifdef KERYTHING_ENABLE_LOGGING
        std::cerr << "GUI: failed to load saved index"
                  << " deviceId=" << result.deviceId.toStdString()
                  << " error=" << result.errorText.toStdString()
                  << "\n";
#endif
        return;
    }

    const std::optional<IndexedDevicePreference> preference =
        preferences_.indexedDevicePreference(result.deviceId);

    if (preference) {
        result.snapshot->showOfflineResults = preference->showOfflineResults;
    }

    if (!indexController_->addDeviceFromCoreSnapshot(std::move(*result.snapshot))) {
        return;
    }

    if (const std::optional<BlockDevice> blockDevice = knownDeviceById(result.deviceId)) {
        updateIndexedDeviceRuntimeState(*blockDevice);
    }

    addLiveUpdateIndexedDevice(result.deviceId);

    updateOpenPreferencesDialog();
    Q_EMIT indexesChanged();
    requestRefreshAllWindows();

    requestWindowStatusMessage(
        QStringLiteral("Loaded saved index."),
        3000
    );
}

void AppController::maybeSaveIndexForDevice(const QString& deviceId)
{
    if (deviceId.isEmpty() || !indexController_ || !indexPersistenceManager_) {
        return;
    }

    if (savingIndexDeviceIds_.contains(deviceId)) {
#ifdef KERYTHING_ENABLE_LOGGING
        std::cout << "GUI: skipping index save because a save is already in progress"
                  << " deviceId=" << deviceId.toStdString()
                  << "\n";
#endif
        dirtyIndexDeviceIds_.insert(deviceId);
        return;
    }

    const std::optional<IndexedDevicePreference> preference =
        preferences_.indexedDevicePreference(deviceId);

    if (!preference || !preference->enabled || !preference->saveIndexToDisk) {
        return;
    }

    std::optional<IndexController::CoreSnapshot> snapshot =
        indexController_->coreSnapshotForDeviceId(deviceId);

    if (!snapshot) {
        return;
    }

    startAsyncIndexSave(deviceId, std::move(*snapshot));
}

void AppController::startAsyncIndexSave(
    const QString& deviceId,
    IndexController::CoreSnapshot snapshot
) {
    if (!indexPersistenceManager_ || deviceId.isEmpty()) {
        return;
    }

    savingIndexDeviceIds_.insert(deviceId);

    auto* watcher = new QFutureWatcher<IndexSaveResult>(this);
    indexSaveDeviceIdsByWatcher_.insert(watcher, deviceId);

    connect(
        watcher,
        &QFutureWatcher<IndexSaveResult>::finished,
        this,
        &AppController::onAsyncIndexSaveFinished
    );

    IndexPersistenceManager* persistenceManager = indexPersistenceManager_;

    watcher->setFuture(QtConcurrent::run(
        [persistenceManager, snapshot = std::move(snapshot)]() mutable {
            IndexSaveResult result;
            result.deviceId = snapshot.deviceId;
            result.recordCount = static_cast<qsizetype>(snapshot.fileRecords.size());
            result.stringPoolBytes = static_cast<qsizetype>(snapshot.stringPool.size());

            QString errorText;
            result.success = persistenceManager->saveCoreSnapshot(snapshot, &errorText);
            result.errorText = errorText;

            return result;
        }
    ));
}

void AppController::onAsyncIndexSaveFinished()
{
    QObject* senderObject = sender();
    if (!qobject_cast<QFutureWatcherBase*>(senderObject)) {
        return;
    }

    auto* watcher = static_cast<QFutureWatcher<IndexSaveResult>*>(senderObject);

    const QString trackedDeviceId = indexSaveDeviceIdsByWatcher_.take(watcher);
    savingIndexDeviceIds_.remove(trackedDeviceId);

    const IndexSaveResult result = watcher->result();
    watcher->deleteLater();

    if (!result.success) {
        std::cerr << "GUI: failed to save index"
                  << " deviceId=" << result.deviceId.toStdString()
                  << " error=" << result.errorText.toStdString()
                  << "\n";
        dirtyIndexDeviceIds_.insert(result.deviceId);
        scheduleDirtyIndexSave();
        return;
    }

#ifdef KERYTHING_ENABLE_LOGGING
    std::cout << "GUI: saved index"
                  << " deviceId=" << result.deviceId.toStdString()
                  << " records=" << result.recordCount
                  << " stringPoolBytes=" << result.stringPoolBytes
                  << "\n";
#endif

    updateOpenPreferencesDialog();

    if (dirtyIndexDeviceIds_.contains(result.deviceId)) {
        scheduleDirtyIndexSave();
    }

    if (quitAfterPendingIndexSaves_) {
        if (savingIndexDeviceIds_.isEmpty()) {
            finishQuitApplication();
        } else {
            updateSavingBeforeQuitDialog();
        }
    }
}

void AppController::markIndexDirtyForDevice(const QString& deviceId)
{
    if (deviceId.isEmpty()) {
        return;
    }

    const std::optional<IndexedDevicePreference> preference =
        preferences_.indexedDevicePreference(deviceId);

    if (!preference || !preference->enabled || !preference->saveIndexToDisk) {
        return;
    }

    dirtyIndexDeviceIds_.insert(deviceId);
    scheduleDirtyIndexSave();
}

void AppController::scheduleDirtyIndexSave()
{
    if (dirtyIndexDeviceIds_.isEmpty()) {
        dirtyIndexSaveQuietTimer_.stop();
        dirtyIndexSaveMaxTimer_.stop();
        return;
    }

    dirtyIndexSaveQuietTimer_.start();

    if (!dirtyIndexSaveMaxTimer_.isActive()) {
        dirtyIndexSaveMaxTimer_.start();
    }
}

void AppController::saveDirtyIndexesNow()
{
    dirtyIndexSaveQuietTimer_.stop();
    dirtyIndexSaveMaxTimer_.stop();

    const QSet<QString> dirtyDeviceIds = dirtyIndexDeviceIds_;
    dirtyIndexDeviceIds_.clear();

    for (const QString& deviceId : dirtyDeviceIds) {
        maybeSaveIndexForDevice(deviceId);
    }
}

bool AppController::requestKnownDevices(quint32* requestIdOut) {
    if (!daemonClient_ || !daemonClient_->isReady()) {
        return false;
    }

    quint32 requestId = 0;
    if (!daemonClient_->sendRequest(Protocol::MessageType::ListKnownDevices, QByteArray{}, &requestId)) {
        std::cerr << "GUI: failed to send ListKnownDevices request\n";
        return false;
    }

    if (requestIdOut) {
        *requestIdOut = requestId;
    }

#ifdef KERYTHING_ENABLE_LOGGING
    std::cout << "GUI: ListKnownDevices request sent requestId=" << requestId << "\n";
#endif
    return true;
}

void AppController::handleKnownDevicesUpdated(quint32 requestId, const std::vector<BlockDevice>& blockDevices)
{
    const bool manualRefresh = manualRefreshKnownDeviceRequestIds_.remove(requestId) > 0;
    const bool firstSnapshot = !hasReceivedKnownDevices_;
    const std::vector<BlockDevice> previousKnownDevices = knownDevices_;

    knownDevices_ = blockDevices;
    hasReceivedKnownDevices_ = true;
    invalidatePersistenceDirCache();

    // The first run device picket dialog should be shown before preferences are updated with known devices,
    // otherwise the dialog can't tell the difference between devices with existing preferences and new devices.
    maybeShowFirstRunDevicePicker(blockDevices);
    preferences_.updateKnownDevices(blockDevices);
    updateIndexedDeviceRuntimeStates(blockDevices);
    addReadyLoadedIndexesToLiveUpdates();

    for (const BlockDevice& previousDevice : previousKnownDevices) {
        if (previousDevice.deviceId.isEmpty()) {
            continue;
        }

        const bool stillKnown = std::ranges::any_of(
            blockDevices,
            [&previousDevice](const BlockDevice& currentDevice) {
                return currentDevice.deviceId == previousDevice.deviceId;
            }
        );

        if (stillKnown) {
            continue;
        }

        const auto preference = preferences_.indexedDevicePreference(previousDevice.deviceId);

        indexController_->updateDeviceRuntimeStateByDeviceId(
            previousDevice.deviceId,
            false,
            !preference || preference->showOfflineResults
        );

#ifdef KERYTHING_ENABLE_LOGGING
        std::cout << "GUI: marked missing known device as unmounted"
                  << " deviceId=" << previousDevice.deviceId.toStdString()
                  << " previousMountPoint=" << previousDevice.primaryMountPoint.toStdString()
                  << "\n";
#endif
    }

    syncLiveUpdateDevices();
    updateOpenPreferencesDialog();
    Q_EMIT indexesChanged();

#ifdef KERYTHING_ENABLE_LOGGING
    for (const auto& blockDevice : blockDevices) {
        std::cout << "GUI: received known device devNode=" << blockDevice.devNode.toStdString()
                  << " fsType=" << blockDevice.fsType.toStdString()
                  << " label=" << blockDevice.label.toStdString()
                  << " diskModel=" << blockDevice.diskModel.toStdString()
                  << " uuid=" << blockDevice.uuid.toStdString()
                  << " partuuid=" << blockDevice.partuuid.toStdString()
                  << " deviceId=" << blockDevice.deviceId.toStdString()
                  << " mounted=" << (blockDevice.mounted ? "true" : "false")
                  << " primaryMountPoint=" << blockDevice.primaryMountPoint.toStdString()
                  << " enabled=" << (preferences_.isDeviceEnabled(blockDevice.deviceId) ? "true" : "false")
                  << "\n";
    }
#endif

    if (manualRefresh) {
        const qsizetype scansStarted = scanEnabledKnownDevices(blockDevices, false);

        if (scansStarted == 0) {
            requestWindowStatusMessage(
                QStringLiteral("No indexes needed refreshing."),
                5000
            );
        } else {
            requestWindowStatusMessage(
                scansStarted == 1
                    ? QStringLiteral("Refreshing index for 1 device…")
                    : QStringLiteral("Refreshing indexes for %1 devices…").arg(scansStarted),
                3000
            );
        }
    } else if (firstSnapshot) {
        /*
         * Initial startup behavior: scan enabled devices that are currently eligible.
         */
        scanEnabledKnownDevices(blockDevices, true);
    } else {
        /*
         * Later daemon-pushed updates: scan only important transitions.
         */
        scanEnabledKnownDevices(
            devicesNeedingScanAfterKnownDeviceUpdate(previousKnownDevices, blockDevices),
            false
        );
    }

    requestRefreshAllWindows();
}

void AppController::maybeShowFirstRunDevicePicker(const std::vector<BlockDevice>& blockDevices) {
    if (preferences_.initialDeviceSelectionCompleted()) {
        return;
    }

    if (blockDevices.empty()) {
#ifdef KERYTHING_ENABLE_LOGGING
        std::cout << "GUI: no supported devices found during first-run selection\n";
#endif
        // preferences_.setInitialDeviceSelectionCompleted(true);
        return;
    }

    DevicePickerDialog dialog(
        blockDevices,
        preferences_,
        windows_.isEmpty() ? nullptr : windows_.first().data()
    );
    const int result = dialog.exec();

    if (result != QDialog::Accepted) {
#ifdef KERYTHING_ENABLE_LOGGING
        std::cout << "GUI: first-run device selection skipped by user\n";
#endif
        preferences_.setInitialDeviceSelectionCompleted(true);
        return;
    }

    const QStringList selectedDeviceIds = dialog.selectedDeviceIds();

    for (const BlockDevice& blockDevice : blockDevices) {
        const bool enabled = selectedDeviceIds.contains(blockDevice.deviceId);
        preferences_.setDeviceEnabled(blockDevice, enabled);

#ifdef KERYTHING_ENABLE_LOGGING
        std::cout << "GUI: first-run device selection deviceId="
                  << blockDevice.deviceId.toStdString()
                  << " enabled=" << (enabled ? "true" : "false")
                  << "\n";
#endif
    }

    preferences_.setInitialDeviceSelectionCompleted(true);
}

qsizetype AppController::scanEnabledKnownDevices(
    const std::vector<BlockDevice>& blockDevices,
    bool respectRefreshOnStartupPreference
) {
    if (!daemonClient_ || !daemonClient_->isReady()) {
        return 0;
    }

    qsizetype scansStarted = 0;

    for (const BlockDevice& blockDevice : blockDevices) {
        if (!preferences_.isDeviceEnabled(blockDevice.deviceId)) {
            continue;
        }

        if (activeScanDeviceIds_.contains(blockDevice.deviceId)) {
#ifdef KERYTHING_ENABLE_LOGGING
            std::cout << "GUI: skipping scan because device is already queued/scanning deviceId="
                      << blockDevice.deviceId.toStdString()
                      << "\n";
#endif
            continue;
        }

        const auto preference = preferences_.indexedDevicePreference(blockDevice.deviceId);

        if (respectRefreshOnStartupPreference &&
            preference &&
            !preference->refreshOnStartup &&
            preference->saveIndexToDisk &&
            indexPersistenceManager_ &&
            indexPersistenceManager_->hasSavedIndex(blockDevice.deviceId)) {
#ifdef KERYTHING_ENABLE_LOGGING
            std::cout << "GUI: skipping startup scan because saved index is available and refreshOnStartup=false"
                      << " deviceId=" << blockDevice.deviceId.toStdString()
                      << "\n";
#endif
            continue;
        }

        if (!blockDevice.mounted) {
            const bool canScanUnmounted = DeviceCapabilities::deviceSupportsUnmountedScanning(blockDevice);
            const bool scanWhenUnmounted =
                canScanUnmounted && preference && preference->scanWhenUnmounted;

            if (!scanWhenUnmounted) {
#ifdef KERYTHING_ENABLE_LOGGING
                std::cout << "GUI: skipping enabled device because it cannot currently be scanned deviceId="
                          << blockDevice.deviceId.toStdString()
                          << " mounted=false"
                          << " fsType=" << blockDevice.fsType.toStdString()
                          << " canScanUnmounted=" << (canScanUnmounted ? "true" : "false")
                          << "\n";
#endif
                continue;
            }
        }

        const QByteArray payload = Protocol::makeScanDevicePayload(blockDevice.deviceId);

        quint32 requestId = 0;
        if (!daemonClient_->sendRequest(Protocol::MessageType::ScanDevice, payload, &requestId)) {
            std::cerr << "GUI: failed to send ScanDevice request for deviceId="
                      << blockDevice.deviceId.toStdString()
                      << "\n";
            continue;
        }

        scanRequestDeviceIds_.insert(requestId, blockDevice.deviceId);
        activeScanDeviceIds_.insert(blockDevice.deviceId);
        ++scansStarted;

#ifdef KERYTHING_ENABLE_LOGGING
        std::cout << "GUI: ScanDevice request sent requestId=" << requestId
                  << " deviceId=" << blockDevice.deviceId.toStdString()
                  << " fsType=" << blockDevice.fsType.toStdString()
                  << "\n";
#endif
    }

    return scansStarted;
}

void AppController::applyDevicePreferenceChanges(const QList<DevicePreferenceChange>& changes) {
    QStringList disabledDeviceIds;
    QStringList deviceIdsToScan;
    QStringList unmountedScanDisabledDeviceIds;

    for (const DevicePreferenceChange& change : changes) {
        if (change.becameDisabled()) {
            disabledDeviceIds << change.deviceId;
            continue;
        }

        if (change.becameEnabled()) {
            deviceIdsToScan << change.deviceId;
        }

        if (change.enabled && change.scanWhenUnmountedChanged()) {
            if (change.scanWhenUnmounted) {
                deviceIdsToScan << change.deviceId;
            } else if (!isKnownDeviceMounted(change.deviceId)) {
                unmountedScanDisabledDeviceIds << change.deviceId;
            }
        }

        if (change.enabled && change.showOfflineResultsChanged()) {
            if (const std::optional<BlockDevice> blockDevice = knownDeviceById(change.deviceId)) {
                updateIndexedDeviceRuntimeState(*blockDevice);
            } else {
                indexController_->updateDeviceRuntimeStateByDeviceId(
                    change.deviceId,
                    false,
                    change.showOfflineResults
                );
            }
        }

        if (change.enabled && change.liveUpdatesEnabledChanged()) {
            if (!change.liveUpdatesEnabled) {
                removeLiveUpdateIndexedDevice(change.deviceId);
                markIndexLiveUpdatesNotContinuous(
                    change.deviceId,
                    IndexStaleReason::LiveUpdatesDisabled
                );
            }
            else if (deviceSupportsLiveUpdates(change.deviceId)) {
                if (change.refreshIndexBeforeEnablingLiveUpdates) {
                    if (requestScanForDeviceId(change.deviceId)) {
                        requestWindowStatusMessage(
                            QStringLiteral("Refreshing index before enabling live updates…"),
                            3000
                        );
                    } else {
                        syncLiveUpdateDevices();
                    }
                } else {
                    bool hasReadyIndex = false;

                    for (const IndexSummary& summary : indexSummaries()) {
                        if (summary.deviceId == change.deviceId && summary.ready) {
                            hasReadyIndex = true;
                            break;
                        }
                    }

                    if (hasReadyIndex) {
                        addLiveUpdateIndexedDevice(change.deviceId);
                    } else {
                        syncLiveUpdateDevices();
                    }
                }
            }
        }
    }

    disabledDeviceIds.removeDuplicates();
    deviceIdsToScan.removeDuplicates();
    unmountedScanDisabledDeviceIds.removeDuplicates();

    for (const QString& disabledDeviceId : disabledDeviceIds) {
        cancelActiveScansForDevice(disabledDeviceId, true);
        removeLiveUpdateIndexedDevice(disabledDeviceId);

#ifdef KERYTHING_ENABLE_LOGGING
        std::cout << "GUI: disabled indexed device deviceId="
                  << disabledDeviceId.toStdString()
                  << "\n";
#endif
    }

    for (const QString& deviceId : unmountedScanDisabledDeviceIds) {
        cancelActiveScansForDevice(deviceId, false);

        if (const std::optional<BlockDevice> blockDevice = knownDeviceById(deviceId)) {
            updateIndexedDeviceRuntimeState(*blockDevice);
        }

#ifdef KERYTHING_ENABLE_LOGGING
        std::cout << "GUI: cancelled unmounted scan because scanWhenUnmounted was disabled deviceId="
                  << deviceId.toStdString()
                  << "\n";
#endif
    }

    std::vector<BlockDevice> devicesToScan;

    for (const BlockDevice& blockDevice : knownDevices_) {
        if (deviceIdsToScan.contains(blockDevice.deviceId)) {
            updateIndexedDeviceRuntimeState(blockDevice);
            devicesToScan.push_back(blockDevice);
        }
    }

    scanEnabledKnownDevices(devicesToScan, false);
    requestRefreshAllWindows();
}

void AppController::cancelActiveScansForDevice(const QString& deviceId, bool removeDeviceIndex)
{
    if (deviceId.isEmpty()) {
        return;
    }

    QList<quint32> requestIdsToCancel;

    for (auto it = scanRequestDeviceIds_.cbegin(); it != scanRequestDeviceIds_.cend(); ++it) {
        if (it.value() == deviceId) {
            requestIdsToCancel << it.key();
        }
    }

    for (const quint32 requestId : requestIdsToCancel) {
        if (daemonClient_) {
            daemonClient_->cancelRequest(requestId);
        }

        takeTrackedScanDeviceId(requestId, deviceId);
        indexController_->removeDeviceByRequestId(requestId);
    }

    activeScanDeviceIds_.remove(deviceId);

    if (removeDeviceIndex) {
        indexController_->removeDeviceByDeviceId(deviceId);
        removeLiveUpdateIndexedDevice(deviceId);
    }
}

std::optional<BlockDevice> AppController::knownDeviceById(const QString& deviceId) const
{
    if (deviceId.isEmpty()) {
        return std::nullopt;
    }

    for (const BlockDevice& blockDevice : knownDevices_) {
        if (blockDevice.deviceId == deviceId) {
            return blockDevice;
        }
    }

    return std::nullopt;
}

void AppController::updateIndexedDeviceRuntimeState(const BlockDevice& blockDevice)
{
    const auto preference = preferences_.indexedDevicePreference(blockDevice.deviceId);

    indexController_->updateDeviceRuntimeStateByDeviceId(
        blockDevice.deviceId,
        blockDevice.mounted,
        !preference || preference->showOfflineResults,
        blockDevice.mountPoints,
        blockDevice.primaryMountPoint,
        blockDevice.mounts
    );
}

void AppController::updateIndexedDeviceRuntimeStates(const std::vector<BlockDevice>& blockDevices)
{
    for (const BlockDevice& blockDevice : blockDevices) {
        updateIndexedDeviceRuntimeState(blockDevice);
    }
}

std::vector<BlockDevice> AppController::devicesNeedingScanAfterKnownDeviceUpdate(
    const std::vector<BlockDevice>& oldDevices,
    const std::vector<BlockDevice>& newDevices) const
{
    QHash<QString, BlockDevice> oldByDeviceId;

    for (const BlockDevice& oldDevice : oldDevices) {
        if (!oldDevice.deviceId.isEmpty()) {
            oldByDeviceId.insert(oldDevice.deviceId, oldDevice);
        }
    }

    std::vector<BlockDevice> out;

    for (const BlockDevice& newDevice : newDevices) {
        if (newDevice.deviceId.isEmpty()) {
            continue;
        }

        if (!preferences_.isDeviceEnabled(newDevice.deviceId)) {
            continue;
        }

        const bool wasKnown = oldByDeviceId.contains(newDevice.deviceId);
        const bool wasMounted = wasKnown && oldByDeviceId.value(newDevice.deviceId).mounted;
        const bool becameMounted = newDevice.mounted && !wasMounted;
        const bool appearedMounted = !wasKnown && newDevice.mounted;

        if (becameMounted || appearedMounted) {
            out.push_back(newDevice);

#ifdef KERYTHING_ENABLE_LOGGING
            std::cout << "GUI: scheduling scan for device transition deviceId="
                      << newDevice.deviceId.toStdString()
                      << " becameMounted=" << (becameMounted ? "true" : "false")
                      << " appearedMounted=" << (appearedMounted ? "true" : "false")
                      << "\n";
#endif
        }
    }

    return out;
}

bool AppController::isKnownDeviceMounted(const QString& deviceId) const
{
    const std::optional<BlockDevice> blockDevice = knownDeviceById(deviceId);
    return blockDevice && blockDevice->mounted;
}

bool AppController::deviceSupportsLiveUpdates(const QString& deviceId) const
{
    const std::optional<BlockDevice> blockDevice = knownDeviceById(deviceId);

    if (blockDevice) {
        return DeviceCapabilities::deviceSupportsLiveUpdates(*blockDevice);
    }

    const std::optional<IndexedDevicePreference> preference =
        preferences_.indexedDevicePreference(deviceId);

    return preference && DeviceCapabilities::preferenceSupportsLiveUpdates(*preference);
}

bool AppController::requestScanForDeviceId(const QString& deviceId)
{
    if (deviceId.isEmpty()) {
        return false;
    }

    if (!daemonClient_ || !daemonClient_->isReady()) {
        requestWindowStatusMessage(
            QStringLiteral("Cannot refresh index: daemon is not ready."),
            5000
        );
        return false;
    }

    if (activeScanDeviceIds_.contains(deviceId)) {
#ifdef KERYTHING_ENABLE_LOGGING
        std::cout << "GUI: skipping requested scan because device is already queued/scanning deviceId="
                  << deviceId.toStdString()
                  << "\n";
#endif
        return true;
    }

    const std::optional<BlockDevice> blockDevice = knownDeviceById(deviceId);
    if (!blockDevice) {
        requestWindowStatusMessage(
            QStringLiteral("Cannot refresh index: device is no longer known."),
            5000
        );
        return false;
    }

    if (!preferences_.isDeviceEnabled(deviceId)) {
        return false;
    }

    const std::optional<IndexedDevicePreference> preference =
        preferences_.indexedDevicePreference(deviceId);

    if (!blockDevice->mounted) {
        const bool canScanUnmounted = DeviceCapabilities::deviceSupportsUnmountedScanning(*blockDevice);
        const bool scanWhenUnmounted =
            canScanUnmounted && preference && preference->scanWhenUnmounted;

        if (!scanWhenUnmounted) {
            requestWindowStatusMessage(
                canScanUnmounted
                    ? QStringLiteral("Cannot refresh index: device is not mounted.")
                    : QStringLiteral("Cannot refresh index: this filesystem must be mounted to scan."),
                5000
            );
            return false;
        }
    }

    const QByteArray payload = Protocol::makeScanDevicePayload(deviceId);

    quint32 requestId = 0;
    if (!daemonClient_->sendRequest(Protocol::MessageType::ScanDevice, payload, &requestId)) {
        std::cerr << "GUI: failed to send ScanDevice request for deviceId="
                  << deviceId.toStdString()
                  << "\n";
        return false;
    }

    scanRequestDeviceIds_.insert(requestId, deviceId);
    activeScanDeviceIds_.insert(deviceId);

#ifdef KERYTHING_ENABLE_LOGGING
    std::cout << "GUI: ScanDevice request sent requestId=" << requestId
              << " deviceId=" << deviceId.toStdString()
              << " fsType=" << blockDevice->fsType.toStdString()
              << "\n";
#endif

    return true;
}

bool AppController::validateScanDeviceId(quint32 requestId, const QString& actualDeviceId, const char* eventName) const {
    const QString expectedDeviceId = scanRequestDeviceIds_.value(requestId);

    if (expectedDeviceId.isEmpty()) {
        std::cerr << "GUI: " << eventName
                  << " for unknown scan requestId=" << requestId
                  << " actualDeviceId=" << actualDeviceId.toStdString()
                  << "\n";
        return false;
    }

    if (expectedDeviceId != actualDeviceId) {
        std::cerr << "GUI: " << eventName
                  << " deviceId mismatch for requestId=" << requestId
                  << " expectedDeviceId=" << expectedDeviceId.toStdString()
                  << " actualDeviceId=" << actualDeviceId.toStdString()
                  << "\n";
        return false;
    }

    return true;
}

QString AppController::takeTrackedScanDeviceId(quint32 requestId, const QString& fallbackDeviceId) {
    QString deviceId = scanRequestDeviceIds_.take(requestId);

    if (deviceId.isEmpty()) {
        deviceId = fallbackDeviceId;
    }

    if (!deviceId.isEmpty()) {
        activeScanDeviceIds_.remove(deviceId);
    }

    return deviceId;
}

void AppController::addLiveUpdateIndexedDevice(const QString& deviceId)
{
    if (deviceId.isEmpty()) {
        return;
    }

    if (!liveUpdatesEnabledForDevice(deviceId)) {
        return;
    }

    if (liveUpdateIndexedDeviceIds_.contains(deviceId)) {
        return;
    }

    liveUpdateIndexedDeviceIds_.insert(deviceId);
    syncLiveUpdateDevices();
}

void AppController::removeLiveUpdateIndexedDevice(const QString& deviceId)
{
    if (deviceId.isEmpty()) {
        return;
    }

    if (liveUpdateIndexedDeviceIds_.remove(deviceId) == 0) {
        return;
    }

    syncLiveUpdateDevices();
}

void AppController::addReadyLoadedIndexesToLiveUpdates()
{
    if (!indexController_) {
        return;
    }

    for (const IndexSummary& summary : indexSummaries()) {
        if (!summary.ready || summary.deviceId.isEmpty()) {
            continue;
        }

        addLiveUpdateIndexedDevice(summary.deviceId);
    }
}

void AppController::markIndexLiveUpdatesNotContinuous(
    const QString& deviceId,
    IndexStaleReason reason
) {
    if (!indexController_ || deviceId.isEmpty()) {
        return;
    }

    if (indexController_->addStaleReasonByDeviceId(deviceId, reason)) {
        updateOpenPreferencesDialog();
        Q_EMIT indexesChanged();
    }
}

void AppController::markLiveUpdateFailure(const QString& deviceId)
{
    markIndexLiveUpdatesNotContinuous(
        deviceId,
        IndexStaleReason::LiveUpdateFailure
    );
}

bool AppController::liveUpdatesEnabledForDevice(const QString& deviceId) const
{
    if (deviceId.isEmpty()) {
        return false;
    }

    const std::optional<BlockDevice> blockDevice = knownDeviceById(deviceId);
    if (!blockDevice || !blockDevice->mounted) {
        return false;
    }

    if (!DeviceCapabilities::deviceSupportsLiveUpdates(*blockDevice)) {
        return false;
    }

    const std::optional<IndexedDevicePreference> preference =
        preferences_.indexedDevicePreference(deviceId);

    return !preference || preference->liveUpdatesEnabled;
}

void AppController::syncLiveUpdateDevices()
{
    if (!daemonClient_ || !daemonClient_->isReady()) {
        return;
    }

    QStringList deviceIds;
    QSet<QString> unsupportedDeviceIds;

    for (const QString& deviceId : liveUpdateIndexedDeviceIds_) {
        if (liveUpdatesEnabledForDevice(deviceId)) {
            deviceIds << deviceId;
        } else {
            unsupportedDeviceIds.insert(deviceId);
        }
    }

    for (const QString& deviceId : unsupportedDeviceIds) {
        liveUpdateIndexedDeviceIds_.remove(deviceId);
    }

    deviceIds.removeDuplicates();
    deviceIds.removeAll(QString{});

    if (!daemonClient_->setLiveUpdateDevices(deviceIds)) {
        std::cerr << "GUI: failed to send live update device subscription\n";
    }
}
