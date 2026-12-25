// Elephant Flow Governor - durable state implementation.
// Copyright 2026 Summon Software Labs.
// SPDX-License-Identifier: Apache-2.0

#include "efg/persistence.hpp"

#include <cstdio>
#include <cstring>
#include <set>
#include <string>
#include <system_error>
#include <utility>

#include "efg/codec.hpp"
#include "efg/text.hpp"

#ifdef _WIN32
#include <io.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace efg {
namespace {

constexpr char kJournalMagic[8] = {'E', 'F', 'G', 'J', 'R', 'N', 'L', '1'};
constexpr u16 kRecordMagic = 0xEF6Au;
constexpr std::size_t kJournalHeaderBytes = 16;
constexpr std::size_t kRecordHeaderBytes = 20;

std::FILE* as_file(void* handle) { return static_cast<std::FILE*>(handle); }

// The native form of the path is used: the narrow form of a Windows path cannot
// name a directory outside the system code page.
std::FILE* open_file(const std::filesystem::path& path, const char* mode) {
#ifdef _WIN32
    const std::wstring native_mode(mode, mode + std::strlen(mode));
    return _wfopen(path.c_str(), native_mode.c_str());
#else
    return std::fopen(path.c_str(), mode);
#endif
}

enum class Presence { Missing, Present, Unknown };

// A file that exists but cannot be examined is not a missing file. The attribute
// query is used on Windows because not every library reports a denied name.
Presence presence_of(const std::filesystem::path& path) {
#ifdef _WIN32
    if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) {
        return Presence::Present;
    }
    const DWORD code = GetLastError();
    return code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND ? Presence::Missing
                                                                        : Presence::Unknown;
#else
    std::error_code error;
    const bool exists = std::filesystem::exists(path, error);
    if (error) {
        return Presence::Unknown;
    }
    return exists ? Presence::Present : Presence::Missing;
#endif
}

Status truncate_file(std::FILE* file, u64 size) {
#ifdef _WIN32
    FILE_END_OF_FILE_INFO end{};
    end.EndOfFile.QuadPart = static_cast<LONGLONG>(size);
    const HANDLE handle = reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(file)));
    if (SetFileInformationByHandle(handle, FileEndOfFileInfo, &end, sizeof(end)) == 0) {
        return make_status(StatusCode::IoError, "journal could not be truncated");
    }
#else
    if (::ftruncate(fileno(file), static_cast<off_t>(size)) != 0) {
        return make_status(StatusCode::IoError, "journal could not be truncated");
    }
#endif
    return {};
}

Status flush_to_stable(std::FILE* file) {
    if (std::fflush(file) != 0) {
        return make_status(StatusCode::IoError, "flush failed");
    }
#ifdef _WIN32
    if (_commit(_fileno(file)) != 0) {
        return make_status(StatusCode::IoError, "commit to stable storage failed");
    }
#else
    if (::fsync(fileno(file)) != 0) {
        return make_status(StatusCode::IoError, "fsync failed");
    }
#endif
    return {};
}

Status rename_over(const std::filesystem::path& from, const std::filesystem::path& to) {
#ifdef _WIN32
    // While a reader has the destination open (an inspection, an antivirus or
    // indexing scan) the replacement fails until the reader closes the file, so
    // it is retried for a bounded time (about 2 s) instead of failing the write.
    // A directory in the way is not transient and fails at once.
    for (int attempt = 0;; ++attempt) {
        if (MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) !=
            0) {
            return {};
        }
        const DWORD code = GetLastError();
        const DWORD attributes = GetFileAttributesW(to.c_str());
        const bool directory =
            attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        const bool transient = (code == ERROR_ACCESS_DENIED || code == ERROR_SHARING_VIOLATION ||
                                code == ERROR_LOCK_VIOLATION) &&
                               !directory;
        if (!transient || attempt >= 100) {
            return make_status(StatusCode::IoError, "atomic rename failed");
        }
        Sleep(20);
    }
#else
    std::error_code error;
    std::filesystem::rename(from, to, error);
    if (error) {
        return make_status(StatusCode::IoError, "atomic rename failed");
    }
    // The new name itself is durable only once its directory is.
    const std::filesystem::path parent = to.has_parent_path() ? to.parent_path() : ".";
    const int directory = ::open(parent.c_str(), O_RDONLY);
    if (directory < 0) {
        return make_status(StatusCode::IoError, "directory could not be opened for a flush");
    }
    const int flushed = ::fsync(directory);
    ::close(directory);
    if (flushed != 0) {
        return make_status(StatusCode::IoError, "directory flush failed");
    }
    return {};
#endif
}

// A journal appears under its name complete with its header, so an interrupted
// creation cannot leave a file that every later start refuses as damaged.
Status create_journal(const std::filesystem::path& path) {
    std::filesystem::path temporary = path;
    temporary += ".tmp";
    std::FILE* created = open_file(temporary, "wb");
    if (created == nullptr) {
        return make_status(StatusCode::IoError, "journal could not be created");
    }
    ByteWriter header(kJournalHeaderBytes);
    header.write_bytes(std::span<const std::byte>(
        reinterpret_cast<const std::byte*>(kJournalMagic), sizeof(kJournalMagic)));
    header.write_u32(kSchemaVersion);
    const u32 header_crc = crc32c(std::span<const std::byte>(header.buffer().data(), 12));
    header.write_u32(header_crc);
    const std::size_t written =
        std::fwrite(header.buffer().data(), 1, header.buffer().size(), created);
    Status status = written == header.buffer().size()
                        ? flush_to_stable(created)
                        : make_status(StatusCode::IoError, "journal header write failed");
    if (std::fclose(created) != 0 && status.ok()) {
        status = make_status(StatusCode::IoError, "journal header write failed");
    }
    if (status.ok()) {
        status = rename_over(temporary, path);
    }
    if (!status.ok()) {
        std::error_code error;
        std::filesystem::remove(temporary, error);
    }
    return status;
}

// True for a status that says the bytes themselves are damaged. Everything else
// (a locked file, a newer format, a bound of the configuration) concerns an
// artifact that may be intact and must not be given up as lost.
bool is_damage(StatusCode code) noexcept {
    return code == StatusCode::Truncated || code == StatusCode::Corrupt ||
           code == StatusCode::IntegrityFailure;
}

}  // namespace

std::string_view to_string(RecordType type) noexcept {
    switch (type) {
        case RecordType::Begin: return "begin";
        case RecordType::PolicyAccepted: return "policy_accepted";
        case RecordType::CapacityAccepted: return "capacity_accepted";
        case RecordType::PathAccepted: return "path_accepted";
        case RecordType::FlowClassified: return "flow_classified";
        case RecordType::FlowTransition: return "flow_transition";
        case RecordType::IntentRecorded: return "intent_recorded";
        case RecordType::IntentTransition: return "intent_transition";
        case RecordType::IntentFenced: return "intent_fenced";
        case RecordType::TickCommitted: return "tick_committed";
        case RecordType::Snapshot: return "snapshot";
        case RecordType::Shutdown: return "shutdown";
        case RecordType::Count: return "count";
    }
    return "begin";
}

std::string_view to_string(RecoveryDisposition disposition) noexcept {
    switch (disposition) {
        case RecoveryDisposition::DurableConfiguration: return "durable_configuration";
        case RecoveryDisposition::CommittedState: return "committed_state";
        case RecoveryDisposition::UnfinishedAttempt: return "unfinished_attempt";
        case RecoveryDisposition::AmbiguousOutcome: return "ambiguous_outcome";
        case RecoveryDisposition::StaleLiveAuthority: return "stale_live_authority";
        case RecoveryDisposition::EvidenceRequiresRevalidation: return "evidence_requires_revalidation";
    }
    return "durable_configuration";
}

Status RecoveryReport::validate() const {
    if (records_replayed + records_rejected > limits::kMaxJournalReplayRecords) {
        return make_status(StatusCode::Oversized, "replay counters exceed the supported range");
    }
    if (findings.size() > 64) {
        return make_status(StatusCode::Oversized, "recovery findings exceed the report ceiling");
    }
    return {};
}

// --- Journal ----------------------------------------------------------------

Journal::~Journal() {
    if (is_open()) {
        (void)close();
    }
}

Journal::Journal(Journal&& other) noexcept
    : path_(std::move(other.path_)), file_(other.file_), options_(other.options_),
      sequence_(other.sequence_), size_bytes_(other.size_bytes_), torn_tail_(other.torn_tail_),
      failed_write_(other.failed_write_) {
    other.file_ = nullptr;
    other.sequence_ = 0;
    other.size_bytes_ = 0;
    other.torn_tail_ = false;
    other.failed_write_ = false;
}

Journal& Journal::operator=(Journal&& other) noexcept {
    if (this != &other) {
        if (is_open()) {
            (void)close();
        }
        path_ = std::move(other.path_);
        file_ = other.file_;
        options_ = other.options_;
        sequence_ = other.sequence_;
        size_bytes_ = other.size_bytes_;
        torn_tail_ = other.torn_tail_;
        failed_write_ = other.failed_write_;
        other.file_ = nullptr;
        other.sequence_ = 0;
        other.size_bytes_ = 0;
        other.torn_tail_ = false;
        other.failed_write_ = false;
    }
    return *this;
}

StatusOr<Journal> Journal::open(const std::filesystem::path& path, Options options) {
    if (path.empty()) {
        return make_status(StatusCode::InvalidArgument, "journal path is empty");
    }
    if (options.max_record_bytes == 0 ||
        options.max_record_bytes > limits::kMaxJournalRecordBytes) {
        return make_status(StatusCode::OutOfRange, "journal record ceiling is outside the range");
    }

    std::error_code error;
    if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path(), error);
        if (error) {
            return make_status(StatusCode::IoError, "journal directory could not be created");
        }
    }

    const Presence presence = presence_of(path);
    if (presence == Presence::Unknown) {
        return make_status(StatusCode::IoError, "journal existence could not be determined");
    }

    Journal journal;
    journal.path_ = path;
    journal.options_ = options;

    if (presence == Presence::Missing) {
        EFG_TRY(create_journal(path));
    } else {
        // Validate the existing header. A damaged header is refused, never
        // repaired: the operator is told rather than silently losing history.
        std::FILE* existing = open_file(path, "rb");
        if (existing == nullptr) {
            return make_status(StatusCode::IoError, "existing journal could not be opened");
        }
        std::byte buffer[kJournalHeaderBytes];
        const std::size_t read = std::fread(buffer, 1, sizeof(buffer), existing);
        const bool unreadable = std::ferror(existing) != 0;
        std::fclose(existing);
        if (unreadable) {
            return make_status(StatusCode::IoError, "existing journal could not be read");
        }
        if (read != sizeof(buffer)) {
            return make_status(StatusCode::Truncated, "journal header is truncated");
        }
        if (std::memcmp(buffer, kJournalMagic, sizeof(kJournalMagic)) != 0) {
            return make_status(StatusCode::Corrupt, "journal magic does not match");
        }
        const u32 crc = crc32c(std::span<const std::byte>(buffer, 12));
        u32 stored_crc = 0;
        std::memcpy(&stored_crc, buffer + 12, sizeof(stored_crc));
        if (crc != stored_crc) {
            return make_status(StatusCode::IntegrityFailure, "journal header checksum does not match");
        }
        u32 schema = 0;
        std::memcpy(&schema, buffer + 8, sizeof(schema));
        if (schema != kSchemaVersion) {
            return make_status(StatusCode::VersionMismatch, "journal schema version is not supported");
        }
    }

    // Recover the sequence counter and the end of the intact prefix. A journal
    // that could not be read to its end is refused: what follows an unreadable
    // place is not a torn tail.
    JournalReplayStats stats;
    const Status verified = Journal::verify(path, stats);
    if (!verified.ok() && verified.code() != StatusCode::IntegrityFailure && !stats.oversize_record) {
        return verified;
    }
    const auto size = std::filesystem::file_size(path, error);
    if (error) {
        return make_status(StatusCode::IoError, "journal size could not be determined");
    }

    std::FILE* append = open_file(path, "ab");
    if (append == nullptr) {
        return make_status(StatusCode::IoError, "journal could not be opened for append");
    }
    // Without a buffer a failed write leaves nothing behind that a later flush
    // could still bring into the file.
    std::setvbuf(append, nullptr, _IONBF, 0);
    journal.file_ = append;
    journal.sequence_ = stats.sequence_last;
    journal.size_bytes_ = kJournalHeaderBytes + stats.bytes;
    // The torn bytes stay until the next append, so that opening alone changes
    // nothing and a replay can still report them.
    journal.torn_tail_ = size != journal.size_bytes_;
    return journal;
}

StatusOr<Journal> Journal::open(const std::filesystem::path& path) {
    return open(path, Options{});
}

Status Journal::append(RecordType type, std::span<const std::byte> payload, bool durable) {
    return append_record(type, payload, durable, true);
}

Status Journal::append(RecordType type, std::span<const std::byte> payload) {
    return append(type, payload, true);
}

Status Journal::append_record(RecordType type, std::span<const std::byte> payload, bool durable,
                              bool bounded) {
    if (!is_open()) {
        return make_status(StatusCode::Closed, "journal is not open");
    }
    if (static_cast<u16>(type) == 0 || type >= RecordType::Count) {
        return make_status(StatusCode::InvalidArgument, "record type is not appendable");
    }
    if (payload.size() > options_.max_record_bytes) {
        return make_status(StatusCode::Oversized, "journal record exceeds the configured ceiling");
    }
    const std::size_t record_bytes = kRecordHeaderBytes + payload.size() + 4u;
    if (bounded && (record_bytes > options_.max_file_bytes ||
                    size_bytes_ > options_.max_file_bytes - record_bytes)) {
        return make_status(StatusCode::Oversized, "journal file ceiling would be exceeded");
    }
    if (sequence_ == UINT64_MAX) {
        return make_status(StatusCode::Overflow, "journal sequence is exhausted");
    }
    // A record behind torn bytes could never be read again.
    if (torn_tail_) {
        EFG_TRY(cut_tail());
    }

    ByteWriter writer(record_bytes);
    writer.write_u16(kRecordMagic);
    writer.write_u16(static_cast<u16>(type));
    writer.write_u32(kSchemaVersion);
    writer.write_u32(static_cast<u32>(payload.size()));
    writer.write_u64(sequence_ + 1);
    writer.write_bytes(payload);
    const u32 payload_crc = crc32c(payload);
    std::byte crc_bytes[4];
    std::memcpy(crc_bytes, &payload_crc, sizeof(payload_crc));
    writer.write_bytes(crc_bytes);

    std::FILE* file = as_file(file_);
    Status status =
        std::fwrite(writer.buffer().data(), 1, writer.buffer().size(), file) == writer.buffer().size()
            ? Status{}
            : make_status(StatusCode::IoError, "journal record write failed");
    if (status.ok() && durable && options_.fsync_on_commit) {
        status = flush_to_stable(file);
    }
    if (!status.ok()) {
        // The caller is told that the record failed, so no part of it may stay:
        // a complete one would be applied by the next recovery, a partial one
        // would hide everything appended after it.
        std::clearerr(file);
        torn_tail_ = true;
        failed_write_ = true;
        (void)cut_tail();
        return status;
    }

    ++sequence_;
    size_bytes_ += record_bytes;
    return {};
}

Status Journal::rewind(u64 size, u64 sequence) {
    if (!is_open()) {
        return make_status(StatusCode::Closed, "journal is not open");
    }
    size_bytes_ = size;
    sequence_ = sequence;
    torn_tail_ = true;
    failed_write_ = true;
    return cut_tail();
}

Status Journal::cut_tail() {
    EFG_TRY(truncate_file(as_file(file_), size_bytes_));
    EFG_TRY(flush_to_stable(as_file(file_)));
    torn_tail_ = false;
    failed_write_ = false;
    return {};
}

Status Journal::sync() {
    if (!is_open()) {
        return make_status(StatusCode::Closed, "journal is not open");
    }
    return flush_to_stable(as_file(file_));
}

Status Journal::reset() {
    if (!is_open()) {
        return make_status(StatusCode::Closed, "journal is not open");
    }
    // The records are cut off behind the header. The header is never rewritten,
    // so no interruption leaves a journal that the next start refuses, and a
    // failed reset leaves the journal open with everything it held.
    std::FILE* file = as_file(file_);
    EFG_TRY(truncate_file(file, kJournalHeaderBytes));
    sequence_ = 0;
    size_bytes_ = kJournalHeaderBytes;
    torn_tail_ = false;
    failed_write_ = false;
    return flush_to_stable(file);
}

Status Journal::close() {
    if (!is_open()) {
        return {};
    }
    std::FILE* file = as_file(file_);
    Status status = failed_write_ ? cut_tail() : Status{};
    const Status flushed = flush_to_stable(file);
    const int result = std::fclose(file);
    file_ = nullptr;
    torn_tail_ = false;
    failed_write_ = false;
    if (status.ok()) {
        status = flushed;
    }
    if (status.ok() && result != 0) {
        status = make_status(StatusCode::IoError, "journal close failed");
    }
    return status;
}

Status Journal::parse_header(std::span<const std::byte> bytes, std::size_t max_record_bytes,
                             RecordType& type, u32& payload_length, u64& sequence,
                             std::size_t& header_size) {
    header_size = kRecordHeaderBytes;
    if (bytes.size() < kRecordHeaderBytes) {
        return make_status(StatusCode::Truncated, "journal record header is truncated");
    }
    ByteReader reader(bytes.first(kRecordHeaderBytes));
    u16 magic = 0;
    u16 raw_type = 0;
    u32 schema = 0;
    if (!reader.read_u16(magic) || !reader.read_u16(raw_type)) {
        return make_status(StatusCode::Truncated, "journal record prefix is truncated");
    }
    if (magic != kRecordMagic) {
        return make_status(StatusCode::Corrupt, "journal record magic does not match");
    }
    if (raw_type == 0 || raw_type >= static_cast<u16>(RecordType::Count)) {
        return make_status(StatusCode::Corrupt, "journal record type is not recognized");
    }
    if (!reader.read_u32(schema)) {
        return make_status(StatusCode::Truncated, "journal record schema is truncated");
    }
    if (schema != kSchemaVersion) {
        return make_status(StatusCode::VersionMismatch, "journal record schema is not supported");
    }
    if (!reader.read_u32(payload_length) || !reader.read_u64(sequence)) {
        return make_status(StatusCode::Truncated, "journal record body is truncated");
    }
    if (payload_length > max_record_bytes) {
        return make_status(StatusCode::Oversized, "journal record length exceeds the ceiling");
    }
    type = static_cast<RecordType>(raw_type);
    return {};
}

Status Journal::replay(const std::filesystem::path& path,
                       const std::function<Status(RecordType, std::span<const std::byte>, u64)>& visitor,
                       JournalReplayStats& stats) {
    stats = JournalReplayStats{};
    std::error_code error;
    const Presence presence = presence_of(path);
    if (presence == Presence::Missing) {
        stats.header_invalid = true;
        return make_status(StatusCode::NotFound, "journal file does not exist");
    }
    std::FILE* file = presence == Presence::Present ? open_file(path, "rb") : nullptr;
    if (file == nullptr) {
        return make_status(StatusCode::IoError, "journal could not be opened for replay");
    }
    std::byte header[kJournalHeaderBytes];
    const std::size_t header_bytes = std::fread(header, 1, sizeof(header), file);
    if (std::ferror(file) != 0) {
        std::fclose(file);
        return make_status(StatusCode::IoError, "journal could not be read");
    }
    if (header_bytes != sizeof(header) ||
        std::memcmp(header, kJournalMagic, sizeof(kJournalMagic)) != 0) {
        std::fclose(file);
        stats.header_invalid = true;
        return make_status(StatusCode::Corrupt, "journal header is invalid");
    }
    u32 stored_crc = 0;
    std::memcpy(&stored_crc, header + 12, sizeof(stored_crc));
    if (crc32c(std::span<const std::byte>(header, 12)) != stored_crc) {
        std::fclose(file);
        stats.header_invalid = true;
        return make_status(StatusCode::IntegrityFailure, "journal header checksum does not match");
    }
    u32 file_schema = 0;
    std::memcpy(&file_schema, header + 8, sizeof(file_schema));
    if (file_schema != kSchemaVersion) {
        std::fclose(file);
        stats.header_invalid = true;
        return make_status(StatusCode::VersionMismatch, "journal schema version is not supported");
    }

    const auto total = std::filesystem::file_size(path, error);
    if (error) {
        std::fclose(file);
        return make_status(StatusCode::IoError, "journal size could not be determined");
    }

    std::vector<std::byte> buffer;
    buffer.resize(64u * 1024u);

    // Records start after the fixed file header and are read in one pass: a seek
    // takes a long, which cannot address a journal beyond 2 GiB everywhere.
    u64 cursor = kJournalHeaderBytes;

    while (true) {
        stats.bytes = cursor - kJournalHeaderBytes;
        if (cursor + kRecordHeaderBytes + 4u > total) {
            if (cursor != total) {
                stats.truncated_tail = true;
            }
            break;
        }
        const std::size_t header_read = std::fread(buffer.data(), 1, kRecordHeaderBytes, file);
        if (header_read < kRecordHeaderBytes) {
            if (std::ferror(file) != 0) {
                std::fclose(file);
                return make_status(StatusCode::IoError, "journal could not be read");
            }
            stats.truncated_tail = true;
            break;
        }
        RecordType type = RecordType::Begin;
        u32 payload_length = 0;
        u64 sequence = 0;
        std::size_t header_size = 0;
        const Status parsed = Journal::parse_header(
            std::span<const std::byte>(buffer.data(), kRecordHeaderBytes),
            limits::kMaxJournalRecordBytes, type, payload_length, sequence, header_size);
        if (!parsed.ok()) {
            if (parsed.code() == StatusCode::Oversized) {
                stats.oversize_record = true;
                std::fclose(file);
                return parsed;
            }
            stats.truncated_tail = true;
            break;
        }
        const u64 record_total = kRecordHeaderBytes + payload_length + 4u;
        if (cursor + record_total > total) {
            stats.truncated_tail = true;
            break;
        }
        if (buffer.size() < payload_length + 4u) {
            buffer.resize(payload_length + 4u);
        }
        const std::size_t body_read =
            std::fread(buffer.data(), 1, payload_length + 4u, file);
        if (body_read < payload_length + 4u) {
            if (std::ferror(file) != 0) {
                std::fclose(file);
                return make_status(StatusCode::IoError, "journal could not be read");
            }
            stats.truncated_tail = true;
            break;
        }
        const u32 expected_crc = crc32c(std::span<const std::byte>(buffer.data(), payload_length));
        u32 stored_payload_crc = 0;
        std::memcpy(&stored_payload_crc, buffer.data() + payload_length, sizeof(stored_payload_crc));
        if (expected_crc != stored_payload_crc) {
            // A damaged record in the middle of the file cannot be resynchronised.
            // It is reported as an ambiguous outcome rather than applied.
            ++stats.rejected;
            std::fclose(file);
            return make_status(StatusCode::IntegrityFailure,
                               "journal record checksum does not match");
        }
        if (sequence <= stats.sequence_last) {
            // The journal only ever counts upwards: this record was written
            // before one that was already applied and must not be applied again.
            ++stats.rejected;
            std::fclose(file);
            return make_status(StatusCode::IntegrityFailure,
                               "journal record sequence does not advance");
        }
        const Status applied = visitor(type, std::span<const std::byte>(buffer.data(), payload_length),
                                       sequence);
        if (!applied.ok()) {
            ++stats.rejected;
            std::fclose(file);
            return applied;
        }
        ++stats.records;
        cursor += record_total;
        stats.sequence_last = sequence;
    }

    std::fclose(file);
    return {};
}

Status Journal::verify(const std::filesystem::path& path, JournalReplayStats& stats) {
    return Journal::replay(path, [](RecordType, std::span<const std::byte>, u64) { return Status{}; },
                           stats);
}

// --- Snapshot ---------------------------------------------------------------

namespace {

constexpr char kSnapshotMagic[8] = {'E', 'F', 'G', 'S', 'N', 'A', 'P', '1'};
constexpr std::size_t kSnapshotHeaderBytes = 24;  // magic 8 + schema 4 + length 8 + crc 4

}  // namespace

Status SnapshotFile::write_atomic(const std::filesystem::path& path,
                                  std::span<const std::byte> payload, Options options) {
    if (path.empty()) {
        return make_status(StatusCode::InvalidArgument, "snapshot path is empty");
    }
    if (payload.size() > options.max_bytes) {
        return make_status(StatusCode::Oversized, "snapshot exceeds the configured ceiling");
    }
    std::error_code error;
    if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path(), error);
        if (error) {
            return make_status(StatusCode::IoError, "snapshot directory could not be created");
        }
    }
    std::filesystem::path temporary = path;
    temporary += ".tmp";

    std::FILE* file = open_file(temporary, "wb");
    if (file == nullptr) {
        return make_status(StatusCode::IoError, "snapshot temporary file could not be created");
    }
    ByteWriter header(kSnapshotHeaderBytes);
    header.write_bytes(std::span<const std::byte>(reinterpret_cast<const std::byte*>(kSnapshotMagic),
                                                  sizeof(kSnapshotMagic)));
    header.write_u32(kSchemaVersion);
    header.write_u64(payload.size());
    header.write_u32(crc32c(payload));

    bool ok = std::fwrite(header.buffer().data(), 1, header.buffer().size(), file) ==
              header.buffer().size();
    ok = ok && (payload.empty() ||
                std::fwrite(payload.data(), 1, payload.size(), file) == payload.size());
    Status status = ok ? flush_to_stable(file) : make_status(StatusCode::IoError,
                                                             "snapshot write failed");
    if (std::fclose(file) != 0 && status.ok()) {
        status = make_status(StatusCode::IoError, "snapshot write failed");
    }
    if (!status.ok()) {
        std::filesystem::remove(temporary, error);
        return status;
    }
    status = rename_over(temporary, path);
    if (!status.ok()) {
        std::filesystem::remove(temporary, error);
    }
    return status;
}

Status SnapshotFile::write_atomic(const std::filesystem::path& path,
                                  std::span<const std::byte> payload) {
    return write_atomic(path, payload, Options{});
}

StatusOr<std::vector<std::byte>> SnapshotFile::read(const std::filesystem::path& path,
                                                     Options options) {
    std::FILE* file = open_file(path, "rb");
    if (file == nullptr) {
        if (presence_of(path) == Presence::Missing) {
            return make_status(StatusCode::NotFound, "snapshot file does not exist");
        }
        return make_status(StatusCode::IoError, "snapshot file could not be opened");
    }
    std::error_code error;
    const auto file_bytes = std::filesystem::file_size(path, error);
    if (error) {
        std::fclose(file);
        return make_status(StatusCode::IoError, "snapshot size could not be determined");
    }
    std::byte header[kSnapshotHeaderBytes];
    if (std::fread(header, 1, sizeof(header), file) != sizeof(header)) {
        const bool unreadable = std::ferror(file) != 0;
        std::fclose(file);
        return unreadable ? make_status(StatusCode::IoError, "snapshot could not be read")
                          : make_status(StatusCode::Truncated, "snapshot header is truncated");
    }
    if (std::memcmp(header, kSnapshotMagic, sizeof(kSnapshotMagic)) != 0) {
        std::fclose(file);
        return make_status(StatusCode::Corrupt, "snapshot magic does not match");
    }
    u32 schema = 0;
    u64 length = 0;
    u32 stored_crc = 0;
    std::memcpy(&schema, header + 8, sizeof(schema));
    std::memcpy(&length, header + 12, sizeof(length));
    std::memcpy(&stored_crc, header + 8 + 4 + 8, sizeof(stored_crc));
    if (schema != kSchemaVersion) {
        std::fclose(file);
        return make_status(StatusCode::VersionMismatch, "snapshot schema is not supported");
    }
    // The length is compared with the file first: only a snapshot that is as long
    // as it says can be an intact one above the configured ceiling.
    const u64 stored_bytes = file_bytes - kSnapshotHeaderBytes;
    if (length != stored_bytes) {
        std::fclose(file);
        return length > stored_bytes
                   ? make_status(StatusCode::Truncated, "snapshot payload is truncated")
                   : make_status(StatusCode::Corrupt, "snapshot is longer than its payload");
    }
    if (length > options.max_bytes) {
        std::fclose(file);
        return make_status(StatusCode::Oversized, "snapshot length exceeds the ceiling");
    }
    std::vector<std::byte> payload(static_cast<std::size_t>(length));
    if (length != 0 && std::fread(payload.data(), 1, payload.size(), file) != payload.size()) {
        const bool unreadable = std::ferror(file) != 0;
        std::fclose(file);
        return unreadable ? make_status(StatusCode::IoError, "snapshot could not be read")
                          : make_status(StatusCode::Truncated, "snapshot payload is truncated");
    }
    std::fclose(file);
    if (crc32c(payload) != stored_crc) {
        return make_status(StatusCode::IntegrityFailure, "snapshot checksum does not match");
    }
    return payload;
}

StatusOr<std::vector<std::byte>> SnapshotFile::read(const std::filesystem::path& path) {
    return read(path, Options{});
}

// --- DurableGovernor --------------------------------------------------------

namespace {

constexpr std::size_t kIncarnationBytes = 32;  // boot, epoch, started at, seed

std::filesystem::path journal_path(const DurableGovernor::Options& options) {
    std::filesystem::path path = options.directory;
    path /= "journal.efgj";
    return path;
}

std::filesystem::path snapshot_path(const DurableGovernor::Options& options) {
    std::filesystem::path path = options.directory;
    path /= "snapshot.efgs";
    return path;
}

/// Findings of one cause are counted in one entry. One entry per record would
/// fill the report before the findings that matter most are reached.
void add_finding(RecoveryReport& report, RecoveryDisposition disposition, RecordType type,
                 u64 sequence, u64 count, std::string detail) {
    for (RecoveryFinding& known : report.findings) {
        if (known.disposition == disposition && known.type == type && known.detail == detail) {
            known.count += count;
            return;
        }
    }
    if (report.findings.size() >= 64) {
        return;
    }
    RecoveryFinding finding;
    finding.disposition = disposition;
    finding.type = type;
    finding.sequence = sequence;
    finding.count = count;
    finding.detail = std::move(detail);
    report.findings.push_back(std::move(finding));
}

/// The incarnation that produced a stored artifact.
struct StoredIncarnation {
    BootId boot{};
    EpochId epoch{};
    Tick last_tick{0};
};

[[nodiscard]] bool read_incarnation(std::span<const std::byte> snapshot, StoredIncarnation& out) {
    ByteReader reader(snapshot);
    u32 schema = 0;
    u32 revision = 0;
    u64 classification_sequence = 0;
    u64 intent_sequence = 0;
    u64 boot = 0;
    u64 epoch = 0;
    if (!reader.read_u32(schema) || !reader.read_u32(revision) || !reader.read_u64(out.last_tick) ||
        !reader.read_u64(classification_sequence) || !reader.read_u64(intent_sequence) ||
        !reader.read_u64(boot) || !reader.read_u64(epoch)) {
        return false;
    }
    out.boot = BootId{boot};
    out.epoch = EpochId{epoch};
    return true;
}

[[nodiscard]] Status require_new_incarnation(const BootIdentity& boot,
                                             const StoredIncarnation& stored) {
    if (boot.boot == stored.boot) {
        return make_status(StatusCode::Conflict,
                           "restoring state requires a boot identity distinct from the stored one");
    }
    if (boot.epoch <= stored.epoch) {
        return make_status(StatusCode::EpochMismatch,
                           "restoring state requires an epoch beyond the stored one");
    }
    return {};
}

/// Names one snapshot payload inside the journal.
[[nodiscard]] std::vector<std::byte> snapshot_token(std::span<const std::byte> payload) {
    ByteWriter writer(16);
    writer.write_u64(payload.size());
    writer.write_u64(stable_hash64(payload));
    return writer.take();
}

/// Encode a record and make sure that it can be read back: a record that no
/// decoder accepts would make the whole store unreadable at the next start.
template <typename T>
[[nodiscard]] Status encode_record(const T& value, std::vector<std::byte>& out) {
    ByteWriter writer(limits::kMaxJournalRecordBytes);
    encode(writer, value);
    if (writer.overflowed()) {
        return make_status(StatusCode::Oversized, "journal record exceeded the ceiling");
    }
    ByteReader reader(writer.buffer());
    T decoded{};
    if (!decode(reader, decoded).ok() || !reader.at_end()) {
        return make_status(StatusCode::InvalidArgument,
                           "record holds a value that could not be read back");
    }
    out = writer.take();
    return {};
}

template <typename T>
[[nodiscard]] Status decode_record(std::span<const std::byte> payload, T& out) {
    ByteReader reader(payload);
    EFG_TRY(decode(reader, out));
    if (!reader.at_end()) {
        return make_status(StatusCode::Corrupt, "journal record carries trailing bytes");
    }
    return {};
}

/// A refusal that depends on the state the record met, not on its content.
[[nodiscard]] bool refused_by_state(StatusCode code) noexcept {
    return code == StatusCode::Stale || code == StatusCode::Conflict ||
           code == StatusCode::ContradictoryEvidence || code == StatusCode::CapacityExceeded ||
           code == StatusCode::NotFound;
}

}  // namespace

StatusOr<DurableGovernor> DurableGovernor::open(Options options, GovernorConfig governor_config,
                                                BootIdentity boot, Tick recovery_tick) {
    if (options.directory.empty()) {
        return make_status(StatusCode::InvalidArgument, "durable store directory is empty");
    }
    if (!boot.valid()) {
        return make_status(StatusCode::InvalidArgument, "durable store requires a boot identity");
    }
    std::error_code error;
    std::filesystem::create_directories(options.directory, error);
    if (error) {
        return make_status(StatusCode::IoError, "durable store directory could not be created");
    }

    DurableGovernor store;
    store.options_ = options;
    store.boot_ = boot;
    store.governor_ = std::make_unique<Governor>(governor_config);
    store.governor_->set_incarnation(boot);

    RecoveryReport& report = store.report_;
    report.recovery_tick = recovery_tick;
    report.current_boot = boot.boot;
    report.current_epoch = boot.epoch;

    // 1. Identify the incarnations that wrote the store. A refusal comes before
    //    anything is restored or written.
    const std::filesystem::path snapshot = snapshot_path(options);
    std::vector<std::byte> payload;
    bool snapshot_intact = false;
    const Presence presence = presence_of(snapshot);
    if (presence == Presence::Unknown) {
        return make_status(StatusCode::IoError, "snapshot could not be examined");
    }
    if (presence == Presence::Present) {
        StatusOr<std::vector<std::byte>> read = SnapshotFile::read(snapshot, options.snapshot);
        if (read.ok()) {
            payload = std::move(read.value());
            snapshot_intact = true;
        } else if (is_damage(read.code())) {
            report.snapshot_rejected = true;
            add_finding(report, RecoveryDisposition::AmbiguousOutcome, RecordType::Snapshot, 0, 1,
                        std::string{"snapshot unreadable: "} + std::string{read.status().message()});
        } else {
            return read.status();
        }
    }
    StoredIncarnation stored;
    if (snapshot_intact && read_incarnation(payload, stored)) {
        EFG_TRY(require_new_incarnation(boot, stored));
        report.previous_boot = stored.boot;
        report.previous_epoch = stored.epoch;
    }

    StatusOr<Journal> journal = Journal::open(journal_path(options), options.journal);
    if (!journal.ok()) {
        return journal.status();
    }
    store.journal_ = std::move(journal.value());

    // Records up to a marker that names this very snapshot are already in it: the
    // store stopped after the snapshot was installed and before the journal was
    // emptied. An older build wrote the marker without a name, but only after
    // the snapshot was in place.
    const std::vector<std::byte> token = snapshot_token(payload);
    u64 records = 0;
    u64 covered_records = 0;
    JournalReplayStats scanned;
    const Status scan = Journal::replay(
        store.journal_.path(),
        [&](RecordType type, std::span<const std::byte> content, u64) -> Status {
            ++records;
            if (type == RecordType::Snapshot &&
                (content.empty() ||
                 (content.size() == token.size() &&
                  std::memcmp(content.data(), token.data(), token.size()) == 0))) {
                covered_records = records;
            }
            if (type != RecordType::Begin || content.empty()) {
                return {};
            }
            ByteReader reader(content);
            StoredIncarnation earlier;
            u64 earlier_boot = 0;
            u64 earlier_epoch = 0;
            if (content.size() != kIncarnationBytes || !reader.read_u64(earlier_boot) ||
                !reader.read_u64(earlier_epoch)) {
                return make_status(StatusCode::Corrupt, "store incarnation marker is malformed");
            }
            earlier.boot = BootId{earlier_boot};
            earlier.epoch = EpochId{earlier_epoch};
            EFG_TRY(require_new_incarnation(boot, earlier));
            if (report.previous_epoch <= earlier.epoch) {
                report.previous_boot = earlier.boot;
                report.previous_epoch = earlier.epoch;
            }
            return {};
        },
        scanned);
    if (!scan.ok() && scan.code() != StatusCode::IntegrityFailure && !scanned.oversize_record) {
        return scan;
    }

    // 2. Snapshot first: it carries the committed authoritative state.
    if (snapshot_intact) {
        ByteReader reader(payload);
        // A recovery tick behind the stored state cannot turn that state back.
        Status restored =
            store.governor_->deserialize(reader, max_of(recovery_tick, stored.last_tick));
        if (restored.ok() && !reader.at_end()) {
            restored = make_status(StatusCode::Corrupt, "snapshot carries trailing bytes");
        }
        if (restored.ok()) {
            report.snapshot_loaded = true;
            report.restored_tick = stored.last_tick;
            add_finding(report, RecoveryDisposition::CommittedState, RecordType::Snapshot, 0, 1,
                        "snapshot restored; all authority demoted to revalidation");
        } else if (is_damage(restored.code())) {
            // Whatever was restored before the damage was met is dropped again.
            store.governor_ = std::make_unique<Governor>(governor_config);
            store.governor_->set_incarnation(boot);
            report.snapshot_rejected = true;
            add_finding(report, RecoveryDisposition::AmbiguousOutcome, RecordType::Snapshot, 0, 1,
                        std::string{"snapshot rejected: "} + std::string{restored.message()});
        } else {
            // An intact snapshot that this build or this configuration cannot
            // take is a refusal, and it is final: giving it up would let the
            // next compaction overwrite it.
            return restored;
        }
    }
    if (!report.snapshot_loaded) {
        covered_records = 0;
    }

    // Flows that were elephants before the restart, each counted once however
    // often recovery meets it.
    std::set<std::pair<FlowId, Generation>> elephants;
    for (const auto& key : store.governor_->flow_keys()) {
        const ClassificationHistory* history = store.governor_->history(key.first, key.second);
        if (history != nullptr && history->latest() != nullptr &&
            history->latest()->from == ElephantState::Elephant) {
            elephants.insert(key);
        }
    }
    report.intents_fenced = store.governor_->counters().intents_fenced;

    // 3. Journal replay: the authoritative input stream since the snapshot.
    EFG_TRY(store.replay_into_governor(recovery_tick, covered_records));

    // 4. Everything that did not survive the restart is reported, not resurrected.
    //    Replaying evidence decides it again, so what the replay qualified is
    //    withdrawn like the state that came out of the snapshot.
    if (report.records_replayed != 0) {
        for (const auto& key : store.governor_->flow_keys()) {
            const ClassificationHistory* history = store.governor_->history(key.first, key.second);
            if (history != nullptr && history->latest() != nullptr &&
                history->latest()->to == ElephantState::Elephant) {
                elephants.insert(key);
            }
        }
        report.intents_fenced += store.governor_->intents().live_count();
        EFG_TRY(store.governor_->revalidate_after_replay(
            max_of(recovery_tick, store.governor_->last_tick())));
    }
    report.flows_restored = store.governor_->flow_count();
    report.flows_requiring_revalidation = elephants.size();
    if (report.flows_requiring_revalidation > 0) {
        add_finding(report, RecoveryDisposition::EvidenceRequiresRevalidation, RecordType::FlowClassified,
                    0, report.flows_requiring_revalidation,
                    "restored classifications were elephants before the restart");
    }
    if (report.intents_fenced > 0) {
        add_finding(report, RecoveryDisposition::StaleLiveAuthority, RecordType::IntentFenced, 0,
                    report.intents_fenced, "live governance intent was fenced by the new boot");
    }

    EFG_TRY(store.mark_incarnation());
    store.records_since_snapshot_ = report.records_replayed;
    store.open_ = true;
    return store;
}

Status DurableGovernor::ready() const {
    if (!open_ || governor_ == nullptr || !journal_.is_open()) {
        return make_status(StatusCode::Closed, "durable store is not open");
    }
    return {};
}

/// The marker makes this incarnation the stored one, also while no snapshot
/// exists. Markers of the store itself are written beyond the journal ceiling:
/// a full journal must stay closable, openable and compactable.
Status DurableGovernor::mark_incarnation() {
    ByteWriter writer(kIncarnationBytes);
    writer.write_u64(boot_.boot.value());
    writer.write_u64(boot_.epoch.value());
    writer.write_u64(boot_.started_at);
    writer.write_u64(boot_.monotonic_seed);
    return journal_.append_record(RecordType::Begin, writer.buffer(), true, false);
}

Status DurableGovernor::replay_into_governor(Tick recovery_tick, u64 covered_records) {
    const auto refused = [this](RecordType type, u64 sequence, const char* what,
                                const Status& status) {
        report_.records_rejected += 1;
        add_finding(report_, RecoveryDisposition::AmbiguousOutcome, type, sequence, 1,
                    std::string{what} + " not applied: " + std::string{status.message()});
    };
    const auto reached = [this](Tick tick) {
        report_.restored_tick = max_of(report_.restored_tick, tick);
    };

    u64 position = 0;
    u64 previous_sequence = 0;
    const auto apply = [&](RecordType type, std::span<const std::byte> payload,
                           u64 sequence) -> Status {
        ++position;
        const u64 missing = sequence - previous_sequence - 1;
        previous_sequence = sequence;
        if (position <= covered_records) {
            return {};
        }
        if (missing != 0) {
            add_finding(report_, RecoveryDisposition::AmbiguousOutcome, RecordType::Begin,
                        sequence, missing, "journal sequence skips records");
        }
        report_.records_replayed += 1;
        report_.bytes_replayed += kRecordHeaderBytes + payload.size() + 4u;
        switch (type) {
            case RecordType::Begin:
                add_finding(report_, RecoveryDisposition::DurableConfiguration, type, sequence, 1,
                            "store incarnation marker");
                return {};
            case RecordType::PolicyAccepted: {
                PolicyDocument policy;
                EFG_TRY(decode_record(payload, policy));
                // Older builds recorded a policy whose digest had not been
                // brought up to date; the record itself is checksummed.
                EFG_TRY(policy.finalize());
                const Status applied = governor_->submit_policy(policy);
                if (applied.ok()) {
                    add_finding(report_, RecoveryDisposition::DurableConfiguration, type,
                                sequence, 1, "policy generation replayed");
                } else if (refused_by_state(applied.code())) {
                    refused(type, sequence, "policy", applied);
                } else {
                    return applied;
                }
                return {};
            }
            case RecordType::CapacityAccepted: {
                ResourceCapacity capacity;
                EFG_TRY(decode_record(payload, capacity));
                const Status applied = governor_->submit_capacity(capacity);
                if (applied.ok()) {
                    add_finding(report_, RecoveryDisposition::DurableConfiguration, type,
                                sequence, 1, "capacity snapshot replayed");
                } else if (refused_by_state(applied.code())) {
                    refused(type, sequence, "capacity", applied);
                } else {
                    return applied;
                }
                return {};
            }
            case RecordType::PathAccepted: {
                PathDescriptor path_descriptor;
                EFG_TRY(decode_record(payload, path_descriptor));
                const Status applied = governor_->submit_path(path_descriptor);
                if (applied.ok()) {
                    add_finding(report_, RecoveryDisposition::DurableConfiguration, type,
                                sequence, 1, "path generation replayed");
                } else if (refused_by_state(applied.code())) {
                    refused(type, sequence, "path", applied);
                } else {
                    return applied;
                }
                return {};
            }
            case RecordType::FlowClassified: {
                FlowSample sample;
                EFG_TRY(decode_record(payload, sample));
                const StatusOr<FlowDecision> applied = governor_->submit_evidence(sample);
                if (!applied.ok() && applied.code() != StatusCode::Stale &&
                    applied.code() != StatusCode::NotFound) {
                    // Evidence is journalled before it is decided, so what the
                    // governor refused then is refused here again.
                    refused(type, sequence, "evidence", applied.status());
                    return {};
                }
                reached(max_of(sample.span.end, sample.validity.issued_at));
                return {};
            }
            case RecordType::FlowTransition: {
                ByteReader reader(payload);
                u64 raw_flow = 0;
                u64 raw_generation = 0;
                u64 at = 0;
                if (!reader.read_u64(raw_flow) || !reader.read_u64(raw_generation) ||
                    !reader.read_u64(at)) {
                    return make_status(StatusCode::Truncated, "completion record is truncated");
                }
                if (!reader.at_end()) {
                    return make_status(StatusCode::Corrupt,
                                       "completion record carries trailing bytes");
                }
                const FlowId flow{raw_flow};
                const Generation generation{raw_generation};
                const Status applied = governor_->complete_flow(flow, generation, at);
                const FlowLedger* ledger = governor_->ledger(flow, generation);
                if (applied.ok() || (ledger != nullptr && ledger->completed())) {
                    reached(at);
                    add_finding(report_, RecoveryDisposition::CommittedState, type, sequence, 1,
                                "flow completion replayed");
                } else if (refused_by_state(applied.code())) {
                    refused(type, sequence, "flow completion", applied);
                } else {
                    return applied;
                }
                return {};
            }
            case RecordType::TickCommitted: {
                ByteReader reader(payload);
                u64 tick = 0;
                if (!reader.read_u64(tick)) {
                    return make_status(StatusCode::Truncated, "tick record is truncated");
                }
                if (!reader.at_end()) {
                    return make_status(StatusCode::Corrupt, "tick record carries trailing bytes");
                }
                reached(tick);
                const bool swept = tick <= recovery_tick && governor_->tick(tick).ok();
                add_finding(report_, RecoveryDisposition::CommittedState, type, sequence, 1,
                            swept ? "committed sweep replayed"
                                  : "committed sweep not repeated at the recovery tick");
                return {};
            }
            case RecordType::Snapshot:
                add_finding(report_, RecoveryDisposition::DurableConfiguration, type, sequence, 1,
                            "compaction marker");
                return {};
            case RecordType::Shutdown:
                add_finding(report_, RecoveryDisposition::DurableConfiguration, type, sequence, 1,
                            "clean shutdown marker");
                return {};
            case RecordType::IntentRecorded:
            case RecordType::IntentTransition:
            case RecordType::IntentFenced:
            case RecordType::Count:
            default:
                add_finding(report_, RecoveryDisposition::DurableConfiguration, type, sequence, 1,
                            "record retained but not replayed");
                return {};
        }
    };

    // The refusal of an intact record is kept apart from damage in the file.
    Status refusal;
    JournalReplayStats stats;
    const Status status = Journal::replay(
        journal_.path(),
        [&](RecordType type, std::span<const std::byte> payload, u64 sequence) {
            refusal = apply(type, payload, sequence);
            return refusal;
        },
        stats);
    // A record that fails to verify ends the replay; the records before it stand.
    const bool damaged = refusal.ok() && (status.code() == StatusCode::IntegrityFailure ||
                                          stats.oversize_record);
    if (!status.ok() && !damaged) {
        return status;
    }
    report_.journal_truncated_tail = stats.truncated_tail;
    report_.journal_corrupt = damaged;
    if (stats.truncated_tail) {
        add_finding(report_, RecoveryDisposition::UnfinishedAttempt, RecordType::Begin,
                    stats.sequence_last, 1, "journal tail was torn; the partial record was not applied");
    }
    if (damaged) {
        add_finding(report_, RecoveryDisposition::AmbiguousOutcome, RecordType::Begin,
                    stats.sequence_last, 1, "journal record failed integrity checking mid stream");
    }
    return {};
}

StatusOr<std::vector<std::byte>> DurableGovernor::encode_snapshot() const {
    ByteWriter writer(options_.snapshot.max_bytes);
    const Status serialized = governor_->serialize(writer);
    if (!serialized.ok()) {
        return serialized;
    }
    if (writer.overflowed()) {
        return make_status(StatusCode::Oversized, "snapshot serialization exceeded the ceiling");
    }
    return writer.take();
}

/// Journal first, then change the governor: a record that could not be made
/// durable changes nothing. A record the governor refuses is taken back.
Status DurableGovernor::commit_record(RecordType type, std::span<const std::byte> payload,
                                      const std::function<Status()>& apply) {
    const u64 size = journal_.size_bytes_;
    const u64 sequence = journal_.sequence_;
    EFG_TRY(journal_.append(type, payload));
    const Status applied = apply();
    if (!applied.ok()) {
        (void)journal_.rewind(size, sequence);
        return applied;
    }
    ++records_since_snapshot_;
    return {};
}

/// The record is durable in the journal, so a compaction that fails here costs
/// nothing: it is due again after the next record.
void DurableGovernor::compact_if_due() {
    if (options_.snapshot_on_commit || (options_.snapshot_every_records != 0 &&
                                        records_since_snapshot_ >= options_.snapshot_every_records)) {
        (void)compact_snapshot();
    }
}

Status DurableGovernor::record_policy(const PolicyDocument& policy) {
    EFG_TRY(ready());
    PolicyDocument sealed = policy;
    EFG_TRY(sealed.finalize());
    if (!policy.validate().ok() || sealed.digest != policy.digest ||
        !effective_exit_rule(policy).ok()) {
        return governor_->submit_policy(policy);  // refused by its content, nothing to record
    }
    std::vector<std::byte> payload;
    EFG_TRY(encode_record(policy, payload));
    EFG_TRY(commit_record(RecordType::PolicyAccepted, payload,
                          [&] { return governor_->submit_policy(policy); }));
    compact_if_due();
    return {};
}

Status DurableGovernor::record_capacity(const ResourceCapacity& capacity) {
    EFG_TRY(ready());
    if (!capacity.validate().ok()) {
        return governor_->submit_capacity(capacity);
    }
    std::vector<std::byte> payload;
    EFG_TRY(encode_record(capacity, payload));
    EFG_TRY(commit_record(RecordType::CapacityAccepted, payload,
                          [&] { return governor_->submit_capacity(capacity); }));
    compact_if_due();
    return {};
}

Status DurableGovernor::record_path(const PathDescriptor& path) {
    EFG_TRY(ready());
    if (!path.validate().ok()) {
        return governor_->submit_path(path);
    }
    std::vector<std::byte> payload;
    EFG_TRY(encode_record(path, payload));
    EFG_TRY(commit_record(RecordType::PathAccepted, payload,
                          [&] { return governor_->submit_path(path); }));
    compact_if_due();
    return {};
}

StatusOr<FlowDecision> DurableGovernor::record_evidence(const FlowSample& sample) {
    EFG_TRY(ready());
    if (governor_->policy() == nullptr || !sample.validate().ok()) {
        return governor_->submit_evidence(sample);  // refused before it can touch any state
    }
    std::vector<std::byte> payload;
    EFG_TRY(encode_record(sample, payload));
    // The evidence is made durable before it can influence any decision, so a
    // crash can never lose an input that already produced authority. It stays in
    // the journal even when it is refused: the refusal may have moved the ledger.
    EFG_TRY(journal_.append(RecordType::FlowClassified, payload));
    ++records_since_snapshot_;
    StatusOr<FlowDecision> decision = governor_->submit_evidence(sample);
    compact_if_due();
    return decision;
}

StatusOr<DecisionBatch> DurableGovernor::record_tick(Tick now) {
    EFG_TRY(ready());
    ByteWriter writer(8);
    writer.write_u64(now);
    DecisionBatch batch;
    EFG_TRY(commit_record(RecordType::TickCommitted, writer.buffer(), [&]() -> Status {
        StatusOr<DecisionBatch> swept = governor_->tick(now);
        if (!swept.ok()) {
            return swept.status();
        }
        batch = std::move(swept.value());
        return {};
    }));
    compact_if_due();
    return batch;
}

Status DurableGovernor::record_completion(FlowId flow, Generation generation, Tick at) {
    EFG_TRY(ready());
    if (governor_->ledger(flow, generation) == nullptr) {
        return governor_->complete_flow(flow, generation, at);
    }
    ByteWriter writer(24);
    writer.write_u64(flow.value());
    writer.write_u64(generation.value());
    writer.write_u64(at);
    Status completed;
    EFG_TRY(commit_record(RecordType::FlowTransition, writer.buffer(), [&]() -> Status {
        completed = governor_->complete_flow(flow, generation, at);
        const FlowLedger* ledger = governor_->ledger(flow, generation);
        // A completion the ledger took stays recorded, whatever followed it.
        return ledger != nullptr && ledger->completed() && ledger->completed_at() == at ? Status{}
                                                                                       : completed;
    }));
    compact_if_due();
    return completed;
}

Status DurableGovernor::compact_snapshot() {
    EFG_TRY(ready());
    StatusOr<std::vector<std::byte>> payload = encode_snapshot();
    if (!payload.ok()) {
        return payload.status();
    }
    // The marker names the snapshot before it is installed. Interrupted before
    // the installation, no snapshot answers to the marker and every record is
    // replayed; interrupted after it, the records before the marker are known to
    // be in the snapshot and are not applied a second time.
    EFG_TRY(journal_.append_record(RecordType::Snapshot, snapshot_token(payload.value()), true, false));
    EFG_TRY(SnapshotFile::write_atomic(snapshot_path(options_), payload.value(), options_.snapshot));
    EFG_TRY(journal_.reset());
    records_since_snapshot_ = 0;
    return mark_incarnation();
}

Status DurableGovernor::close() {
    if (!open_) {
        return {};
    }
    open_ = false;
    const Status marked = journal_.append_record(RecordType::Shutdown, {}, true, false);
    const Status closed = journal_.close();
    return marked.ok() ? closed : marked;
}

}  // namespace efg
