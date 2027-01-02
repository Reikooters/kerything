// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026  Reikooters <https://github.com/Reikooters>

#ifndef KERYTHING_PREVIEWWORKQUEUE_H
#define KERYTHING_PREVIEWWORKQUEUE_H

#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

#include <QFutureWatcher>
#include <QObject>
#include <QThreadPool>
#include <QtConcurrent>

// GUI-thread coordinator: two running operations and one replaceable pending request.
class PreviewWorkQueue final : public QObject {
public:
    using Cancellation = std::shared_ptr<std::atomic_bool>;
    using Work = std::function<void(const Cancellation&)>;

    PreviewWorkQueue() { pool_.setMaxThreadCount(2); }
    ~PreviewWorkQueue() override
    {
        cancel();
        // Cooperative cancellation cannot interrupt a blocking filesystem/decoder call.
        // Workers own their inputs; destruction joins them before releasing the pool.
        pool_.waitForDone();
    }

    void submit(Work work, std::function<void()> completed)
    {
        Request request{std::move(work), std::move(completed), std::make_shared<std::atomic_bool>(false)};
        if (running_.size() == 2) {
            pending_ = std::move(request);
        } else {
            start(std::move(request));
        }
    }

    void cancel()
    {
        pending_.reset();
        for (const auto& cancellation : running_) {
            cancellation->store(true);
        }
    }

    size_t runningCount() const { return running_.size(); }
    bool hasPending() const { return pending_.has_value(); }

private:
    struct Request {
        Work work;
        std::function<void()> completed;
        Cancellation cancellation;
    };

    void start(Request request)
    {
        running_.push_back(request.cancellation);
        auto* watcher = new QFutureWatcher<void>(this);
        connect(watcher, &QFutureWatcher<void>::finished, this,
                [this, watcher, completed = std::move(request.completed), cancellation = request.cancellation]() {
                    std::erase(running_, cancellation);
                    watcher->deleteLater();
                    if (!cancellation->load()) {
                        completed();
                    }
                    if (pending_ && running_.size() < 2) {
                        Request next = std::move(*pending_);
                        pending_.reset();
                        start(std::move(next));
                    }
                });
        watcher->setFuture(QtConcurrent::run(&pool_, [work = std::move(request.work), cancellation = request.cancellation]() {
            if (!cancellation->load()) {
                work(cancellation);
            }
        }));
    }

    QThreadPool pool_;
    std::vector<Cancellation> running_;
    std::optional<Request> pending_;
};

#endif // KERYTHING_PREVIEWWORKQUEUE_H