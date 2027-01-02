// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026  Reikooters <https://github.com/Reikooters>

#include "DaemonClient.h"

#include <QDataStream>
#include <QElapsedTimer>
#include <QSignalBlocker>
#include <algorithm>
#include <iostream>

#include "AppController.h"
#include "FileRecord.h"

DaemonClient::DaemonClient(AppController* controller, QObject* parent)
    : QObject(parent),
      controller_(controller)
{
    socket_.setReadBufferSize(8 * 1024 * 1024);

    connect(&socket_, &QLocalSocket::connected, this, &DaemonClient::onConnected);
    connect(&socket_, &QLocalSocket::disconnected, this, &DaemonClient::onDisconnected);
    connect(&socket_, &QLocalSocket::readyRead, this, &DaemonClient::onReadyRead);
    connect(&socket_, &QLocalSocket::bytesWritten, this, &DaemonClient::onBytesWritten);
    connect(&socket_, &QLocalSocket::errorOccurred, this, &DaemonClient::onError);

    reconnectTimer_.setSingleShot(true);
    connect(&reconnectTimer_, &QTimer::timeout,
            this, &DaemonClient::tryConnect);

    drainTimer_.setSingleShot(true);
    drainTimer_.setInterval(0);
    connect(&drainTimer_, &QTimer::timeout,
            this, &DaemonClient::drainIncomingData);

    tryConnect();
}

DaemonClient::~DaemonClient() {
    shuttingDown_ = true;
    reconnectTimer_.stop();
    drainTimer_.stop();
    connected_ = false;
    ready_ = false;

    if (socket_.state() != QLocalSocket::UnconnectedState) {
        socket_.disconnectFromServer();
        socket_.abort();
    }
}

[[nodiscard]] bool DaemonClient::isConnected() const noexcept
{
    if (shuttingDown_) {
        return false;
    }

    return connected_;
}

[[nodiscard]] bool DaemonClient::isReady() const noexcept
{
    if (shuttingDown_) {
        return false;
    }

    return ready_;
}

bool DaemonClient::sendRequest(Protocol::MessageType type, const QByteArray& payload, quint32* requestIdOut)
{
    if (shuttingDown_) {
        return false;
    }

    if (nextRequestId_ == 0) {
        nextRequestId_ = 1;
    }
    const quint32 requestId = nextRequestId_++;

    if (requestIdOut) {
        *requestIdOut = requestId;
    }

    return enqueueFramedMessage(Protocol::packMessage(type, requestId, payload));
}

bool DaemonClient::cancelRequest(quint32 requestId)
{
    if (shuttingDown_ || requestId == 0) {
        return false;
    }

    return enqueueFramedMessage(
        Protocol::packMessage(Protocol::MessageType::CancelRequest, requestId, {})
    );
}

bool DaemonClient::enqueueFramedMessage(QByteArray frame)
{
    if (shuttingDown_ || frame.isEmpty()) {
        return false;
    }

    outgoingQueue_.enqueue(PendingWrite{std::move(frame), 0});

    if (!connected_ || !ready_) {
        return true;
    }

    return flushOutgoingQueue();
}

bool DaemonClient::setLiveUpdateDevices(const QStringList& deviceIds)
{
    QStringList normalized = deviceIds;
    normalized.removeDuplicates();
    normalized.removeAll(QString{});

    return sendRequest(
        Protocol::MessageType::SetLiveUpdateDevices,
        Protocol::makeSetLiveUpdateDevicesPayload(normalized)
    );
}

void DaemonClient::tryConnect()
{
    if (shuttingDown_) {
        return;
    }

    if (connected_) {
        return;
    }

    if (socket_.state() != QLocalSocket::UnconnectedState) {
        socket_.abort();
    }

    socket_.connectToServer(Protocol::ServerName);
}

void DaemonClient::onConnected()
{
    if (shuttingDown_) {
        return;
    }

    setConnectedState(true);

#ifdef KERYTHING_ENABLE_LOGGING
    std::cout << "Connected to daemon transport\n";
#endif
}

void DaemonClient::onDisconnected()
{
    if (shuttingDown_) {
        return;
    }

    drainRemainingBeforeDisconnect();
    if (shuttingDown_) {
        return;
    }

    if (connected_ || ready_) {
        resetConnectionState();
    }
    scheduleReconnect();
}

void DaemonClient::onReadyRead()
{
    if (shuttingDown_ || !connected_ || drainTimer_.isActive()) {
        return;
    }

    drainIncomingData();
}

void DaemonClient::onBytesWritten(qint64 bytes)
{
    Q_UNUSED(bytes);

    if (!outgoingQueue_.isEmpty()) {
        flushOutgoingQueue();
    }
}

void DaemonClient::drainIncomingData()
{
    if (shuttingDown_ || !connected_) {
        return;
    }

    static constexpr qint64 MaxSocketReadChunkBytes = 4 * 1024 * 1024;
    static constexpr int MaxFramesPerSlice = 8;
    static constexpr qint64 MaxSliceMs = 8;

    QElapsedTimer sliceTimer;
    sliceTimer.start();

    Protocol::MessageFrame frame;
    int framesProcessed = 0;
    bool yieldedEarly = false;

    while (!shuttingDown_ && connected_) {
        Protocol::FrameParseStatus status = Protocol::FrameParseStatus::Incomplete;
        if (framer_.tryTake(frame, &status)) {
            handleMessage(frame.header, frame.payload);
            ++framesProcessed;

            if (shuttingDown_ || !connected_) {
                return;
            }

            if (framesProcessed >= MaxFramesPerSlice || sliceTimer.elapsed() >= MaxSliceMs) {
                yieldedEarly = true;
                break;
            }

            continue;
        }

        if (status != Protocol::FrameParseStatus::Incomplete) {
            std::cerr << "Daemon protocol framing error status="
                      << static_cast<unsigned>(status) << "\n";
            resetConnectionState();
            scheduleReconnect();
            return;
        }

        const qint64 available = socket_.bytesAvailable();
        if (available <= 0) {
            break;
        }

        const QByteArray chunk = socket_.read(std::min<qint64>(available, MaxSocketReadChunkBytes));
        if (chunk.isEmpty()) {
            break;
        }

        framer_.append(chunk);

        if (sliceTimer.elapsed() >= MaxSliceMs) {
            yieldedEarly = true;
            break;
        }
    }

    if (!shuttingDown_ && connected_ && yieldedEarly && !drainTimer_.isActive()) {
        drainTimer_.start();
    }
}

void DaemonClient::drainRemainingBeforeDisconnect()
{
    if (shuttingDown_ || !connected_) {
        return;
    }

    drainTimer_.stop();

    // Drain any bytes and complete frames already delivered before tearing down
    // connection state, so a disconnect right after ScanCompleted cannot drop it.
    Protocol::MessageFrame frame;
    while (!shuttingDown_ && connected_) {
        Protocol::FrameParseStatus status = Protocol::FrameParseStatus::Incomplete;
        if (framer_.tryTake(frame, &status)) {
            handleMessage(frame.header, frame.payload);
            continue;
        }

        if (status != Protocol::FrameParseStatus::Incomplete) {
            break;
        }

        if (socket_.bytesAvailable() <= 0) {
            break;
        }

        const QByteArray remaining = socket_.readAll();
        if (remaining.isEmpty()) {
            break;
        }

        framer_.append(remaining);
    }
}

void DaemonClient::onError(QLocalSocket::LocalSocketError error)
{
    if (shuttingDown_) {
        return;
    }

    // Connection failures and runtime disconnects both funnel through here.
    // Don't spam the log if the daemon simply isn't up yet; just retry.
    if (!connected_) {
        scheduleReconnect();
        return;
    }

    if (error == QLocalSocket::PeerClosedError) {
        drainRemainingBeforeDisconnect();
        if (shuttingDown_) {
            return;
        }
    }

    std::cerr << "Daemon socket error: "
              << socket_.errorString().toStdString()
              << "\n";

    if (connected_ || ready_) {
        resetConnectionState();
    }
    scheduleReconnect();
}

bool DaemonClient::flushOutgoingQueue()
{
    if (shuttingDown_ || !connected_ || !ready_ ||
        socket_.state() != QLocalSocket::ConnectedState ||
        !socket_.isWritable()) {
        return false;
    }

    while (!outgoingQueue_.isEmpty()) {
        PendingWrite& front = outgoingQueue_.head();
        const qsizetype remaining = front.bytes.size() - front.offset;

        if (remaining <= 0) {
            outgoingQueue_.dequeue();
            continue;
        }

        const qint64 written = socket_.write(front.bytes.constData() + front.offset, remaining);
        if (written <= 0) {
            std::cerr << "Daemon socket write error: "
                      << socket_.errorString().toStdString()
                      << "\n";
            // A zero-byte write may never produce bytesWritten. Fail closed
            // rather than leave the head of the queue stalled indefinitely.
            if (connected_ || ready_) {
                resetConnectionState();
            }
            scheduleReconnect();
            return false;
        }

        front.offset += static_cast<qsizetype>(written);
        if (front.offset < front.bytes.size()) {
            return true;
        }

        outgoingQueue_.dequeue();
    }

    return true;
}

void DaemonClient::resetConnectionState()
{
    drainTimer_.stop();
    // Close and discard old data before notifying observers. Their slots may
    // enqueue fresh requests for the next connection.
    {
        const QSignalBlocker blocker(&socket_);
        socket_.abort();
    }
    framer_.clear();
    outgoingQueue_.clear();

    setReadyState(false);
    setConnectedState(false);
}

void DaemonClient::setConnectedState(bool connected)
{
    if (connected_ == connected) {
        return;
    }

    connected_ = connected;
    Q_EMIT connectedChanged(connected_);

    if (connected_) {
        Q_EMIT daemonAvailable();
    } else {
        Q_EMIT daemonUnavailable();
    }
}

void DaemonClient::setReadyState(bool ready)
{
    if (ready_ == ready) {
        return;
    }

    ready_ = ready;
    Q_EMIT readyChanged(ready_);

    if (ready_) {
        Q_EMIT daemonReady();
        flushOutgoingQueue();
    }
}

void DaemonClient::scheduleReconnect()
{
    if (shuttingDown_) {
        return;
    }

    if (connected_) {
        return;
    }

    if (!reconnectTimer_.isActive()) {
        reconnectTimer_.start(1000);
    }
}

void DaemonClient::handleMessage(const Protocol::MessageHeader& header, const QByteArray& payload)
{
    const auto type = static_cast<Protocol::MessageType>(header.type);

    switch (type) {
        case Protocol::MessageType::Ready:
            handleReadyMessage(header, payload);
            break;

        case Protocol::MessageType::ScanStarted:
            handleScanStarted(header, payload);
            break;

        case Protocol::MessageType::ScanProgress:
            handleScanProgress(header, payload);
            break;

        case Protocol::MessageType::ScanIndexResultFileRecordChunk:
            handleScanIndexResultFileRecordChunk(header, payload);
            break;

        case Protocol::MessageType::ScanIndexResultFileRecordNamespaceChunk:
            handleScanIndexResultFileRecordNamespaceChunk(header, payload);
            break;

        case Protocol::MessageType::ScanIndexResultStringPoolChunk:
            handleScanIndexResultStringPoolChunk(header, payload);
            break;

        case Protocol::MessageType::ScanCompleted:
            handleScanCompleted(header, payload);
            break;

        case Protocol::MessageType::ScanCancelled:
            handleScanCancelled(header, payload);
            break;

        case Protocol::MessageType::KnownDevices:
            handleKnownDevices(header, payload);
            break;

        case Protocol::MessageType::LiveUpdateBatch:
            handleLiveUpdateBatch(header, payload);
            break;

        case Protocol::MessageType::LiveUpdateStatusChanged:
            handleLiveUpdateStatusChanged(header, payload);
            break;

        case Protocol::MessageType::LiveUpdateOperationBatch:
            handleLiveUpdateOperationBatch(header, payload);
            break;

        case Protocol::MessageType::Error:
            handleErrorMessage(header, payload);
            break;

        default:
            std::cerr << "Unknown message type: " << header.type << "\n";
            break;
    }
}

void DaemonClient::handleReadyMessage(const Protocol::MessageHeader&, const QByteArray& payload)
{
    QDataStream in(payload);
    in.setByteOrder(QDataStream::BigEndian);
    in.setVersion(QDataStream::Qt_6_0);

    quint16 protocolVersion = 0;
    bool daemonReady = false;

    in >> protocolVersion >> daemonReady;

    if (in.status() != QDataStream::Ok) {
        std::cerr << "Malformed READY payload\n";
        socket_.disconnectFromServer();
        return;
    }

#ifdef KERYTHING_ENABLE_LOGGING
    std::cout << "Received READY response: ProtocolVersion="
              << protocolVersion
              << ", ReadyState="
              << daemonReady
              << "\n";
#endif

    if (protocolVersion != Protocol::Version) {
        std::cerr << "Protocol version mismatch: expected "
                  << Protocol::Version
                  << ", got "
                  << protocolVersion
                  << "\n";

        resetConnectionState();
        socket_.disconnectFromServer();
        socket_.abort();
        return;
    }

    if (daemonReady) {
        setReadyState(true);
#ifdef KERYTHING_ENABLE_LOGGING
        std::cout << "Daemon is ready\n";
#endif
    } else {
#ifdef KERYTHING_ENABLE_LOGGING
        std::cout << "Daemon is connected but not ready yet\n";
#endif
        setReadyState(false);
    }
}

void DaemonClient::handleScanStarted(const Protocol::MessageHeader& header, const QByteArray& payload)
{
    QDataStream in(payload);
    in.setByteOrder(QDataStream::BigEndian);
    in.setVersion(QDataStream::Qt_6_0);

    QString deviceId;
    QString devNode;
    QString fsType;
    QString label;
    QStringList mountPoints;
    QString primaryMountPoint;

    in >> deviceId
       >> devNode
       >> fsType
       >> label
       >> mountPoints
       >> primaryMountPoint;

    if (in.status() != QDataStream::Ok) {
        std::cerr << "Malformed ScanStarted payload\n";
        return;
    }

#ifdef KERYTHING_ENABLE_LOGGING
    std::cout << "Scan started for requestId=" << header.requestId
              << " deviceId=" << deviceId.toStdString()
              << " devNode=" << devNode.toStdString()
              << " fsType=" << fsType.toStdString()
              << " label=" << label.toStdString()
              << " primaryMountPoint=" << primaryMountPoint.toStdString()
              << "\n";
#endif

    Q_EMIT scanStarted(
        header.requestId,
        deviceId,
        devNode,
        fsType,
        label,
        mountPoints,
        primaryMountPoint
    );
}

void DaemonClient::handleScanProgress(const Protocol::MessageHeader& header, const QByteArray& payload)
{
    const std::optional<Protocol::ScanProgress> progress =
        Protocol::parseScanProgressPayload(payload);

    if (!progress) {
        std::cerr << "Malformed ScanProgress payload\n";
        return;
    }

#ifdef KERYTHING_ENABLE_LOGGING
    std::cout << "Scan progress requestId=" << header.requestId
              << " phase=" << progress->phase.toStdString()
              << " processed=" << progress->processed
              << " total=" << progress->total
              << " unit=" << progress->unit.toStdString()
              << "\n";
#endif

    Q_EMIT scanProgress(header.requestId, *progress);
}

void DaemonClient::handleScanIndexResultFileRecordChunk(
    const Protocol::MessageHeader& header,
    const QByteArray& payload)
{
    static constexpr qsizetype CountFieldSize = sizeof(quint32);
    static constexpr qsizetype EntryWireSize = Protocol::ScanFileRecordWireSize;

    if (payload.size() < CountFieldSize) {
        std::cerr << "Malformed ScanIndexResultFileRecordChunk payload header\n";
        Q_EMIT scanFailed(
            header.requestId,
            QStringLiteral("malformed FileRecord chunk header")
        );
        return;
    }

    QDataStream in(payload);
    in.setByteOrder(QDataStream::BigEndian);
    in.setVersion(QDataStream::Qt_6_0);

    quint32 count = 0;
    in >> count;

    if (in.status() != QDataStream::Ok) {
        std::cerr << "Malformed ScanIndexResultFileRecordChunk payload header\n";
        Q_EMIT scanFailed(
            header.requestId,
            QStringLiteral("malformed FileRecord chunk header")
        );
        return;
    }

    const quint64 expectedPayloadSize =
        static_cast<quint64>(CountFieldSize) +
        static_cast<quint64>(count) * static_cast<quint64>(EntryWireSize);

    if (expectedPayloadSize != static_cast<quint64>(payload.size())) {
        std::cerr << "Invalid ScanIndexResultFileRecordChunk payload size\n";
        Q_EMIT scanFailed(
            header.requestId,
            QStringLiteral("invalid FileRecord chunk size")
        );
        return;
    }

    std::vector<FileRecord> chunk;
    chunk.reserve(count);

    for (quint32 i = 0; i < count; ++i) {
        FileRecord rec{};
        in >> rec.fsIndex
           >> rec.parentFsIndex
           >> rec.parentRecordIdx
           >> rec.size
           >> rec.modificationTime
           >> rec.nameOffset
           >> rec.nameLen
           >> rec.flags;

        if (in.status() != QDataStream::Ok) {
            std::cerr << "Malformed ScanIndexResultFileRecordChunk entry\n";
            Q_EMIT scanFailed(
                header.requestId,
                QStringLiteral("malformed FileRecord chunk entry")
            );
            return;
        }

        chunk.push_back(rec);
    }

#ifdef KERYTHING_ENABLE_LOGGING
    std::cout << "Received file record chunk requestId=" << header.requestId
              << " count=" << chunk.size() << "\n";
#endif

    Q_EMIT scanFileRecordChunkReceived(header.requestId, chunk);
}

void DaemonClient::handleScanIndexResultFileRecordNamespaceChunk(
    const Protocol::MessageHeader& header,
    const QByteArray& payload)
{
    static constexpr qsizetype CountFieldSize = sizeof(quint32);
    static constexpr qsizetype EntryWireSize = Protocol::ScanFileRecordNamespaceWireSize;

    if (payload.size() < CountFieldSize) {
        std::cerr << "Malformed ScanIndexResultFileRecordNamespaceChunk payload header\n";
        Q_EMIT scanFailed(
            header.requestId,
            QStringLiteral("malformed FileRecordNamespace chunk header")
        );
        return;
    }

    QDataStream in(payload);
    in.setByteOrder(QDataStream::BigEndian);
    in.setVersion(QDataStream::Qt_6_0);

    quint32 count = 0;
    in >> count;

    if (in.status() != QDataStream::Ok) {
        std::cerr << "Malformed ScanIndexResultFileRecordNamespaceChunk payload header\n";
        Q_EMIT scanFailed(
            header.requestId,
            QStringLiteral("malformed FileRecordNamespace chunk header")
        );
        return;
    }

    const quint64 expectedPayloadSize =
        static_cast<quint64>(CountFieldSize) +
        static_cast<quint64>(count) * static_cast<quint64>(EntryWireSize);

    if (expectedPayloadSize != static_cast<quint64>(payload.size())) {
        std::cerr << "Invalid ScanIndexResultFileRecordNamespaceChunk payload size\n";
        Q_EMIT scanFailed(
            header.requestId,
            QStringLiteral("invalid FileRecordNamespace chunk size")
        );
        return;
    }

    std::vector<FileRecordNamespace> chunk;
    chunk.reserve(count);

    for (quint32 i = 0; i < count; ++i) {
        FileRecordNamespace entry{};
        in >> entry.fsNamespace
           >> entry.parentFsNamespace;

        if (in.status() != QDataStream::Ok) {
            std::cerr << "Malformed ScanIndexResultFileRecordNamespaceChunk entry\n";
            Q_EMIT scanFailed(
                header.requestId,
                QStringLiteral("malformed FileRecordNamespace chunk entry")
            );
            return;
        }

        chunk.push_back(entry);
    }

#ifdef KERYTHING_ENABLE_LOGGING
    std::cout << "Received file record namespace chunk requestId=" << header.requestId
              << " count=" << chunk.size() << "\n";
#endif

    Q_EMIT scanFileRecordNamespaceChunkReceived(header.requestId, chunk);
}

void DaemonClient::handleScanIndexResultStringPoolChunk(
    const Protocol::MessageHeader& header,
    const QByteArray& payload)
{
#ifdef KERYTHING_ENABLE_LOGGING
    std::cout << "Received string pool chunk requestId=" << header.requestId
              << " length=" << payload.size() << "\n";
#endif

    Q_EMIT scanStringPoolChunkReceived(header.requestId, payload);
}

void DaemonClient::handleScanCompleted(const Protocol::MessageHeader& header, const QByteArray& payload)
{
    QDataStream in(payload);
    in.setByteOrder(QDataStream::BigEndian);
    in.setVersion(QDataStream::Qt_6_0);

    QString deviceId;
    QString devNode;
    QString fsType;
    in >> deviceId >> devNode >> fsType;

    if (in.status() != QDataStream::Ok) {
        std::cerr << "Malformed ScanCompleted payload\n";
        return;
    }

#ifdef KERYTHING_ENABLE_LOGGING
    std::cout << "Scan completed for requestId=" << header.requestId
              << " deviceId=" << deviceId.toStdString()
              << " devNode=" << devNode.toStdString()
              << " fsType=" << fsType.toStdString()
              << "\n";
#endif

    Q_EMIT scanCompleted(header.requestId, deviceId, devNode, fsType);
}

void DaemonClient::handleScanCancelled(const Protocol::MessageHeader& header, const QByteArray& payload)
{
    QDataStream in(payload);
    in.setByteOrder(QDataStream::BigEndian);
    in.setVersion(QDataStream::Qt_6_0);

    QString deviceId;
    in >> deviceId;

    if (in.status() != QDataStream::Ok) {
        std::cerr << "Malformed ScanCancelled payload\n";
        return;
    }

#ifdef KERYTHING_ENABLE_LOGGING
    std::cout << "Scan cancelled for requestId=" << header.requestId
              << " deviceId=" << deviceId.toStdString()
              << "\n";
#endif

    Q_EMIT scanCancelled(header.requestId, deviceId);
}

void DaemonClient::handleKnownDevices(const Protocol::MessageHeader& header, const QByteArray& payload)
{
    const std::optional<std::vector<BlockDevice>> blockDevices =
            Protocol::parseKnownDevicesPayload(payload);

    if (!blockDevices) {
        std::cerr << "Malformed KnownDevices payload\n";
        return;
    }

#ifdef KERYTHING_ENABLE_LOGGING
    std::cout << "Received block devices requestId=" << header.requestId
              << " count=" << blockDevices->size() << "\n";
#endif

    Q_EMIT knownDevices(header.requestId, *blockDevices);
}

void DaemonClient::handleLiveUpdateBatch(const Protocol::MessageHeader&, const QByteArray& payload)
{
    const auto parsed = Protocol::parseLiveUpdateBatchPayload(payload);

    if (!parsed) {
        std::cerr << "Malformed LiveUpdateBatch payload\n";
        return;
    }

    const auto& [deviceId, mountPoint, events] = *parsed;

#ifdef KERYTHING_ENABLE_LOGGING
    std::cout << "GUI: received live update batch"
              << " deviceId=" << deviceId.toStdString()
              << " mountPoint=" << mountPoint.toStdString()
              << " count=" << events.size()
              << "\n";
#endif

    Q_EMIT liveUpdateBatchReceived(deviceId, mountPoint, events);
}

void DaemonClient::handleLiveUpdateStatusChanged(const Protocol::MessageHeader&, const QByteArray& payload)
{
    const auto parsed = Protocol::parseLiveUpdateStatusChangedPayload(payload);

    if (!parsed) {
        std::cerr << "Malformed LiveUpdateStatusChanged payload\n";
        return;
    }

    const auto& [deviceId, status, reason] = *parsed;

#ifdef KERYTHING_ENABLE_LOGGING
    std::cout << "GUI: received live update status"
              << " deviceId=" << deviceId.toStdString()
              << " status=" << liveUpdateStatusToString(status).toStdString()
              << " reason=" << reason.toStdString()
              << "\n";
#endif

    Q_EMIT liveUpdateStatusChanged(deviceId, status, reason);
}

void DaemonClient::handleLiveUpdateOperationBatch(const Protocol::MessageHeader&, const QByteArray& payload)
{
    const auto parsed = Protocol::parseLiveUpdateOperationBatchPayload(payload);

    if (!parsed) {
        std::cerr << "Malformed LiveUpdateOperationBatch payload\n";
        return;
    }

    const auto& [deviceId, mountPoint, operations] = *parsed;

#ifdef KERYTHING_ENABLE_LOGGING
    std::cout << "GUI: received live update operation batch"
              << " deviceId=" << deviceId.toStdString()
              << " mountPoint=" << mountPoint.toStdString()
              << " count=" << operations.size()
              << "\n";
#endif

    Q_EMIT liveUpdateOperationBatchReceived(deviceId, mountPoint, operations);
}

void DaemonClient::handleErrorMessage(const Protocol::MessageHeader& header, const QByteArray& payload)
{
    QDataStream in(payload);
    in.setByteOrder(QDataStream::BigEndian);
    in.setVersion(QDataStream::Qt_6_0);

    QString errorText;
    in >> errorText;

    if (in.status() != QDataStream::Ok) {
        std::cerr << "Malformed Error payload\n";
        return;
    }

    std::cerr << "Server error requestId=" << header.requestId
              << ": " << errorText.toStdString() << "\n";

    Q_EMIT scanFailed(header.requestId, errorText);
}