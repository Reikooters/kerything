// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026  Reikooters <https://github.com/Reikooters>

#ifndef KERYTHING_SOCKETFRAMER_H
#define KERYTHING_SOCKETFRAMER_H

#include <QtCore/QByteArray>

#include "Protocol.h"

class SocketFramer {
public:
    void append(const QByteArray& data);
    bool tryTake(Protocol::MessageFrame& frame, Protocol::FrameParseStatus* statusOut = nullptr);
    void clear();
    [[nodiscard]] bool hasBufferedData() const noexcept;

private:
    void compact();
    void compactIfNeeded();

    QByteArray buffer_;
    qsizetype readOffset_ = 0;
};

#endif //KERYTHING_SOCKETFRAMER_H
