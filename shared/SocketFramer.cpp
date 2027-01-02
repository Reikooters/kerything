// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026  Reikooters <https://github.com/Reikooters>

#include "SocketFramer.h"

#include <cstring>

namespace {
    constexpr qsizetype CompactionMinOffset = 64 * 1024;
    constexpr qsizetype MaxRetainedCapacity = 8 * 1024 * 1024;
}

void SocketFramer::append(const QByteArray& data)
{
    if (data.isEmpty()) {
        return;
    }

    if (readOffset_ >= buffer_.size()) {
        readOffset_ = 0;
        if (buffer_.isEmpty() || buffer_.capacity() > MaxRetainedCapacity) {
            buffer_ = data;
            return;
        }
        buffer_.resize(0);
    } else if (readOffset_ > 0) {
        const qsizetype remaining = buffer_.size() - readOffset_;
        const bool fitsAfterCompact =
            buffer_.size() + data.size() > buffer_.capacity() &&
            remaining + data.size() <= buffer_.capacity();
        if (fitsAfterCompact || (readOffset_ >= CompactionMinOffset && readOffset_ * 2 >= buffer_.size())) {
            compact();
        }
    }

    buffer_.append(data);
}

bool SocketFramer::tryTake(Protocol::MessageFrame& frame, Protocol::FrameParseStatus* statusOut)
{
    const Protocol::FrameParseStatus status =
        Protocol::tryParseFrameAt(buffer_, readOffset_, frame);

    if (statusOut) {
        *statusOut = status;
    }

    if (status == Protocol::FrameParseStatus::Ok) {
        compactIfNeeded();
        return true;
    }

    if (status != Protocol::FrameParseStatus::Incomplete) {
        buffer_.clear();
        readOffset_ = 0;
    }

    return false;
}

void SocketFramer::clear()
{
    QByteArray{}.swap(buffer_);
    readOffset_ = 0;
}

bool SocketFramer::hasBufferedData() const noexcept
{
    return readOffset_ < buffer_.size();
}

void SocketFramer::compact()
{
    const qsizetype remaining = buffer_.size() - readOffset_;
    if (remaining <= 0) {
        readOffset_ = 0;
        if (buffer_.capacity() > MaxRetainedCapacity) {
            QByteArray{}.swap(buffer_);
        } else {
            buffer_.resize(0);
        }
        return;
    }

    // Obtain writable data pointer before computing source offset so Qt COW
    // detach cannot invalidate the source address.
    char* raw = buffer_.data();
    std::memmove(raw, raw + readOffset_, static_cast<std::size_t>(remaining));
    buffer_.resize(remaining);
    readOffset_ = 0;
}

void SocketFramer::compactIfNeeded()
{
    if (readOffset_ >= buffer_.size() ||
        (readOffset_ >= CompactionMinOffset && readOffset_ * 2 >= buffer_.size())) {
        compact();
    }
}