// Elephant Flow Governor - durable state, encodings and tools against their
// documented promises.
// Copyright 2026 Summon Software Labs.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "efg/efg.hpp"
#include "fixtures.hpp"
#include "test_harness.hpp"

#ifdef _WIN32
#include <windows.h>
#endif

using namespace efg;
using namespace efgtest;

namespace {

class Scratch {
public:
    Scratch() : Scratch(std::filesystem::path{}) {}
    explicit Scratch(const std::filesystem::path& name) {
        root_ = std::filesystem::temp_directory_path() / ("efg-storage-" + unique_scratch_suffix());
        path_ = name.empty() ? root_ : root_ / name;
        std::filesystem::create_directories(path_);
    }
    ~Scratch() {
        std::error_code error;
        std::filesystem::remove_all(root_, error);
    }
    Scratch(const Scratch&) = delete;
    Scratch& operator=(const Scratch&) = delete;

    [[nodiscard]] const std::filesystem::path& path() const { return path_; }
    [[nodiscard]] std::filesystem::path journal() const { return path_ / "journal.efgj"; }
    [[nodiscard]] std::filesystem::path snapshot() const { return path_ / "snapshot.efgs"; }
    [[nodiscard]] DurableGovernor::Options options() const {
        DurableGovernor::Options out;
        out.directory = path_;
        return out;
    }

private:
    std::filesystem::path root_;
    std::filesystem::path path_;
};

std::string read_file(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream text;
    text << in.rdbuf();
    return text.str();
}

void write_file(const std::filesystem::path& path, const std::string& bytes) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    EFG_CHECK(out.good());
}

std::vector<std::byte> bytes_of(std::size_t size, u8 seed) {
    std::vector<std::byte> out(size);
    for (std::size_t i = 0; i < size; ++i) {
        out[i] = static_cast<std::byte>(static_cast<u8>((i * 7u + seed) & 0xFFu));
    }
    return out;
}

u64 count_records(const std::filesystem::path& journal, RecordType wanted) {
    u64 count = 0;
    JournalReplayStats stats;
    EFG_CHECK_STATUS_OK(Journal::replay(
        journal,
        [&count, wanted](RecordType type, std::span<const std::byte>, u64) {
            count += type == wanted ? 1u : 0u;
            return Status{};
        },
        stats));
    return count;
}

/// Sum of the counts of the findings that carry the text.
u64 found(const RecoveryReport& report, RecoveryDisposition disposition, std::string_view text) {
    u64 count = 0;
    for (const RecoveryFinding& finding : report.findings) {
        if (finding.disposition == disposition && finding.detail.find(text) != std::string::npos) {
            count += finding.count;
        }
    }
    return count;
}

void configure(DurableGovernor& store) {
    EFG_CHECK_STATUS_OK(store.record_policy(default_policy(kStart, 1u << 20)));
    EFG_CHECK_STATUS_OK(
        store.record_capacity(capacity(ResourceId{1}, 10000000, 1000000, kStart, 1u << 20)));
    EFG_CHECK_STATUS_OK(store.record_path(path(PathId{1}, {ResourceId{1}}, kStart, 1u << 20)));
}

FlowSample window(u64 index, FlowId flow = FlowId{1}) {
    return sample(flow, EvidenceWindowId{index + 1}, kStart + index * 10, kStart + (index + 1) * 10,
                  90000 * (index + 1), 90000, PathId{1}, Generation::initial(), index + 1);
}

/// Configure the store and qualify flow 1 as a governed elephant at kStart + 40.
void qualify_flow(DurableGovernor& store) {
    configure(store);
    for (u64 i = 0; i < 4; ++i) {
        EFG_CHECK_OK(store.record_evidence(window(i)));
    }
    EFG_CHECK(store.governor().intents().live_count() > 0);
}

DurableGovernor open_store(const DurableGovernor::Options& options, u64 incarnation,
                           Tick tick = kStart) {
    StatusOr<DurableGovernor> store =
        DurableGovernor::open(options, GovernorConfig{}, boot(incarnation, incarnation), tick);
    EFG_CHECK_STATUS_OK(store.status());
    return std::move(store.value());
}

/// Record that a flow ended: through the store where it can, otherwise the way
/// a caller had to do it before.
template <typename Store>
Status complete(Store& store, FlowId flow, Tick at) {
    if constexpr (requires { store.record_completion(flow, Generation::initial(), at); }) {
        return store.record_completion(flow, Generation::initial(), at);
    } else {
        return store.governor().complete_flow(flow, Generation::initial(), at);
    }
}

#ifdef _WIN32

class Handle {
public:
    explicit Handle(HANDLE handle) : handle_(handle) {
        EFG_CHECK(handle != nullptr && handle != INVALID_HANDLE_VALUE);
    }
    ~Handle() {
        if (handle_ != nullptr) {
            CloseHandle(handle_);
        }
    }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    [[nodiscard]] HANDLE get() const { return handle_; }
    void close() {
        CloseHandle(handle_);
        handle_ = nullptr;
    }

private:
    HANDLE handle_;
};

HANDLE open_shared(const std::filesystem::path& path) {
    return CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                       OPEN_EXISTING, 0, nullptr);
}

/// Another process that holds a part of a file: reads and writes there fail.
class RegionLock {
public:
    RegionLock(const std::filesystem::path& path, u64 offset, u64 length)
        : file_(open_shared(path)), length_(static_cast<DWORD>(length)) {
        at_.Offset = static_cast<DWORD>(offset);
        EFG_CHECK(LockFileEx(file_.get(), LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0,
                             length_, 0, &at_) != FALSE);
    }
    ~RegionLock() { UnlockFileEx(file_.get(), 0, length_, 0, &at_); }
    RegionLock(const RegionLock&) = delete;
    RegionLock& operator=(const RegionLock&) = delete;

private:
    Handle file_;
    DWORD length_;
    OVERLAPPED at_{};
};

/// A reader that maps the file: it can still grow, but nobody can truncate it.
class MappedReader {
public:
    explicit MappedReader(const std::filesystem::path& path)
        : file_(open_shared(path)),
          mapping_(CreateFileMappingW(file_.get(), nullptr, PAGE_READONLY, 0, 0, nullptr)),
          view_(MapViewOfFile(mapping_.get(), FILE_MAP_READ, 0, 0, 0)) {
        EFG_CHECK(view_ != nullptr);
    }
    ~MappedReader() { UnmapViewOfFile(view_); }
    MappedReader(const MappedReader&) = delete;
    MappedReader& operator=(const MappedReader&) = delete;

private:
    Handle file_;
    Handle mapping_;
    void* view_;
};

#endif

}  // namespace

// --- Journal ----------------------------------------------------------------

EFG_TEST(contract_storage, a_record_behind_a_torn_tail_is_not_lost) {
    const Scratch scratch;
    {
        StatusOr<Journal> journal = Journal::open(scratch.journal());
        EFG_REQUIRE(journal.ok());
        for (u8 i = 0; i < 3; ++i) {
            EFG_CHECK_STATUS_OK(journal.value().append(RecordType::FlowClassified, bytes_of(32, i)));
        }
        EFG_CHECK_STATUS_OK(journal.value().close());
    }
    const std::string intact = read_file(scratch.journal());
    write_file(scratch.journal(), intact + std::string(9, '\0'));
    {
        StatusOr<Journal> journal = Journal::open(scratch.journal());
        EFG_REQUIRE(journal.ok());
        // Opening alone changes nothing: the tear can still be reported.
        EFG_CHECK_EQ(read_file(scratch.journal()).size(), intact.size() + 9u);
        EFG_CHECK_STATUS_OK(journal.value().append(RecordType::FlowClassified, bytes_of(32, 9)));
        EFG_CHECK_EQ(journal.value().sequence(), 4u);
        EFG_CHECK_STATUS_OK(journal.value().close());
    }
    JournalReplayStats stats;
    EFG_CHECK_STATUS_OK(Journal::verify(scratch.journal(), stats));
    EFG_CHECK_EQ(stats.records, 4u);
    EFG_CHECK(!stats.truncated_tail);
}

EFG_TEST(contract_storage, records_after_damage_in_the_middle_are_not_lost) {
    const Scratch scratch;
    {
        DurableGovernor store = open_store(scratch.options(), 1);
        configure(store);
        EFG_CHECK_STATUS_OK(store.close());
    }
    std::string bytes = read_file(scratch.journal());
    bytes[bytes.size() - 60] = static_cast<char>(bytes[bytes.size() - 60] ^ 0x55);  // path record
    write_file(scratch.journal(), bytes);
    {
        DurableGovernor store = open_store(scratch.options(), 2);
        EFG_CHECK(store.recovery().journal_corrupt);
        EFG_CHECK(store.recovery().bytes_replayed > 0);
        EFG_CHECK(store.governor().paths().find(PathId{1}) == nullptr);
        EFG_CHECK_STATUS_OK(store.record_path(path(PathId{2}, {ResourceId{1}}, kStart, 1u << 20)));
        EFG_CHECK_STATUS_OK(store.close());
    }
    DurableGovernor store = open_store(scratch.options(), 3);
    EFG_CHECK(!store.recovery().journal_corrupt);
    EFG_CHECK(store.governor().paths().find(PathId{2}) != nullptr);
    EFG_CHECK_STATUS_OK(store.close());
}

EFG_TEST(contract_storage, a_repeated_record_ends_the_replay) {
    const Scratch scratch;
    {
        StatusOr<Journal> journal = Journal::open(scratch.journal());
        EFG_REQUIRE(journal.ok());
        for (u8 i = 0; i < 3; ++i) {
            EFG_CHECK_STATUS_OK(journal.value().append(RecordType::TickCommitted, bytes_of(8, i)));
        }
        EFG_CHECK_STATUS_OK(journal.value().close());
    }
    const std::string bytes = read_file(scratch.journal());
    write_file(scratch.journal(), bytes + bytes.substr(16 + 32, 32));  // the second record again
    JournalReplayStats stats;
    EFG_CHECK_EQ(Journal::verify(scratch.journal(), stats).code(), StatusCode::IntegrityFailure);
    EFG_CHECK_EQ(stats.records, 3u);
    EFG_CHECK_EQ(stats.bytes, 96u);
}

EFG_TEST(contract_storage, a_record_without_a_type_is_not_appended) {
    const Scratch scratch;
    StatusOr<Journal> journal = Journal::open(scratch.journal());
    EFG_REQUIRE(journal.ok());
    EFG_CHECK_EQ(journal.value().append(static_cast<RecordType>(0), bytes_of(8, 1)).code(),
                 StatusCode::InvalidArgument);
    EFG_CHECK_STATUS_OK(journal.value().append(RecordType::TickCommitted, bytes_of(8, 1)));
    EFG_CHECK_STATUS_OK(journal.value().close());
    EFG_CHECK_EQ(count_records(scratch.journal(), RecordType::TickCommitted), 1u);
}

EFG_TEST(contract_storage, a_journal_of_a_newer_format_is_refused_by_every_reader) {
    const Scratch scratch;
    ByteWriter header(16);
    const char magic[8] = {'E', 'F', 'G', 'J', 'R', 'N', 'L', '1'};
    header.write_bytes(std::as_bytes(std::span<const char>(magic)));
    header.write_u32(kSchemaVersion + 1);
    header.write_u32(crc32c(header.buffer()));
    const std::string bytes(reinterpret_cast<const char*>(header.buffer().data()), header.size());
    write_file(scratch.journal(), bytes);
    JournalReplayStats stats;
    EFG_CHECK_EQ(Journal::verify(scratch.journal(), stats).code(), StatusCode::VersionMismatch);
    EFG_CHECK_EQ(Journal::open(scratch.journal()).code(), StatusCode::VersionMismatch);
    EFG_CHECK(read_file(scratch.journal()) == bytes);
}

EFG_TEST(contract_storage, a_store_works_in_a_folder_outside_the_code_page) {
    const Scratch scratch{std::filesystem::path(u"\u30b9\u30c8\u30a2-\u05d0\u05d1-\u0e01\u0e02")};
    {
        DurableGovernor store = open_store(scratch.options(), 1);
        qualify_flow(store);
        EFG_CHECK_STATUS_OK(store.compact_snapshot());
        EFG_CHECK_STATUS_OK(store.close());
    }
    DurableGovernor store = open_store(scratch.options(), 2, kStart + 100);
    EFG_CHECK(store.recovery().snapshot_loaded);
    EFG_CHECK_EQ(store.governor().flow_count(), 1u);
    EFG_CHECK_STATUS_OK(store.close());
}

#ifdef _WIN32

EFG_TEST(contract_storage, a_failed_append_leaves_nothing_in_the_journal) {
    const Scratch scratch;
    StatusOr<Journal> journal = Journal::open(scratch.journal());
    EFG_REQUIRE(journal.ok());
    EFG_CHECK_STATUS_OK(journal.value().append(RecordType::TickCommitted, bytes_of(8, 1)));
    const u64 size = journal.value().size_bytes();
    {
        const RegionLock lock(scratch.journal(), size + 4096, 1u << 20);
        EFG_CHECK_EQ(journal.value().append(RecordType::FlowClassified, bytes_of(9000, 2)).code(),
                     StatusCode::IoError);
    }
    EFG_CHECK_EQ(journal.value().size_bytes(), size);
    EFG_CHECK_STATUS_OK(journal.value().append(RecordType::TickCommitted, bytes_of(8, 3)));
    EFG_CHECK_STATUS_OK(journal.value().close());
    JournalReplayStats stats;
    EFG_CHECK_STATUS_OK(Journal::verify(scratch.journal(), stats));
    EFG_CHECK(!stats.truncated_tail);
    EFG_CHECK_EQ(stats.records, 2u);
    EFG_CHECK_EQ(stats.sequence_last, 2u);
}

EFG_TEST(contract_storage, an_unreadable_part_of_the_journal_is_not_a_torn_tail) {
    const Scratch scratch;
    {
        StatusOr<Journal> journal = Journal::open(scratch.journal());
        EFG_REQUIRE(journal.ok());
        for (u8 i = 0; i < 60; ++i) {
            EFG_CHECK_STATUS_OK(
                journal.value().append(RecordType::FlowClassified, bytes_of(500, i), false));
        }
        EFG_CHECK_STATUS_OK(journal.value().close());
    }
    const std::string before = read_file(scratch.journal());
    {
        const RegionLock lock(scratch.journal(), 20000, 16);
        JournalReplayStats stats;
        EFG_CHECK_EQ(Journal::verify(scratch.journal(), stats).code(), StatusCode::IoError);
        EFG_CHECK_EQ(Journal::open(scratch.journal()).code(), StatusCode::IoError);
    }
    EFG_CHECK(read_file(scratch.journal()) == before);
}

#endif

// --- What a record leaves behind --------------------------------------------

EFG_TEST(contract_storage, configuration_that_could_not_be_recorded_does_not_take_effect) {
    const Scratch scratch;
    DurableGovernor::Options options = scratch.options();
    options.journal.max_record_bytes = 48;
    DurableGovernor store = open_store(options, 1);
    EFG_CHECK_EQ(store.record_policy(default_policy()).code(), StatusCode::Oversized);
    EFG_CHECK_EQ(store.record_capacity(capacity(ResourceId{1}, 1000, 10)).code(),
                 StatusCode::Oversized);
    EFG_CHECK_EQ(store.record_path(path(PathId{1}, {ResourceId{1}})).code(), StatusCode::Oversized);
    EFG_CHECK(store.governor().policy() == nullptr);
    EFG_CHECK(store.governor().capacities().find(ResourceId{1}) == nullptr);
    EFG_CHECK(store.governor().paths().find(PathId{1}) == nullptr);
    EFG_CHECK_STATUS_OK(store.close());
}

EFG_TEST(contract_storage, a_refused_sweep_leaves_no_record) {
    const Scratch scratch;
    DurableGovernor store = open_store(scratch.options(), 1);
    configure(store);
    EFG_CHECK_OK(store.record_tick(kStart + 500));
    EFG_CHECK_EQ(store.record_tick(kStart + 100).code(), StatusCode::Stale);
    EFG_CHECK_OK(store.record_tick(kStart + 600));
    EFG_CHECK_STATUS_OK(store.close());
    EFG_CHECK_EQ(count_records(scratch.journal(), RecordType::TickCommitted), 2u);
}

EFG_TEST(contract_storage, evidence_that_could_not_be_read_back_is_not_recorded) {
    const Scratch scratch;
    {
        DurableGovernor store = open_store(scratch.options(), 1);
        configure(store);
        FlowSample unknown = window(0);
        unknown.service_class = static_cast<ServiceClass>(9);
        unknown.provenance.digest = unknown.digest();
        EFG_CHECK(!store.record_evidence(unknown).ok());
        EFG_CHECK_STATUS_OK(store.close());
    }
    DurableGovernor store = open_store(scratch.options(), 2, kStart + 100);
    EFG_CHECK_STATUS_OK(store.close());
}

EFG_TEST(contract_storage, a_completion_survives_a_restart) {
    const Scratch scratch;
    {
        DurableGovernor store = open_store(scratch.options(), 1);
        qualify_flow(store);
        const u64 before = count_records(scratch.journal(), RecordType::FlowTransition);
        EFG_CHECK_EQ(complete(store, FlowId{77}, kStart + 40).code(), StatusCode::NotFound);
        EFG_CHECK_EQ(count_records(scratch.journal(), RecordType::FlowTransition), before);
        EFG_CHECK_STATUS_OK(complete(store, FlowId{1}, kStart + 40));
        EFG_CHECK_STATUS_OK(store.close());
    }
    DurableGovernor store = open_store(scratch.options(), 2, kStart + 100);
    const FlowLedger* ledger = store.governor().ledger(FlowId{1}, Generation::initial());
    EFG_REQUIRE(ledger != nullptr);
    EFG_CHECK(ledger->completed());
    EFG_CHECK_EQ(ledger->completed_at(), kStart + 40);
    EFG_CHECK_STATUS_OK(store.close());
}

EFG_TEST(contract_storage, a_closed_store_changes_nothing) {
    const Scratch scratch;
    DurableGovernor store = open_store(scratch.options(), 1);
    configure(store);
    EFG_CHECK_STATUS_OK(store.close());
    const std::string journal = read_file(scratch.journal());
    PolicyDocument next = default_policy();
    next.generation = Generation{2};
    EFG_CHECK_STATUS_OK(next.finalize());
    EFG_CHECK_EQ(store.record_policy(next).code(), StatusCode::Closed);
    const PolicyDocument* kept = store.governor().policy();
    EFG_CHECK(kept != nullptr && kept->generation == Generation{1});
    EFG_CHECK_EQ(store.compact_snapshot().code(), StatusCode::Closed);
    EFG_CHECK(!std::filesystem::exists(scratch.snapshot()));
    EFG_CHECK(read_file(scratch.journal()) == journal);
}

// --- Recovery ---------------------------------------------------------------

EFG_TEST(contract_storage, the_stored_incarnation_is_refused_without_a_snapshot) {
    const Scratch scratch;
    {
        DurableGovernor store = open_store(scratch.options(), 5);
        configure(store);
        EFG_CHECK_STATUS_OK(store.close());
    }
    const std::string before = read_file(scratch.journal());
    EFG_CHECK_EQ(DurableGovernor::open(scratch.options(), GovernorConfig{}, boot(5, 6), kStart).code(),
                 StatusCode::Conflict);
    EFG_CHECK_EQ(DurableGovernor::open(scratch.options(), GovernorConfig{}, boot(6, 5), kStart).code(),
                 StatusCode::EpochMismatch);
    EFG_CHECK(read_file(scratch.journal()) == before);
    {
        DurableGovernor store = open_store(scratch.options(), 6);
        EFG_CHECK_EQ(store.recovery().previous_boot.value(), 5u);
        EFG_CHECK_EQ(store.recovery().previous_epoch.value(), 5u);
        EFG_CHECK_STATUS_OK(store.close());
    }
    // The incarnation that restored the store is now the stored one.
    EFG_CHECK_EQ(DurableGovernor::open(scratch.options(), GovernorConfig{}, boot(6, 7), kStart).code(),
                 StatusCode::Conflict);
    EFG_CHECK_EQ(DurableGovernor::open(scratch.options(), GovernorConfig{}, boot(7, 6), kStart).code(),
                 StatusCode::EpochMismatch);
}

EFG_TEST(contract_storage, a_second_restart_after_a_snapshot_needs_a_newer_incarnation) {
    const Scratch scratch;
    {
        DurableGovernor store = open_store(scratch.options(), 1);
        configure(store);
        EFG_CHECK_STATUS_OK(store.compact_snapshot());
        EFG_CHECK_STATUS_OK(store.close());
    }
    {
        DurableGovernor store = open_store(scratch.options(), 2);
        EFG_CHECK_STATUS_OK(store.close());
    }
    EFG_CHECK_EQ(DurableGovernor::open(scratch.options(), GovernorConfig{}, boot(2, 3), kStart).code(),
                 StatusCode::Conflict);
    EFG_CHECK_EQ(DurableGovernor::open(scratch.options(), GovernorConfig{}, boot(3, 2), kStart).code(),
                 StatusCode::EpochMismatch);
}

EFG_TEST(contract_storage, a_journal_of_the_old_build_still_loads) {
    const Scratch scratch;
    {
        StatusOr<Journal> journal = Journal::open(scratch.journal());
        EFG_REQUIRE(journal.ok());
        EFG_CHECK_STATUS_OK(journal.value().append(RecordType::Begin, {}));
        ByteWriter policy(1u << 20);
        encode(policy, default_policy(kStart, 1u << 20));
        EFG_CHECK_STATUS_OK(journal.value().append(RecordType::PolicyAccepted, policy.buffer()));
        ByteWriter evidence(1024);
        encode(evidence, window(0));
        EFG_CHECK_STATUS_OK(journal.value().append(RecordType::FlowClassified, evidence.buffer()));
        EFG_CHECK_STATUS_OK(journal.value().append(RecordType::Shutdown, {}));
        EFG_CHECK_STATUS_OK(journal.value().close());
    }
    DurableGovernor store = open_store(scratch.options(), 1, kStart + 100);
    EFG_CHECK(store.governor().policy() != nullptr);
    EFG_CHECK_EQ(store.governor().flow_count(), 1u);
    EFG_CHECK_EQ(store.recovery().records_replayed, 4u);
    EFG_CHECK_EQ(store.recovery().previous_epoch.value(), 0u);
    EFG_CHECK_STATUS_OK(store.close());
}

EFG_TEST(contract_storage, state_replayed_from_the_journal_holds_no_authority) {
    const Scratch scratch;
    u64 live = 0;
    {
        DurableGovernor store = open_store(scratch.options(), 1);
        qualify_flow(store);
        live = store.governor().intents().live_count();
        EFG_CHECK_STATUS_OK(store.close());
    }
    DurableGovernor store = open_store(scratch.options(), 2, kStart + 60);
    EFG_CHECK_EQ(store.governor().intents().live_count(), 0u);
    StatusOr<FlowClassification> classification =
        store.governor().classification(FlowId{1}, Generation::initial(), kStart + 60);
    EFG_REQUIRE(classification.ok());
    EFG_CHECK_EQ(classification.value().state, ElephantState::Suspended);
    EFG_CHECK_EQ(classification.value().authority, AuthorityLevel::None);

    const RecoveryReport& report = store.recovery();
    EFG_CHECK_EQ(report.flows_restored, 1u);
    EFG_CHECK_EQ(report.flows_requiring_revalidation, 1u);
    EFG_CHECK_EQ(report.intents_fenced, live);
    EFG_CHECK_EQ(report.restored_tick, kStart + 40);
    EFG_CHECK_EQ(found(report, RecoveryDisposition::EvidenceRequiresRevalidation, ""), 1u);
    EFG_CHECK_EQ(found(report, RecoveryDisposition::StaleLiveAuthority, ""), live);
    EFG_CHECK_STATUS_OK(store.close());
}

EFG_TEST(contract_storage, a_flow_in_snapshot_and_journal_is_reported_once) {
    const Scratch scratch;
    {
        DurableGovernor store = open_store(scratch.options(), 1);
        qualify_flow(store);
        EFG_CHECK_STATUS_OK(store.compact_snapshot());
        EFG_CHECK_OK(store.record_evidence(window(4)));
        EFG_CHECK_OK(store.record_evidence(window(5)));
        EFG_CHECK_STATUS_OK(store.close());
    }
    DurableGovernor store = open_store(scratch.options(), 2, kStart + 45);
    EFG_CHECK_EQ(store.governor().intents().live_count(), 0u);
    EFG_CHECK_EQ(store.recovery().flows_restored, 1u);
    EFG_CHECK_EQ(store.recovery().flows_requiring_revalidation, 1u);
    EFG_CHECK_EQ(
        found(store.recovery(), RecoveryDisposition::EvidenceRequiresRevalidation, "elephants"), 1u);
    EFG_CHECK_STATUS_OK(store.close());
}

EFG_TEST(contract_storage, every_finding_is_reported_with_its_own_count) {
    const Scratch scratch;
    DurableGovernor::Options options = scratch.options();
    options.journal.fsync_on_commit = false;
    {
        DurableGovernor store = open_store(options, 1);
        qualify_flow(store);
        for (u64 i = 2; i <= 81; ++i) {
            EFG_CHECK_STATUS_OK(
                store.record_capacity(capacity(ResourceId{i}, 1000, 10, kStart, 1u << 20)));
        }
        EFG_CHECK_STATUS_OK(store.close());
    }
    write_file(scratch.journal(), read_file(scratch.journal()) + "torn");
    DurableGovernor store = open_store(options, 2, kStart + 100);
    const RecoveryReport& report = store.recovery();
    EFG_CHECK_STATUS_OK(report.validate());
    EFG_CHECK_EQ(found(report, RecoveryDisposition::DurableConfiguration, "capacity"), 81u);
    EFG_CHECK_EQ(found(report, RecoveryDisposition::DurableConfiguration, "policy"), 1u);
    EFG_CHECK_EQ(found(report, RecoveryDisposition::UnfinishedAttempt, "torn"), 1u);
    EFG_CHECK_EQ(found(report, RecoveryDisposition::EvidenceRequiresRevalidation, ""), 1u);
    EFG_CHECK(found(report, RecoveryDisposition::StaleLiveAuthority, "") > 0);
    EFG_CHECK_STATUS_OK(store.close());
}

EFG_TEST(contract_storage, a_recovery_tick_behind_the_snapshot_does_not_lose_it) {
    const Scratch scratch;
    {
        DurableGovernor store = open_store(scratch.options(), 1);
        qualify_flow(store);
        EFG_CHECK_STATUS_OK(store.compact_snapshot());
        EFG_CHECK_STATUS_OK(store.close());
    }
    DurableGovernor store = open_store(scratch.options(), 2, kStart);
    EFG_CHECK(store.recovery().snapshot_loaded);
    EFG_CHECK_EQ(store.recovery().restored_tick, kStart + 40);
    EFG_CHECK_EQ(store.governor().flow_count(), 1u);
    EFG_CHECK_EQ(store.governor().intents().live_count(), 0u);
    EFG_CHECK_STATUS_OK(store.close());
}

EFG_TEST(contract_storage, a_long_history_survives_a_compaction) {
    const Scratch scratch;
    DurableGovernor::Options options = scratch.options();
    options.journal.fsync_on_commit = false;
    constexpr u64 kWindows = limits::kMaxHistoryPerFlow + 40;
    {
        DurableGovernor store = open_store(options, 1);
        configure(store);
        for (u64 i = 0; i < kWindows; ++i) {
            EFG_CHECK_OK(store.record_evidence(window(i)));
        }
        EFG_CHECK_STATUS_OK(store.compact_snapshot());
        EFG_CHECK_STATUS_OK(store.close());
    }
    DurableGovernor store = open_store(options, 2, kStart + kWindows * 10);
    EFG_CHECK(store.recovery().snapshot_loaded);
    EFG_CHECK_EQ(store.governor().flow_count(), 1u);
    EFG_CHECK_STATUS_OK(store.close());
}

EFG_TEST(contract_storage, a_newer_or_larger_snapshot_is_refused_and_kept) {
    const Scratch scratch;
    {
        DurableGovernor store = open_store(scratch.options(), 1);
        qualify_flow(store);
        EFG_CHECK_OK(store.record_evidence(window(0, FlowId{2})));
        EFG_CHECK_STATUS_OK(store.compact_snapshot());
        EFG_CHECK_STATUS_OK(store.close());
    }
    const std::string intact = read_file(scratch.snapshot());

    // An intact snapshot above a bound of this configuration.
    DurableGovernor::Options small = scratch.options();
    small.snapshot.max_bytes = 512;
    EFG_CHECK_EQ(DurableGovernor::open(small, GovernorConfig{}, boot(2, 2), kStart + 100).code(),
                 StatusCode::Oversized);
    GovernorConfig one_flow;
    one_flow.max_flows = 1;
    EFG_CHECK_EQ(DurableGovernor::open(scratch.options(), one_flow, boot(2, 2), kStart + 100).code(),
                 StatusCode::Oversized);

    // A snapshot of a format this build does not know.
    std::string newer = intact;
    newer[8] = static_cast<char>(kSchemaVersion + 1);
    write_file(scratch.snapshot(), newer);
    EFG_CHECK_EQ(DurableGovernor::open(scratch.options(), GovernorConfig{}, boot(2, 2), kStart + 100)
                     .code(),
                 StatusCode::VersionMismatch);
    EFG_CHECK(read_file(scratch.snapshot()) == newer);

    write_file(scratch.snapshot(), intact);
    DurableGovernor store = open_store(scratch.options(), 2, kStart + 100);
    EFG_CHECK_EQ(store.governor().flow_count(), 2u);
    EFG_CHECK_STATUS_OK(store.close());
}

EFG_TEST(contract_storage, a_rejected_snapshot_leaves_nothing_half_restored) {
    const Scratch scratch;
    {
        DurableGovernor store = open_store(scratch.options(), 1);
        qualify_flow(store);
        EFG_CHECK_STATUS_OK(store.compact_snapshot());
        EFG_CHECK_STATUS_OK(store.close());
    }
    StatusOr<std::vector<std::byte>> payload = SnapshotFile::read(scratch.snapshot());
    EFG_REQUIRE(payload.ok());
    std::vector<std::byte> cut = payload.value();
    cut.resize(cut.size() - 40);
    EFG_CHECK_STATUS_OK(SnapshotFile::write_atomic(scratch.snapshot(), cut));

    DurableGovernor store = open_store(scratch.options(), 2, kStart + 100);
    EFG_CHECK(store.recovery().snapshot_rejected);
    EFG_CHECK(!store.recovery().snapshot_loaded);
    EFG_CHECK_EQ(found(store.recovery(), RecoveryDisposition::AmbiguousOutcome, "snapshot"), 1u);
    EFG_CHECK_EQ(store.governor().flow_count(), 0u);
    EFG_CHECK(store.governor().policy() == nullptr);
    EFG_CHECK_STATUS_OK(store.close());
}

EFG_TEST(contract_storage, bytes_behind_a_snapshot_are_damage) {
    const Scratch scratch;
    EFG_CHECK_STATUS_OK(SnapshotFile::write_atomic(scratch.snapshot(), bytes_of(64, 1)));
    write_file(scratch.snapshot(), read_file(scratch.snapshot()) + "more");
    EFG_CHECK_EQ(SnapshotFile::read(scratch.snapshot()).code(), StatusCode::Corrupt);
}

#ifdef _WIN32

EFG_TEST(contract_storage, a_locked_snapshot_is_not_lost_state) {
    const Scratch scratch;
    {
        DurableGovernor store = open_store(scratch.options(), 1);
        qualify_flow(store);
        EFG_CHECK_STATUS_OK(store.compact_snapshot());
        EFG_CHECK_STATUS_OK(store.close());
    }
    {
        const Handle exclusive(CreateFileW(scratch.snapshot().c_str(), GENERIC_READ, 0, nullptr,
                                           OPEN_EXISTING, 0, nullptr));
        EFG_CHECK_EQ(
            DurableGovernor::open(scratch.options(), GovernorConfig{}, boot(2, 2), kStart + 100).code(),
            StatusCode::IoError);
    }
    DurableGovernor store = open_store(scratch.options(), 2, kStart + 100);
    EFG_CHECK(store.recovery().snapshot_loaded);
    EFG_CHECK_STATUS_OK(store.close());
}

EFG_TEST(contract_storage, a_snapshot_that_cannot_be_examined_is_not_missing) {
    const Scratch scratch;
    {
        DurableGovernor store = open_store(scratch.options(), 1);
        qualify_flow(store);
        EFG_CHECK_STATUS_OK(store.compact_snapshot());
        EFG_CHECK_STATUS_OK(store.close());
    }
    // A name whose deletion is pending exists, but nobody can look at it.
    const Handle pending(CreateFileW(scratch.snapshot().c_str(), DELETE | GENERIC_READ,
                                     FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                     OPEN_EXISTING, 0, nullptr));
    FILE_DISPOSITION_INFO disposition{};
    disposition.DeleteFile = TRUE;
    EFG_REQUIRE(SetFileInformationByHandle(pending.get(), FileDispositionInfo, &disposition,
                                           sizeof(disposition)) != FALSE);
    EFG_CHECK_EQ(
        DurableGovernor::open(scratch.options(), GovernorConfig{}, boot(2, 2), kStart + 100).code(),
        StatusCode::IoError);
}

// --- Compaction -------------------------------------------------------------

EFG_TEST(contract_storage, a_compaction_that_stops_half_way_applies_nothing_twice) {
    const Scratch scratch;
    {
        DurableGovernor store = open_store(scratch.options(), 1);
        qualify_flow(store);
        {
            // The snapshot is installed, but the journal cannot be emptied.
            const MappedReader reader(scratch.journal());
            EFG_CHECK_EQ(store.compact_snapshot().code(), StatusCode::IoError);
        }
        (void)store.close();
    }
    DurableGovernor store = open_store(scratch.options(), 2, kStart + 45);
    EFG_CHECK(store.recovery().snapshot_loaded);
    EFG_CHECK_EQ(store.recovery().records_rejected, 0u);
    EFG_CHECK_EQ(found(store.recovery(), RecoveryDisposition::AmbiguousOutcome, ""), 0u);
    EFG_CHECK_EQ(found(store.recovery(), RecoveryDisposition::DurableConfiguration, "policy"), 0u);
    EFG_CHECK_EQ(store.governor().flow_count(), 1u);
    EFG_CHECK_STATUS_OK(store.close());
}

EFG_TEST(contract_storage, a_failed_compaction_leaves_the_store_open) {
    const Scratch scratch;
    {
        DurableGovernor store = open_store(scratch.options(), 1);
        qualify_flow(store);
        {
            const MappedReader reader(scratch.journal());
            EFG_CHECK(!store.compact_snapshot().ok());
        }
        // The record behind the interrupted compaction belongs to the journal.
        EFG_CHECK_STATUS_OK(store.record_path(path(PathId{2}, {ResourceId{1}}, kStart, 1u << 20)));
        EFG_CHECK_STATUS_OK(store.close());
    }
    {
        DurableGovernor store = open_store(scratch.options(), 2, kStart + 100);
        EFG_CHECK(store.governor().paths().find(PathId{1}) != nullptr);
        EFG_CHECK(store.governor().paths().find(PathId{2}) != nullptr);
        EFG_CHECK_STATUS_OK(store.compact_snapshot());
        EFG_CHECK_STATUS_OK(store.close());
    }
    DurableGovernor store = open_store(scratch.options(), 3, kStart + 100);
    EFG_CHECK(store.governor().paths().find(PathId{2}) != nullptr);
    EFG_CHECK_STATUS_OK(store.close());
}

#endif

EFG_TEST(contract_storage, a_full_journal_can_still_be_compacted_and_reopened) {
    const Scratch scratch;
    DurableGovernor::Options options = scratch.options();
    options.journal.max_file_bytes = 1500;
    {
        DurableGovernor store = open_store(options, 1);
        Status status;
        u64 resource = 1;
        for (; status.ok() && resource < 100; ++resource) {
            status = store.record_capacity(capacity(ResourceId{resource}, 1000, 10, kStart, 1u << 20));
        }
        EFG_CHECK_EQ(status.code(), StatusCode::Oversized);
        EFG_CHECK_EQ(store.governor().capacities().size(), resource - 2);
        EFG_CHECK_STATUS_OK(store.close());
    }
    DurableGovernor store = open_store(options, 2);
    EFG_CHECK_STATUS_OK(store.compact_snapshot());
    EFG_CHECK_STATUS_OK(
        store.record_capacity(capacity(ResourceId{500}, 1000, 10, kStart, 1u << 20)));
    EFG_CHECK_STATUS_OK(store.close());
}

EFG_TEST(contract_storage, every_record_counts_towards_the_configured_snapshot) {
    const Scratch on_commit;
    DurableGovernor::Options each = on_commit.options();
    each.snapshot_on_commit = true;
    DurableGovernor first = open_store(each, 1);
    EFG_CHECK_STATUS_OK(first.record_policy(default_policy(kStart, 1u << 20)));
    EFG_CHECK(std::filesystem::exists(on_commit.snapshot()));
    EFG_CHECK_STATUS_OK(first.close());

    const Scratch counted;
    DurableGovernor::Options every_two = counted.options();
    every_two.snapshot_every_records = 2;
    DurableGovernor second = open_store(every_two, 1);
    EFG_CHECK_STATUS_OK(second.record_capacity(capacity(ResourceId{1}, 1000, 10)));
    EFG_CHECK(!std::filesystem::exists(counted.snapshot()));
    EFG_CHECK_STATUS_OK(second.record_capacity(capacity(ResourceId{2}, 1000, 10)));
    EFG_CHECK(std::filesystem::exists(counted.snapshot()));
    EFG_CHECK_STATUS_OK(second.close());

    DurableGovernor reopened = open_store(every_two, 2);
    EFG_CHECK_EQ(reopened.governor().capacities().size(), 2u);
    EFG_CHECK_STATUS_OK(reopened.close());
}

// --- Encodings --------------------------------------------------------------

EFG_TEST(contract_storage, a_large_encoding_is_not_copied_for_every_field) {
    ByteWriter writer(1u << 20);
    std::size_t moves = 0;
    std::size_t capacity_seen = writer.buffer().capacity();
    for (u64 i = 0; i < 16384; ++i) {
        EFG_REQUIRE(writer.write_u64(i));
        if (writer.buffer().capacity() != capacity_seen) {
            capacity_seen = writer.buffer().capacity();
            ++moves;
        }
    }
    EFG_CHECK(moves <= 64u);
    EFG_CHECK(capacity_seen <= (1u << 20));
}

EFG_TEST(contract_storage, an_undefined_flag_is_refused) {
    AuthorityVector authority;
    authority.bound_flags = 1u << 20;
    ByteWriter vector_writer(1024);
    encode(vector_writer, authority);
    ByteReader vector_reader(vector_writer.buffer());
    AuthorityVector decoded;
    EFG_CHECK_EQ(decode(vector_reader, decoded).code(), StatusCode::Corrupt);

    GovernanceIntent intent;
    intent.suppressed = static_cast<SuppressReason>(1u << 25);
    ByteWriter intent_writer(1024);
    encode(intent_writer, intent);
    ByteReader intent_reader(intent_writer.buffer());
    GovernanceIntent decoded_intent;
    EFG_CHECK_EQ(decode(intent_reader, decoded_intent).code(), StatusCode::Corrupt);
}

// --- Benchmark --------------------------------------------------------------

namespace {

PopulationSpec small_population() {
    PopulationSpec spec;
    spec.mice = 12;
    spec.elephants = 4;
    spec.ticks = 32;
    spec.window_ticks = 4;
    return spec;
}

}  // namespace

EFG_TEST(contract_storage, a_population_that_does_not_fit_its_arithmetic_is_refused) {
    PopulationSpec wrapped = small_population();
    wrapped.mice = std::numeric_limits<std::size_t>::max();
    wrapped.elephants = 2;
    EFG_CHECK_EQ(wrapped.validate().code(), StatusCode::Oversized);

    PopulationSpec large = small_population();
    large.resource_capacity = 18446744073709552ull;  // times 1000 this wraps to 384
    EFG_CHECK_EQ(large.validate().code(), StatusCode::OutOfRange);

    PopulationSpec fast = small_population();
    fast.elephant_rate_hi = std::numeric_limits<u64>::max() / 8u;
    EFG_CHECK_EQ(fast.validate().code(), StatusCode::OutOfRange);

    PopulationSpec endless = small_population();
    endless.ticks = std::numeric_limits<u64>::max();
    endless.window_ticks = endless.ticks;
    EFG_CHECK_EQ(endless.validate().code(), StatusCode::OutOfRange);
}

EFG_TEST(contract_storage, a_benchmark_reports_only_work_it_completed) {
    GovernorConfig config;
    config.max_flows = 6;
    StatusOr<BenchmarkResult> bounded = run_benchmark(small_population(), config);
    EFG_REQUIRE(bounded.ok());
    const BenchmarkResult& value = bounded.value();
    EFG_CHECK_EQ(value.flows, 6u);
    EFG_CHECK_EQ(value.final_elephants + value.final_not_elephants + value.final_unknown +
                     value.final_suspended,
                 6u);

    // A sweep before the last evidence cannot run, so there is no final state.
    PopulationSpec early = small_population();
    early.sweep_after_ticks = 4;
    EFG_CHECK(!run_benchmark(early).ok());
}

// --- Tools ------------------------------------------------------------------

#if defined(_WIN32) && defined(EFG_TEST_GOVERNOR_BINARY) && defined(EFG_TEST_BENCH_BINARY)

namespace {

constexpr const char* kScenario =
    " --mice 64 --elephants 16 --ticks 64 --window 4 --resources 4 --capacity 65536"
    " --reserved 8192 --paths 8 --path-resources 2";

SECURITY_ATTRIBUTES inheritable() {
    SECURITY_ATTRIBUTES attributes{};
    attributes.nLength = sizeof(attributes);
    attributes.bInheritHandle = TRUE;
    return attributes;
}

/// Run a tool to its end. Its output goes to `output`, or nowhere.
int run_tool(const char* binary, const std::string& arguments, HANDLE output = nullptr) {
    SECURITY_ATTRIBUTES attributes = inheritable();
    const Handle null(CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE, &attributes, OPEN_EXISTING, 0,
                                  nullptr));
    STARTUPINFOA startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = null.get();
    startup.hStdOutput = output != nullptr ? output : null.get();
    startup.hStdError = null.get();
    std::string line = "\"" + std::string{binary} + "\"" + arguments;
    PROCESS_INFORMATION info{};
    EFG_CHECK(CreateProcessA(nullptr, line.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr,
                             nullptr, &startup, &info) != FALSE);
    const Handle thread(info.hThread);
    const Handle process(info.hProcess);
    WaitForSingleObject(process.get(), INFINITE);
    DWORD code = 0;
    EFG_CHECK(GetExitCodeProcess(process.get(), &code) != FALSE);
    return static_cast<int>(code);
}

std::string output_of(const char* binary, const std::string& arguments,
                      const std::filesystem::path& file) {
    SECURITY_ATTRIBUTES attributes = inheritable();
    Handle output(CreateFileW(file.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &attributes,
                              CREATE_ALWAYS, 0, nullptr));
    EFG_CHECK_EQ(run_tool(binary, arguments, output.get()), 0);
    output.close();
    return read_file(file);
}

std::string value_after(const std::string& text, const std::string& name) {
    const std::size_t at = text.find(name);
    EFG_CHECK(at != std::string::npos);
    std::size_t end = at + name.size();
    while (end < text.size() && text[end] >= '0' && text[end] <= '9') {
        ++end;
    }
    return text.substr(at + name.size(), end - at - name.size());
}

}  // namespace

EFG_TEST(contract_storage, a_command_line_that_cannot_be_followed_is_refused) {
    for (const char* binary : {EFG_TEST_GOVERNOR_BINARY, EFG_TEST_BENCH_BINARY}) {
        EFG_CHECK_EQ(run_tool(binary, kScenario), 0);
        // The last occurrence of an option wins.
        EFG_CHECK_EQ(run_tool(binary, std::string{kScenario} + " --mice 8"), 0);
        for (const char* wrong :
             {" --mice 1x", " --mice -1", " --mice 99999999999999999999999", " --mise 4", " stray",
              " --mice", " --mice=", " --mice 5000000", " --seed", " --protected-bp 4294967297",
              " --samples-per-flow 1000", " --capacity 18446744073709552"}) {
            if (run_tool(binary, std::string{kScenario} + wrong) != 2) {
                EFG_FAIL(std::string{"accepted:"} + wrong);
            }
        }
    }
}

EFG_TEST(contract_storage, text_and_report_show_the_same_run) {
    const Scratch scratch;
    const std::filesystem::path report = scratch.path() / "report.json";
    const std::string explained =
        output_of(EFG_TEST_GOVERNOR_BINARY,
                  std::string{kScenario} + " --explain 3 --report \"" + report.string() + "\"",
                  scratch.path() / "explained.txt");
    const std::string json = read_file(report);
    EFG_CHECK_EQ(value_after(explained, " decisions="), value_after(json, "\"decisions\": "));
    EFG_CHECK_EQ(value_after(explained, " elephant="), value_after(json, "\"elephant_decisions\": "));
    EFG_CHECK_EQ(value_after(explained, "decision_digest="),
                 value_after(json, "\"decision_digest\": "));
    // How many flows are explained does not change what was decided.
    const std::string silent = output_of(
        EFG_TEST_GOVERNOR_BINARY, std::string{kScenario} + " --explain 0", scratch.path() / "silent.txt");
    EFG_CHECK_EQ(value_after(explained, "decision_digest="), value_after(silent, "decision_digest="));
}

EFG_TEST(contract_storage, output_that_could_not_be_written_is_a_failure) {
    const Scratch scratch;
    SECURITY_ATTRIBUTES attributes = inheritable();
    const Handle read_only(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                       &attributes, OPEN_EXISTING, 0, nullptr));
    EFG_CHECK_EQ(run_tool(EFG_TEST_GOVERNOR_BINARY, kScenario, read_only.get()), 5);
    EFG_CHECK_EQ(run_tool(EFG_TEST_BENCH_BINARY, kScenario, read_only.get()), 3);

    // The report file exists, but none of its bytes can be written.
    const std::filesystem::path report = scratch.path() / "report.json";
    write_file(report, "");
    const RegionLock lock(report, 0, 1u << 20);
    EFG_CHECK_EQ(run_tool(EFG_TEST_GOVERNOR_BINARY,
                          std::string{kScenario} + " --report \"" + report.string() + "\""),
                 5);
    EFG_CHECK_EQ(run_tool(EFG_TEST_BENCH_BINARY,
                          std::string{kScenario} + " --json \"" + report.string() + "\""),
                 3);
}

#endif
