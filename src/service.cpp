// Elephant Flow Governor - single process service wrapper.
// Copyright 2026 Summon Software Labs.
// SPDX-License-Identifier: Apache-2.0
//
// Lock discipline is documented in the header and enforced structurally here:
// the single mutex guards the queue, the state machine and the queue accounting;
// it is released before any governor call and before any user callable runs; and
// it is always released before joining the worker.

#include "efg/service.hpp"

#include <system_error>
#include <utility>

namespace efg {

std::string_view to_string(ServiceState state) noexcept {
    switch (state) {
        case ServiceState::Idle: return "idle";
        case ServiceState::Running: return "running";
        case ServiceState::Stopping: return "stopping";
        case ServiceState::Stopped: return "stopped";
    }
    return "idle";
}

GovernorService::GovernorService() : GovernorService(Config{}) {}

GovernorService::GovernorService(Config config) : config_(config), governor_(config.governor) {
    if (config_.queue_capacity == 0) {
        config_.queue_capacity = 1;
    }
    if (config_.queue_capacity > limits::kMaxQueueCapacity) {
        config_.queue_capacity = limits::kMaxQueueCapacity;
    }
}

GovernorService::~GovernorService() {
    // Destruction must never join while holding the lock, and must never leave a
    // joinable thread behind. stop() is idempotent.
    (void)stop();
}

Status GovernorService::start(DecisionSink sink) {
    std::lock_guard<std::mutex> guard(mu_);
    if (state_ == ServiceState::Running || state_ == ServiceState::Stopping) {
        return make_status(StatusCode::AlreadyExists, "service is already running");
    }
    // The thread and the state change under one lock, so a stop() that sees a
    // running service also sees the thread it has to join. The worker takes the
    // lock first of all and therefore never observes a partial service state.
    try {
        worker_ = std::thread([this, sink = std::move(sink)]() mutable {
            worker_main(std::move(sink));
        });
    } catch (const std::system_error&) {
        return make_status(StatusCode::Busy, "worker thread could not be created");
    }
    queue_.clear();
    queue_high_water_ = 0;
    accepting_ = true;
    drain_ = true;
    state_ = ServiceState::Running;
    return {};
}

Status GovernorService::submit(ServiceRequest request) {
    {
        std::lock_guard<std::mutex> guard(mu_);
        if (!accepting_ || state_ != ServiceState::Running) {
            ++rejected_closed_;
            return make_status(StatusCode::ShuttingDown, "service is not accepting work");
        }
        if (queue_.size() >= config_.queue_capacity) {
            ++rejected_full_;
            return make_status(StatusCode::CapacityExceeded, "service queue is full");
        }
        queue_.push_back(std::move(request));
        if (queue_.size() > queue_high_water_) {
            queue_high_water_ = queue_.size();
        }
        ++submitted_;
    }
    cv_not_empty_.notify_one();
    return {};
}

Status GovernorService::submit_evidence(const FlowSample& sample) {
    ServiceRequest request;
    request.kind = RequestKind::Evidence;
    request.sample = sample;
    request.flow = sample.flow;
    request.generation = sample.flow_generation;
    request.tick = sample.span.end;
    return submit(std::move(request));
}

Status GovernorService::submit_completion(FlowId flow, Generation generation, Tick at) {
    ServiceRequest request;
    request.kind = RequestKind::Completion;
    request.flow = flow;
    request.generation = generation;
    request.tick = at;
    return submit(std::move(request));
}

Status GovernorService::submit_tick(Tick now) {
    ServiceRequest request;
    request.kind = RequestKind::Tick;
    request.tick = now;
    return submit(std::move(request));
}

void GovernorService::worker_main(DecisionSink sink) {
    {
        std::lock_guard<std::mutex> guard(mu_);
        worker_id_ = std::this_thread::get_id();
    }

    while (true) {
        ServiceRequest request;
        {
            std::unique_lock<std::mutex> lock(mu_);
            cv_not_empty_.wait(lock, [this]() {
                return !queue_.empty() || state_ != ServiceState::Running;
            });
            if (queue_.empty()) {
                if (state_ != ServiceState::Running) {
                    break;
                }
                continue;
            }
            request = std::move(queue_.front());
            queue_.pop_front();
        }
        cv_not_full_.notify_all();

        // The lock is released for the whole of the processing step. The
        // governor is therefore touched by exactly one thread, and a decision
        // sink is free to call back into stats() or queue_depth().
        process_request(request, sink);
    }

    // The call that joins this thread reports the service as stopped.
    std::lock_guard<std::mutex> guard(mu_);
    worker_id_ = std::thread::id{};
    cv_not_full_.notify_all();
}

void GovernorService::process_request(ServiceRequest& request, const DecisionSink& sink) {
    switch (request.kind) {
        case RequestKind::Evidence: {
            StatusOr<FlowDecision> decision = governor_.submit_evidence(request.sample);
            if (decision.ok()) {
                ++flows_decided_;
                if (decision.value().classification.state == ElephantState::Elephant) {
                    ++elephants_;
                }
                if (decision.value().classification.state == ElephantState::Suspended) {
                    ++suspensions_;
                }
                if (sink) {
                    invoke_sink(sink, decision.value());
                }
            }
            break;
        }
        case RequestKind::Completion: {
            (void)governor_.complete_flow(request.flow, request.generation, request.tick);
            break;
        }
        case RequestKind::Tick: {
            StatusOr<DecisionBatch> batch = governor_.tick(request.tick);
            if (batch.ok()) {
                ++decision_batches_;
                for (const FlowDecision& decision : batch.value().decisions) {
                    ++flows_decided_;
                    if (decision.classification.state == ElephantState::Suspended) {
                        ++suspensions_;
                    }
                    if (sink) {
                        invoke_sink(sink, decision);
                    }
                }
            }
            break;
        }
    }
    ++processed_;
    const u64 previous = last_tick_.load();
    if (request.tick > previous) {
        last_tick_.store(request.tick);
    }
}

void GovernorService::invoke_sink(const DecisionSink& sink, const FlowDecision& decision) {
    ++sinks_invoked_;
    try {
        sink(decision);
    } catch (...) {
        // A failing sink must never take the worker down with it.
        ++sink_failures_;
    }
}

Status GovernorService::stop() { return shut_down(false); }

Status GovernorService::cancel() { return shut_down(true); }

Status GovernorService::shut_down(bool discard_pending) {
    std::thread worker;
    {
        std::unique_lock<std::mutex> lock(mu_);
        accepting_ = false;
        drain_ = !discard_pending;
        if (state_ == ServiceState::Running) {
            state_ = ServiceState::Stopping;
        }
        if (discard_pending) {
            cancelled_ += queue_.size();
            queue_.clear();
            cv_not_full_.notify_all();
        }
        cv_not_empty_.notify_all();
        if (on_worker_thread()) {
            return make_status(StatusCode::Busy, "a decision sink cannot join its own worker");
        }
        if (!worker_.joinable()) {
            // Nothing runs, or another call is already joining: its end is this call's end too.
            cv_idle_.wait(lock, [this]() { return state_ != ServiceState::Stopping; });
            if (discard_pending && state_ == ServiceState::Idle) {
                state_ = ServiceState::Stopped;
            }
            return {};
        }
        // Exactly one caller takes the thread, so it is joined exactly once.
        worker = std::move(worker_);
    }

    // Joining happens with no lock held, so the worker can always reach the
    // predicate it is waiting on and complete its shutdown handshake.
    worker.join();
    {
        std::lock_guard<std::mutex> guard(mu_);
        state_ = ServiceState::Stopped;
        queue_.clear();
        queue_high_water_ = 0;
    }
    cv_idle_.notify_all();
    return {};
}

ServiceState GovernorService::state() const noexcept {
    std::lock_guard<std::mutex> guard(mu_);
    return state_;
}

std::size_t GovernorService::queue_depth() const {
    std::lock_guard<std::mutex> guard(mu_);
    return queue_.size();
}

ServiceStats GovernorService::stats() const {
    ServiceStats out;
    // Everything is read under the lock that admits and removes requests, so a
    // request is never reported as queued and as processed at the same time.
    std::lock_guard<std::mutex> guard(mu_);
    out.queue_depth = queue_.size();
    out.queue_high_water = queue_high_water_;
    out.submitted = submitted_.load();
    out.processed = processed_.load();
    out.rejected_full = rejected_full_.load();
    out.rejected_closed = rejected_closed_.load();
    out.cancelled = cancelled_.load();
    out.decision_batches = decision_batches_.load();
    out.flows_decided = flows_decided_.load();
    out.elephants = elephants_.load();
    out.suspensions = suspensions_.load();
    out.sinks_invoked = sinks_invoked_.load();
    out.sink_failures = sink_failures_.load();
    out.last_tick = last_tick_.load();
    return out;
}

}  // namespace efg
