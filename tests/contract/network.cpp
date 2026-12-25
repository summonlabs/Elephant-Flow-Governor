// Elephant Flow Governor - contract of the coordinator, the workers, the sockets and the service.
// Copyright 2026 Summon Software Labs.
// SPDX-License-Identifier: Apache-2.0
//
// Every case holds one sentence of the README, of docs/OPERATIONS.md, of docs/LOCK_AUDIT.md or of a
// header against the running code. Sockets are loopback sockets on ephemeral ports.

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <span>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "efg/efg.hpp"
#include "fixtures.hpp"
#include "test_harness.hpp"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

using namespace efg;
using namespace efgtest;

namespace {

constexpr u64 kEpoch = 5;

void pause_ms(int milliseconds) {
    std::this_thread::sleep_for(std::chrono::milliseconds(milliseconds));
}

class Scratch {
public:
    Scratch() {
        path_ = std::filesystem::temp_directory_path() /
                ("efg-contract-network-" + unique_scratch_suffix());
        std::error_code error;
        std::filesystem::create_directories(path_, error);
    }
    ~Scratch() {
        std::error_code error;
        std::filesystem::remove_all(path_, error);
    }
    Scratch(const Scratch&) = delete;
    Scratch& operator=(const Scratch&) = delete;

    [[nodiscard]] std::filesystem::path file(const std::string& name) const { return path_ / name; }

private:
    std::filesystem::path path_;
};

CoordinatorConfig coordinator_config(std::size_t sessions, u64 boot_id = 1, u64 epoch = kEpoch) {
    CoordinatorConfig config;
    config.boot = boot(boot_id, epoch);
    config.start_tick = kStart;
    config.expected_sessions = sessions;
    config.policy = default_policy();
    config.capacities = {capacity(ResourceId{1}, 10000000, 1000000)};
    config.paths = {path(PathId{1}, {ResourceId{1}})};
    return config;
}

/// A coordinator that listens and serves on its own thread until the end of the scope.
class Server {
public:
    explicit Server(const CoordinatorConfig& config) {
        StatusOr<std::unique_ptr<Coordinator>> created = Coordinator::create(config);
        EFG_REQUIRE(created.ok());
        coordinator_ = std::move(created.value());
        EFG_CHECK_STATUS_OK(coordinator_->listen());
        thread_ = std::thread([this]() { result_ = coordinator_->run(); });
    }
    ~Server() {
        if (thread_.joinable()) {
            (void)coordinator_->stop();
            thread_.join();
        }
    }
    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;

    /// Wait until run() has returned. Coordinator state may be read from then on.
    void finish() {
        thread_.join();
        EFG_CHECK_STATUS_OK(result_);
    }
    [[nodiscard]] Coordinator& coordinator() { return *coordinator_; }
    [[nodiscard]] u16 port() const { return coordinator_->port(); }
    [[nodiscard]] const SessionOutcome& session(std::size_t index) const {
        EFG_CHECK(index < coordinator_->sessions().size());
        return coordinator_->sessions()[index];
    }

private:
    std::unique_ptr<Coordinator> coordinator_;
    std::thread thread_;
    Status result_{};
};

std::unique_ptr<Worker> connect_worker(u16 port, u64 boot_id, u64 nonce, u64 worker_id) {
    WorkerConfig config;
    config.port = port;
    config.boot = boot(boot_id, kEpoch);
    config.requested_worker = WorkerId{worker_id};
    config.session_nonce = nonce;
    config.label = "contract";
    StatusOr<std::unique_ptr<Worker>> worker = Worker::connect(config);
    EFG_CHECK(worker.ok());
    return std::move(worker.value());
}

FlowSample evidence(u64 flow, u64 window, u64 publisher_boot) {
    const Tick begin = kStart + (window - 1) * 10;
    FlowSample out = sample(FlowId{flow}, EvidenceWindowId{window}, begin, begin + 10,
                            window * 90000, 90000, PathId{1}, Generation::initial(), window);
    out.provenance = provenance(2, publisher_boot, kEpoch, flow * 1000 + window, begin);
    out.provenance.digest = out.digest();
    return out;
}

void publish_elephants(Worker& worker, u64 publisher_boot) {
    for (u64 flow = 1; flow <= 4; ++flow) {
        for (u64 window = 1; window <= 4; ++window) {
            EFG_CHECK_STATUS_OK(worker.submit_evidence(evidence(flow, window, publisher_boot)));
        }
    }
    EFG_CHECK_STATUS_OK(worker.flush());
}

std::vector<std::byte> hello_payload(u64 worker, u64 boot_id, u64 nonce) {
    ByteWriter writer(256);
    writer.write_u64(worker);
    writer.write_u64(boot_id);
    writer.write_u64(kEpoch);
    writer.write_u64(nonce);
    writer.write_string("raw");
    return writer.take();
}

Status send_frame(TcpStream& stream, FrameType type, u64 worker, std::vector<std::byte> payload,
                  u64 epoch = kEpoch) {
    Frame frame;
    frame.header.type = type;
    frame.header.epoch = EpochId{epoch};
    frame.header.boot = BootId{7};
    frame.header.worker = WorkerId{worker};
    frame.header.sequence = 1;
    frame.payload = std::move(payload);
    return write_frame(stream, FrameCodec{}, frame);
}

TcpStream connect_raw(u16 port) {
    StatusOr<TcpStream> stream = connect_loopback(port);
    EFG_CHECK(stream.ok());
    return std::move(stream.value());
}

/// A raw connection with the boot 7 that has said hello and was welcomed as worker 1.
TcpStream registered_raw(u16 port) {
    TcpStream stream = connect_raw(port);
    EFG_CHECK_STATUS_OK(send_frame(stream, FrameType::Hello, 0, hello_payload(1, 7, 71)));
    Frame welcome;
    EFG_CHECK_STATUS_OK(read_frame(stream, FrameCodec{}, welcome));
    EFG_CHECK(welcome.header.type == FrameType::Welcome);
    return stream;
}

std::string read_fence_name(TcpStream& stream) {
    Frame frame;
    const Status received = read_frame(stream, FrameCodec{}, frame);
    if (!received.ok()) {
        return received.to_string();
    }
    if (frame.header.type != FrameType::Fence) {
        return std::string{to_string(frame.header.type)};
    }
    ByteReader reader(frame.payload);
    u16 reason = 0;
    EFG_CHECK(reader.read_u16(reason));
    return std::string{to_string(static_cast<FenceReason>(reason))};
}

u64 count_records(const std::filesystem::path& journal, RecordType wanted) {
    u64 count = 0;
    JournalReplayStats stats;
    EFG_CHECK_STATUS_OK(Journal::replay(
        journal,
        [&](RecordType type, std::span<const std::byte>, u64) -> Status {
            count += type == wanted ? 1u : 0u;
            return {};
        },
        stats));
    return count;
}

std::string read_text(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    std::ostringstream text;
    text << file.rdbuf();
    return text.str();
}

}  // namespace

// --- Stopping ---------------------------------------------------------------

EFG_TEST(contract_network, stop_ends_a_session_whose_peer_stays_silent) {
    Server server(coordinator_config(0));
    TcpStream silent = registered_raw(server.port());
    pause_ms(50);  // the coordinator is waiting for the next frame of this peer
    EFG_CHECK_STATUS_OK(server.coordinator().stop());
    EFG_CHECK_STATUS_OK(server.coordinator().stop());
    server.finish();
    EFG_CHECK_EQ(read_fence_name(silent), std::string{"shutting_down"});
    EFG_CHECK_EQ(server.coordinator().sessions().size(), 1u);
    EFG_CHECK(!server.session(0).clean_bye);
    EFG_CHECK_STATUS_OK(server.coordinator().run());
}

EFG_TEST(contract_network, a_shutdown_frame_ends_the_session) {
    Server server(coordinator_config(1));
    TcpStream stream = registered_raw(server.port());
    EFG_CHECK_STATUS_OK(send_frame(stream, FrameType::Shutdown, 1, {}));
    std::array<std::byte, 1> received{};
    EFG_CHECK_STATUS_IS(stream.read_exact(received), StatusCode::Closed);
    server.finish();
    EFG_CHECK(server.session(0).clean_bye);
}

// --- Fences -----------------------------------------------------------------

EFG_TEST(contract_network, an_unreadable_hello_is_answered_with_its_fence) {
    Server server(coordinator_config(1));
    {
        TcpStream stream = connect_raw(server.port());
        const std::vector<std::byte> garbage(kFrameHeaderBytes, std::byte{0x55});
        EFG_CHECK_STATUS_OK(stream.write_all(garbage));
        EFG_CHECK_EQ(read_fence_name(stream), std::string{"frame_malformed"});
    }
    server.finish();
    EFG_CHECK(server.session(0).fenced);
}

EFG_TEST(contract_network, a_hello_with_trailing_bytes_is_fenced) {
    Server server(coordinator_config(1));
    {
        TcpStream stream = connect_raw(server.port());
        std::vector<std::byte> payload = hello_payload(1, 7, 71);
        payload.push_back(std::byte{1});
        EFG_CHECK_STATUS_OK(send_frame(stream, FrameType::Hello, 0, payload));
        EFG_CHECK_EQ(read_fence_name(stream), std::string{"frame_malformed"});
    }
    server.finish();
    EFG_CHECK_EQ(server.coordinator().workers().size(), 0u);
}

EFG_TEST(contract_network, a_fence_survives_bytes_that_were_never_read) {
    for (int round = 0; round < 5; ++round) {
        Server server(coordinator_config(1));
        {
            TcpStream stream = registered_raw(server.port());
            // The header is refused, so the coordinator never asks for the rest.
            const std::vector<std::byte> garbage(300000, std::byte{0x55});
            (void)stream.write_all(garbage);
            pause_ms(20);
            EFG_CHECK_EQ(read_fence_name(stream), std::string{"frame_malformed"});
        }
        server.finish();
        EFG_CHECK(server.session(0).fence == FenceReason::FrameMalformed);
    }
}

EFG_TEST(contract_network, a_frame_of_a_later_epoch_is_fenced_as_ahead) {
    Server server(coordinator_config(1));
    {
        TcpStream stream = registered_raw(server.port());
        EFG_CHECK_STATUS_OK(send_frame(stream, FrameType::Bye, 1, {}, kEpoch + 1));
        EFG_CHECK_EQ(read_fence_name(stream), std::string{"epoch_ahead"});
    }
    server.finish();
    EFG_CHECK(!server.session(0).clean_bye);
}

EFG_TEST(contract_network, a_worker_learns_that_its_completion_was_fenced) {
    Server server(coordinator_config(1));
    std::unique_ptr<Worker> worker = connect_worker(server.port(), 7, 1, 1);
    EFG_CHECK_STATUS_OK(worker->register_session());
    EFG_CHECK_STATUS_OK(worker->complete_flow(FlowId{1}, Generation{}, kStart));
    const Status bye = worker->bye("done");
    EFG_CHECK_STATUS_IS(bye, StatusCode::AuthorityMismatch);
    EFG_CHECK(worker->last_fence() == FenceReason::FrameMalformed);
    server.finish();
    EFG_CHECK(server.session(0).fenced);
}

// --- Incarnations and identities --------------------------------------------

EFG_TEST(contract_network, a_new_boot_fences_the_live_intent_of_the_boot_it_replaces) {
    Server server(coordinator_config(2));
    std::unique_ptr<Worker> first = connect_worker(server.port(), 7, 1, 1);
    EFG_CHECK_STATUS_OK(first->register_session());
    publish_elephants(*first, 7);
    EFG_CHECK_STATUS_OK(first->bye("replaced"));
    std::unique_ptr<Worker> second = connect_worker(server.port(), 8, 2, 1);
    EFG_CHECK_STATUS_OK(second->register_session());
    EFG_CHECK_STATUS_OK(second->bye("done"));
    server.finish();
    EFG_CHECK(server.coordinator().governor().counters().elephant_decisions > 0);
    EFG_CHECK_EQ(server.coordinator().governor().intents().live_count(), 0u);
    EFG_CHECK(server.session(1).intents_fenced > 0);
    EFG_CHECK_EQ(server.coordinator().governor().counters().intents_fenced,
                 server.session(1).intents_fenced);
    EFG_CHECK_EQ(server.session(0).intents_fenced, 0u);
}

EFG_TEST(contract_network, a_superseded_boot_never_returns) {
    Server server(coordinator_config(4));
    u64 nonce = 1;
    for (const u64 boot_id : {u64{7}, u64{8}}) {
        std::unique_ptr<Worker> worker = connect_worker(server.port(), boot_id, nonce++, 1);
        EFG_CHECK_STATUS_OK(worker->register_session());
        EFG_CHECK_STATUS_OK(worker->bye("done"));
    }
    // Under its own identifier and under none at all.
    for (const u64 worker_id : {u64{1}, u64{0}}) {
        std::unique_ptr<Worker> old = connect_worker(server.port(), 7, nonce++, worker_id);
        EFG_CHECK_STATUS_IS(old->register_session(), StatusCode::AuthorityMismatch);
        EFG_CHECK(old->last_fence() == FenceReason::BootMismatch);
    }
    server.finish();
    EFG_REQUIRE(server.coordinator().workers().size() == 1u);
    EFG_CHECK(server.coordinator().workers()[0].boot == BootId{8});
}

EFG_TEST(contract_network, a_nonce_is_never_forgotten) {
    constexpr u64 kSessions = 4097;  // one more than the coordinator once remembered
    Server server(coordinator_config(kSessions + 1));
    for (u64 nonce = 1; nonce <= kSessions; ++nonce) {
        TcpStream stream = connect_raw(server.port());
        EFG_CHECK_STATUS_OK(send_frame(stream, FrameType::Hello, 0, hello_payload(1, 7, nonce)));
        // Closing with the rest of the welcome unread resets the connection, so that no port stays
        // occupied after it.
        std::array<std::byte, 1> welcomed{};
        EFG_CHECK_STATUS_OK(stream.read_exact(welcomed));
    }
    std::unique_ptr<Worker> replay = connect_worker(server.port(), 7, 1, 1);
    EFG_CHECK_STATUS_IS(replay->register_session(), StatusCode::AuthorityMismatch);
    EFG_CHECK(replay->last_fence() == FenceReason::WorkerDuplicate);
    server.finish();
}

EFG_TEST(contract_network, evidence_in_the_name_of_another_boot_is_rejected) {
    Server server(coordinator_config(1));
    std::unique_ptr<Worker> worker = connect_worker(server.port(), 7, 1, 1);
    EFG_CHECK_STATUS_OK(worker->register_session());
    EFG_CHECK_STATUS_OK(worker->submit_evidence(evidence(1, 1, 6)));
    EFG_CHECK_STATUS_OK(worker->submit_evidence(evidence(2, 1, 7)));
    EFG_CHECK_STATUS_OK(worker->flush());
    EFG_CHECK_EQ(worker->accepted(), 1u);
    EFG_CHECK_EQ(worker->rejected(), 1u);
    EFG_CHECK_STATUS_OK(worker->bye("done"));
    server.finish();
    EFG_CHECK_EQ(server.coordinator().governor().flow_count(), 1u);
    EFG_CHECK_EQ(server.session(0).samples, 2u);
}

EFG_TEST(contract_network, a_high_identifier_does_not_use_up_the_others) {
    CoordinatorConfig config = coordinator_config(4);
    config.limits.max_workers = 3;
    Server server(config);
    const std::array<std::pair<u64, u64>, 4> asked_and_given{
        {{3, 3}, {0, 1}, {0, 2}, {0, 0}}};
    u64 number = 1;
    for (const auto& [asked, given] : asked_and_given) {
        std::unique_ptr<Worker> worker =
            connect_worker(server.port(), 10 + number, number, asked);
        const Status registered = worker->register_session();
        ++number;
        if (given == 0) {
            EFG_CHECK_STATUS_IS(registered, StatusCode::AuthorityMismatch);
            EFG_CHECK(worker->last_fence() == FenceReason::PopulationCeiling);
            continue;
        }
        EFG_CHECK_STATUS_OK(registered);
        EFG_CHECK_EQ(worker->worker_id().value(), given);
        EFG_CHECK_STATUS_OK(worker->bye("done"));
    }
    server.finish();
    EFG_CHECK_EQ(server.coordinator().workers().size(), 3u);
}

EFG_TEST(contract_network, a_batch_ceiling_beyond_the_limit_is_refused_on_both_sides) {
    for (const std::size_t ceiling : {std::size_t{0}, limits::kMaxEvidenceBatch + 1}) {
        CoordinatorConfig config = coordinator_config(1);
        config.limits.max_batch = ceiling;
        EFG_CHECK(!Coordinator::create(config).ok());

        StatusOr<TcpListener> listener = TcpListener::bind_loopback(0);
        EFG_REQUIRE(listener.ok());
        WorkerConfig worker;
        worker.port = listener.value().bound_port();
        worker.boot = boot(7, kEpoch);
        worker.limits.max_batch = ceiling;
        EFG_CHECK(!Worker::connect(worker).ok());
    }
}

// --- Sockets ----------------------------------------------------------------

EFG_TEST(contract_network, a_reset_is_told_from_an_orderly_end) {
    StatusOr<TcpListener> listener = TcpListener::bind_loopback(0);
    EFG_REQUIRE(listener.ok());
    TcpStream client = connect_raw(listener.value().bound_port());
    StatusOr<TcpStream> server = listener.value().accept();
    EFG_REQUIRE(server.ok());
    const std::array<std::byte, 2> two{};
    EFG_CHECK_STATUS_OK(server.value().write_all(two));
    std::array<std::byte, 1> one{};
    EFG_CHECK_STATUS_OK(client.read_exact(one));
    EFG_CHECK_STATUS_OK(client.close());  // one byte was never read, so this resets
    EFG_CHECK_STATUS_IS(server.value().read_exact(one), StatusCode::IoError);
}

// --- Durable state ----------------------------------------------------------

EFG_TEST(contract_network, a_restart_with_a_new_boot_and_epoch_opens_the_store) {
    Scratch scratch;
    for (const u64 incarnation : {u64{1}, u64{2}, u64{3}}) {
        CoordinatorConfig config = coordinator_config(1, incarnation, incarnation);
        config.store_directory = scratch.file("store");
        config.capacities[0].provenance = provenance(1, incarnation, incarnation, 1);
        config.paths[0].provenance = provenance(1, incarnation, incarnation, 2);
        StatusOr<std::unique_ptr<Coordinator>> coordinator = Coordinator::create(config);
        EFG_CHECK_STATUS_OK(coordinator.ok() ? Status{} : coordinator.status());
    }
    // Other content under the same snapshot identity is still a contradiction.
    CoordinatorConfig config = coordinator_config(1, 4, 4);
    config.store_directory = scratch.file("store");
    config.capacities[0].capacity += 1;
    EFG_CHECK(!Coordinator::create(config).ok());
}

EFG_TEST(contract_network, a_completion_is_kept_in_the_store) {
    Scratch scratch;
    {
        CoordinatorConfig config = coordinator_config(1);
        config.store_directory = scratch.file("store");
        Server server(config);
        std::unique_ptr<Worker> worker = connect_worker(server.port(), 7, 1, 1);
        EFG_CHECK_STATUS_OK(worker->register_session());
        publish_elephants(*worker, 7);
        EFG_CHECK_STATUS_OK(worker->complete_flow(FlowId{1}, Generation::initial(), kStart + 40));
        EFG_CHECK_STATUS_OK(worker->bye("done"));
        server.finish();
        EFG_CHECK_EQ(server.coordinator().governor().counters().flow_completions, 1u);
    }
    EFG_CHECK_EQ(count_records(scratch.file("store") / "journal.efgj", RecordType::FlowTransition),
                 1u);
}

// --- Report -----------------------------------------------------------------

EFG_TEST(contract_network, a_reader_never_sees_half_a_report) {
    Scratch scratch;
    StatusOr<std::unique_ptr<Coordinator>> coordinator =
        Coordinator::create(coordinator_config(1));
    EFG_REQUIRE(coordinator.ok());
    const std::filesystem::path report = scratch.file("report.json");
    EFG_CHECK_STATUS_OK(coordinator.value()->write_report(report));
    const std::string whole = coordinator.value()->render_report();
    EFG_CHECK_EQ(read_text(report), whole);

    std::atomic<int> reads{0};
    std::atomic<int> broken{0};
    std::thread reader([&]() {
        while (reads.load() < 200) {
            {
                std::ifstream file(report, std::ios::binary);
                if (file.is_open()) {
                    std::ostringstream content;
                    content << file.rdbuf();
                    const std::string text = content.str();
                    broken += text == whole ? 0 : 1;
                    ++reads;
                }
            }
            pause_ms(1);
        }
    });
    Status written;
    while (reads.load() < 200) {
        const Status status = coordinator.value()->write_report(report);
        if (!status.ok()) {
            written = status;
        }
    }
    reader.join();
    EFG_CHECK_STATUS_OK(written);
    EFG_CHECK_EQ(broken.load(), 0);
}

// --- Service ----------------------------------------------------------------

EFG_TEST(contract_network, two_stops_at_once_join_the_worker_once) {
    for (int round = 0; round < 3; ++round) {
        GovernorService service;
        std::atomic<bool> entered{false};
        std::atomic<bool> release{false};
        EFG_CHECK_STATUS_OK(service.start([&](const FlowDecision&) {
            entered = true;
            while (!release.load()) {
                pause_ms(1);
            }
        }));
        EFG_CHECK_STATUS_OK(service.governor().submit_policy(default_policy()));
        for (u64 flow = 1; flow <= 3; ++flow) {
            EFG_CHECK_STATUS_OK(service.submit_evidence(evidence(flow, 1, 7)));
        }
        while (!entered.load()) {
            pause_ms(1);
        }
        std::atomic<int> thrown{0};
        std::atomic<int> unfinished{0};
        const auto stop = [&]() {
            try {
                (void)service.stop();
                const ServiceStats stats = service.stats();
                unfinished += stats.submitted == stats.processed && stats.queue_high_water == 0 &&
                                      service.state() == ServiceState::Stopped
                                  ? 0
                                  : 1;
            } catch (const std::system_error&) {
                ++thrown;
            }
        };
        std::thread first(stop);
        std::thread second(stop);
        pause_ms(300);
        release = true;
        first.join();
        second.join();
        EFG_CHECK_EQ(thrown.load(), 0);
        EFG_CHECK_EQ(unfinished.load(), 0);
        EFG_CHECK_STATUS_OK(service.start());
        EFG_CHECK_STATUS_OK(service.stop());
    }
}

EFG_TEST(contract_network, stats_never_count_a_request_twice) {
    GovernorService::Config config;
    config.queue_capacity = 256;
    GovernorService service(config);
    EFG_CHECK_STATUS_OK(service.start());
    std::atomic<bool> done{false};
    std::thread producer([&]() {
        while (!done.load()) {
            (void)service.submit_completion(FlowId{1}, Generation::initial(), kStart);
        }
    });
    u64 contradictions = 0;
    for (int i = 0; i < 300000; ++i) {
        const ServiceStats stats = service.stats();
        if (stats.processed + stats.cancelled + stats.queue_depth > stats.submitted) {
            ++contradictions;
        }
    }
    done = true;
    producer.join();
    EFG_CHECK_STATUS_OK(service.stop());
    EFG_CHECK_EQ(contradictions, 0u);
}

// --- Programs ---------------------------------------------------------------

#if defined(_WIN32) && defined(EFG_TEST_COORDINATOR_BINARY) && defined(EFG_TEST_WORKER_BINARY)

namespace {

/// A program of this repository. It ends with this object at the latest, also when the test
/// program itself is ended from outside.
class Program {
public:
    Program(const char* binary, const std::string& arguments) {
        job_ = CreateJobObjectW(nullptr, nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limit{};
        limit.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job_, JobObjectExtendedLimitInformation, &limit, sizeof(limit));

        SECURITY_ATTRIBUTES inherit{};
        inherit.nLength = sizeof(inherit);
        inherit.bInheritHandle = TRUE;
        const HANDLE sink = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING,
                                        0, nullptr);
        STARTUPINFOA startup{};
        startup.cb = sizeof(startup);
        startup.dwFlags = STARTF_USESTDHANDLES;
        startup.hStdInput = sink;
        startup.hStdOutput = sink;
        startup.hStdError = sink;
        std::string line = "\"" + std::string{binary} + "\" " + arguments;
        PROCESS_INFORMATION info{};
        const BOOL started =
            CreateProcessA(nullptr, line.data(), nullptr, nullptr, TRUE,
                           CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, nullptr, &startup, &info);
        CloseHandle(sink);
        if (started == FALSE) {
            CloseHandle(job_);
            EFG_FAIL("the program could not be started");
        }
        AssignProcessToJobObject(job_, info.hProcess);
        ResumeThread(info.hThread);
        CloseHandle(info.hThread);
        process_ = info.hProcess;
    }
    ~Program() {
        CloseHandle(job_);
        WaitForSingleObject(process_, INFINITE);
        CloseHandle(process_);
    }
    Program(const Program&) = delete;
    Program& operator=(const Program&) = delete;

    [[nodiscard]] int wait() {
        WaitForSingleObject(process_, INFINITE);
        DWORD code = 0;
        GetExitCodeProcess(process_, &code);
        return static_cast<int>(code);
    }
    [[nodiscard]] bool running() const {
        return WaitForSingleObject(process_, 0) == WAIT_TIMEOUT;
    }

private:
    HANDLE job_{nullptr};
    HANDLE process_{nullptr};
};

std::string quoted(const std::filesystem::path& path) { return "\"" + path.string() + "\""; }

/// 4 flows with 4 windows each: 16 samples for one shard.
constexpr const char* kScenario =
    " --mice 3 --elephants 1 --ticks 16 --window 4 --resources 1 --capacity 65536"
    " --reserved 8192 --paths 1 --path-resources 1";

std::string worker_arguments(u64 port) {
    return std::string{kScenario} + " --port " + std::to_string(port) + " --epoch " +
           std::to_string(kEpoch);
}

u64 published_port(const Program& program, const std::filesystem::path& file) {
    while (program.running()) {
        const std::string text = read_text(file);
        u64 port = 0;
        if (text.ends_with('\n') && parse_u64(text.substr(0, text.size() - 1), port)) {
            return port;
        }
        pause_ms(5);
    }
    return 0;
}

}  // namespace

EFG_TEST(contract_network, a_child_process_does_not_keep_a_connection_open) {
    StatusOr<TcpListener> listener = TcpListener::bind_loopback(0);
    EFG_REQUIRE(listener.ok());
    TcpStream client = connect_raw(listener.value().bound_port());
    StatusOr<TcpStream> server = listener.value().accept();
    EFG_REQUIRE(server.ok());

    // A worker that waits for a welcome which never comes, started while the connection is open.
    Program child(EFG_TEST_WORKER_BINARY, worker_arguments(listener.value().bound_port()));
    StatusOr<TcpStream> waiting = listener.value().accept();
    EFG_REQUIRE(waiting.ok());

    EFG_CHECK_STATUS_OK(client.close());
    std::array<std::byte, 1> received{};
    EFG_CHECK_STATUS_IS(server.value().read_exact(received), StatusCode::Closed);
    EFG_CHECK(child.running());
}

EFG_TEST(contract_network, a_store_that_cannot_write_acknowledges_nothing) {
    Scratch scratch;
    CoordinatorConfig config = coordinator_config(1);
    config.store_directory = scratch.file("store");
    Server server(config);
    std::unique_ptr<Worker> worker = connect_worker(server.port(), 7, 1, 1);
    EFG_CHECK_STATUS_OK(worker->register_session());

    // Another handle locks everything behind the present end of the journal.
    const std::filesystem::path journal = scratch.file("store") / "journal.efgj";
    const HANDLE lock = CreateFileW(journal.c_str(), GENERIC_READ | GENERIC_WRITE,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                    OPEN_EXISTING, 0, nullptr);
    EFG_CHECK(lock != INVALID_HANDLE_VALUE);
    LARGE_INTEGER size{};
    EFG_CHECK(GetFileSizeEx(lock, &size) != FALSE);
    OVERLAPPED behind{};
    behind.Offset = size.LowPart;
    behind.OffsetHigh = static_cast<DWORD>(size.HighPart);
    EFG_CHECK(LockFileEx(lock, LOCKFILE_EXCLUSIVE_LOCK, 0, 0, 1, &behind) != FALSE);

    EFG_CHECK_STATUS_OK(worker->submit_evidence(evidence(1, 1, 7)));
    const Status flushed = worker->flush();
    CloseHandle(lock);
    worker.reset();
    server.finish();
    EFG_CHECK(!flushed.ok());
    EFG_CHECK_EQ(server.session(0).accepted, 0u);
    EFG_CHECK_EQ(server.session(0).rejected, 0u);
    EFG_CHECK(server.session(0).fenced);
    EFG_CHECK_EQ(server.coordinator().governor().flow_count(), 0u);
}

EFG_TEST(contract_network, the_final_sweep_is_kept_in_the_store) {
    Scratch scratch;
    Program coordinator(EFG_TEST_COORDINATOR_BINARY,
                        std::string{kScenario} + " --boot 1 --epoch " + std::to_string(kEpoch) +
                            " --workers 1 --final-tick 1400 --port-file " +
                            quoted(scratch.file("port.txt")) + " --store " +
                            quoted(scratch.file("store")));
    const u64 port = published_port(coordinator, scratch.file("port.txt"));
    EFG_CHECK(port != 0);
    Program worker(EFG_TEST_WORKER_BINARY, worker_arguments(port));
    EFG_CHECK_EQ(worker.wait(), 0);
    EFG_CHECK_EQ(coordinator.wait(), 0);
    EFG_CHECK_EQ(count_records(scratch.file("store") / "journal.efgj", RecordType::TickCommitted),
                 1u);
}

EFG_TEST(contract_network, the_last_short_batch_counts_like_every_other) {
    Scratch scratch;
    Server server(coordinator_config(2));
    // 16 samples in batches of 10: the second batch is the short one.
    Program aborted(EFG_TEST_WORKER_BINARY,
                    worker_arguments(server.port()) +
                        " --boot 7 --nonce 1 --worker-id 1 --max-batch 10 --abort-after 2" +
                        " --progress-file " + quoted(scratch.file("aborted.txt")));
    EFG_CHECK_EQ(aborted.wait(), 9);
    EFG_CHECK_EQ(read_text(scratch.file("aborted.txt")), std::string{"2\n"});
    Program complete(EFG_TEST_WORKER_BINARY,
                     worker_arguments(server.port()) +
                         " --boot 8 --nonce 2 --worker-id 2 --max-batch 10 --progress-file " +
                         quoted(scratch.file("complete.txt")));
    EFG_CHECK_EQ(complete.wait(), 0);
    EFG_CHECK_EQ(read_text(scratch.file("complete.txt")), std::string{"2\n"});
    server.finish();
    EFG_CHECK(!server.session(0).clean_bye);
    EFG_CHECK(server.session(1).clean_bye);
}

EFG_TEST(contract_network, a_progress_file_that_cannot_be_written_is_reported) {
    Scratch scratch;
    std::filesystem::create_directories(scratch.file("folder"));
    Server server(coordinator_config(1));
    Program worker(EFG_TEST_WORKER_BINARY, worker_arguments(server.port()) + " --progress-file " +
                                               quoted(scratch.file("folder")));
    EFG_CHECK_EQ(worker.wait(), 7);
    server.finish();
    EFG_CHECK(server.session(0).clean_bye);
}

EFG_TEST(contract_network, a_port_beyond_the_range_is_refused) {
    Server server(coordinator_config(1));
    // 65536 more is the same number in 16 bits, but it is not the same port.
    Program worker(EFG_TEST_WORKER_BINARY, worker_arguments(u64{65536} + server.port()));
    EFG_CHECK_EQ(worker.wait(), 2);
}

EFG_TEST(contract_network, wrong_command_lines_are_refused) {
    Scratch scratch;
    const std::string port_file = " --port-file " + quoted(scratch.file("port.txt"));
    for (const char* wrong : {" --epoch 1x", " --wokers 2", " --workers -1"}) {
        Program coordinator(EFG_TEST_COORDINATOR_BINARY, kScenario + port_file + wrong);
        EFG_CHECK_EQ(coordinator.wait(), 2);
        EFG_CHECK(!std::filesystem::exists(scratch.file("port.txt")));
    }
    StatusOr<TcpListener> listener = TcpListener::bind_loopback(0);
    EFG_REQUIRE(listener.ok());
    for (const char* wrong : {" --shard -1", " --shard 1", " --nonce 0x1", " --abort 1"}) {
        Program worker(EFG_TEST_WORKER_BINARY,
                       worker_arguments(listener.value().bound_port()) + wrong);
        EFG_CHECK_EQ(worker.wait(), 2);
    }
}

#endif
