// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026  Reikooters <https://github.com/Reikooters>

#ifndef KERYTHINGD_CLIENTCONNECTION_H
#define KERYTHINGD_CLIENTCONNECTION_H

#include "ScanJob.h"
#include "SocketFramer.h"
#include "Protocol.h"
#include "ScannerWorker.h"
#include "FileRecord.h"
#include "BlockDeviceHelper.h"
#include "LiveUpdateEvent.h"

#include <QObject>
#include <QPointer>
#include <QLocalSocket>
#include <QHash>
#include <QThread>
#include <memory>

class ClientConnection final : public QObject {
    Q_OBJECT

public:
    explicit ClientConnection(QLocalSocket* socket, QObject* parent = nullptr);
    ~ClientConnection() override;

    void sendReady();
    void sendScanStarted(
        quint32 requestId,
        const QString& deviceId,
        const QString& devNode,
        const QString& fsType,
        const QString& label,
        const QStringList& mountPoints,
        const QString& primaryMountPoint
    );
    void sendScanProgress(quint32 requestId, const Protocol::ScanProgress& progress);
    bool sendScanFileRecordChunk(quint32 requestId, const std::vector<FileRecord>& fileRecordChunk);
    bool sendScanFileRecordNamespaceChunk(quint32 requestId, const std::vector<FileRecordNamespace>& namespaceChunk);
    bool sendScanStringPoolChunk(quint32 requestId, const std::vector<char>& stringPoolChunk);
    void sendScanCompleted(quint32 requestId, const QString& deviceId, const QString& devNode, const QString& fsType);
    void sendScanCancelled(quint32 requestId, const QString& deviceId);
    void sendKnownDevices(quint32 requestId, const std::vector<BlockDevice>& devices);
    void sendLiveUpdateBatch(
        const QString& deviceId,
        const QString& mountPoint,
        const std::vector<LiveUpdateEvent>& events
    );
    void sendLiveUpdateStatusChanged(
        const QString& deviceId,
        LiveUpdateStatus status,
        const QString& reason
    );
    void sendLiveUpdateOperationBatch(
        const QString& deviceId,
        const QString& mountPoint,
        const std::vector<LiveUpdateOperation>& operations
    );
    void sendError(quint32 requestId, const QString& errorText);

    [[nodiscard]] QStringList liveUpdateDeviceIds() const;

Q_SIGNALS:
    void disconnected(ClientConnection* connection);
    void liveUpdateDevicesChanged();

private Q_SLOTS:
    void onReadyRead();
    void onSocketError(QLocalSocket::LocalSocketError error);
    void onDisconnected();

private:
    void handleFrame(const Protocol::MessageHeader& header, const QByteArray& payload);
    void handleScanDevice(quint32 requestId, const QByteArray& payload);
    void handleCancelRequest(quint32 requestId);
    void handleListKnownDevices(quint32 requestId);
    void handleSetLiveUpdateDevices(const QByteArray& payload);

    bool sendFrame(Protocol::MessageType type, quint32 requestId, const QByteArray& payload);
    QByteArray encodeFrame(Protocol::MessageType type, quint32 requestId, const QByteArray& payload) const;
    void handleWriteFailure(const QString& reason);
    void cancelAllJobs();

    QPointer<QLocalSocket> socket_;
    SocketFramer framer_;

    QThread scanThread_;
    ScannerWorker* scannerWorker_ = nullptr;

    QHash<quint32, std::shared_ptr<ScanJob>> activeJobs_;
    QStringList liveUpdateDeviceIds_;
    bool shuttingDown_ = false;
};

#endif //KERYTHINGD_CLIENTCONNECTION_H
