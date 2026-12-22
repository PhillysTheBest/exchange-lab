// venue/journal.hpp — the input journal: every request, numbered, on disk.
//
// A matching engine that gives the same output for the same input (the engine's
// determinism contract) can be rebuilt after a crash from nothing but its input.
// This file is that input, written down. Each record is one OrderRequest with the
// inbound sequence number the venue gave it, written field by field in
// little-endian order (never the struct's raw bytes, so padding cannot leak in),
// followed by a checksum of the record.
//
// A crash can leave a half-written record at the end of the file. The reader
// stops at the first record that is short or whose checksum does not match and
// reports how many bytes were good, so a torn tail is dropped, never replayed.
//
// What this does not do: it flushes through the C library and does not call
// fsync, so it survives the process dying, not the machine losing power. A real
// venue also replicates the journal to another machine before acknowledging.
//
// Not engine code: this allocates, does file I/O and is never on a timed path.
#pragma once

#include "px/messages.hpp"
#include "venue/command.hpp"

#include <algorithm>
#include <cstdint>
#include <cerrno>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

#if defined(__unix__) || defined(__APPLE__)
#include <sys/file.h>
#include <unistd.h>
#elif defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef NOGDI
#define NOGDI // wingdi.h defines ERROR, which other headers use as a name
#endif
#ifndef NOUSER
#define NOUSER
#endif
#include <io.h>
#include <windows.h>
// windows.h defines `near` and `far` as empty macros; the rest of the project uses them as names.
#undef near
#undef far
#endif

namespace px::venue {

inline constexpr char kJournalMagic[8] = {'P', 'X', 'J', 'R', 'N', 'L', '0', '1'};
inline constexpr std::size_t kJournalRecordBytes = 46;

struct JournalRecord {
    std::uint64_t in_seq = 0;
    OrderRequest req;
};

namespace detail {

inline void put(std::uint8_t*& p, std::uint64_t v, int bytes) noexcept {
    for (int i = 0; i < bytes; ++i) *p++ = static_cast<std::uint8_t>(v >> (8 * i));
}
inline std::uint64_t get(const std::uint8_t*& p, int bytes) noexcept {
    std::uint64_t v = 0;
    for (int i = 0; i < bytes; ++i) v |= static_cast<std::uint64_t>(*p++) << (8 * i);
    return v;
}
inline std::uint64_t fnv(const std::uint8_t* p, std::size_t n) noexcept {
    std::uint64_t h = 1469598103934665603ull;
    for (std::size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}

inline void encode_request(std::uint8_t*& p, const OrderRequest& r) noexcept {
    put(p, r.order_id, 8);
    put(p, static_cast<std::uint64_t>(r.price), 8);
    put(p, r.qty, 4);
    put(p, r.owner, 4);
    put(p, r.instr, 2);
    put(p, static_cast<std::uint64_t>(r.type), 1);
    put(p, static_cast<std::uint64_t>(r.ord), 1);
    put(p, static_cast<std::uint64_t>(r.tif), 1);
    put(p, static_cast<std::uint64_t>(r.side), 1);
}
inline OrderRequest decode_request(const std::uint8_t*& p) noexcept {
    OrderRequest r;
    r.order_id = get(p, 8);
    r.price = static_cast<Price>(get(p, 8));
    r.qty = static_cast<Qty>(get(p, 4));
    r.owner = static_cast<OwnerId>(get(p, 4));
    r.instr = static_cast<InstrumentId>(get(p, 2));
    r.type = static_cast<ReqType>(get(p, 1));
    r.ord = static_cast<OrdType>(get(p, 1));
    r.tif = static_cast<Tif>(get(p, 1));
    r.side = static_cast<Side>(get(p, 1));
    return r;
}

} // namespace detail

inline void encode_record(std::uint8_t out[kJournalRecordBytes], const JournalRecord& rec) noexcept {
    std::uint8_t* p = out;
    detail::put(p, rec.in_seq, 8);
    detail::encode_request(p, rec.req);
    detail::put(p, detail::fnv(out, kJournalRecordBytes - 8), 8);
}

// False if the checksum does not match.
[[nodiscard]] inline bool decode_record(const std::uint8_t in[kJournalRecordBytes], JournalRecord& rec) noexcept {
    const std::uint8_t* p = in;
    rec.in_seq = detail::get(p, 8);
    rec.req = detail::decode_request(p);
    return detail::get(p, 8) == detail::fnv(in, kJournalRecordBytes - 8);
}

class JournalWriter {
public:
    // Opens for append. A new file gets the header; an existing one is cut back
    // to `good_bytes` first when the caller has read it and found a torn tail.
    explicit JournalWriter(const std::string& path) : path_(path) {
        f_ = std::fopen(path.c_str(), "ab");
        if (f_ != nullptr && std::ftell(f_) == 0) std::fwrite(kJournalMagic, 1, sizeof(kJournalMagic), f_);
    }
    JournalWriter(const JournalWriter&) = delete;
    JournalWriter& operator=(const JournalWriter&) = delete;
    ~JournalWriter() {
        if (f_ != nullptr) std::fclose(f_);
    }
    [[nodiscard]] bool ok() const noexcept { return f_ != nullptr; }

    // Written and flushed before the caller hands the request to the engine.
    bool append(std::uint64_t in_seq, const OrderRequest& req) noexcept {
        std::uint8_t buf[kJournalRecordBytes];
        encode_record(buf, JournalRecord{in_seq, req});
        return f_ != nullptr && std::fwrite(buf, 1, sizeof(buf), f_) == sizeof(buf) && std::fflush(f_) == 0;
    }

private:
    std::string path_;
    std::FILE* f_ = nullptr;
};

// Reads forward and remembers where it stopped, so a standby can call
// read_more() again and again and receive only what was appended since.
class JournalReader {
public:
    explicit JournalReader(std::string path) : path_(std::move(path)) {}

    // Appends every complete, intact record after the last one returned.
    // Returns false if the file is missing or its header is wrong.
    bool read_more(std::vector<JournalRecord>& out) {
        std::FILE* f = std::fopen(path_.c_str(), "rb");
        if (f == nullptr) return false;
        bool good = true;
        if (offset_ == 0) {
            char magic[sizeof(kJournalMagic)];
            good = std::fread(magic, 1, sizeof(magic), f) == sizeof(magic) &&
                   std::equal(magic, magic + sizeof(magic), kJournalMagic);
            if (good) offset_ = sizeof(magic);
        }
        if (good && std::fseek(f, static_cast<long>(offset_), SEEK_SET) == 0) {
            std::uint8_t buf[kJournalRecordBytes];
            JournalRecord rec;
            while (std::fread(buf, 1, sizeof(buf), f) == sizeof(buf) && decode_record(buf, rec)) {
                out.push_back(rec);
                offset_ += sizeof(buf);
            }
        }
        std::fclose(f);
        return good;
    }
    // Bytes of the file that held intact records: anything after is a torn tail.
    [[nodiscard]] std::size_t good_bytes() const noexcept { return offset_; }

private:
    std::string path_;
    std::size_t offset_ = 0;
};

// ---------------------------------------------------------------------------
// Journal v2 ('PXJRNL02'): one record per committed venue Command.
//
// File:   header (24 bytes) then fixed 59-byte records, all little-endian, field by field.
//   header = magic(8) | config_id u64 | fnv64 of the first 16 bytes
//   record = in_seq u64 | kind u8 | session u32 | client_seq u64 | request(30) | fnv64 of the first 51 bytes
// A record stores the Command *before* the risk gate (the journal never evaluates risk or
// matching). in_seq is gapless from 1 and equals the record's position, so any removed,
// duplicated or reordered record is detected. config_id binds the file to the venue
// configuration (risk limits, session count) it was written under.
//
// Opening for writing (open_exclusive) validates the whole file. Only one case is repaired: a
// final record that is shorter than 59 bytes whose visible bytes are consistent with the
// record that should come next (in_seq, kind). That tail is cut off before any append. Every
// other damage (bad checksum on any complete record including the last, sequence gap, wrong
// magic/version, wrong config_id, unreadable file, file held by another writer) leaves the
// file byte-for-byte untouched and the journal read-only with a status saying why.
//
// Durability scope: each append is one fwrite plus fflush, i.e. it reaches the OS. It
// survives the process dying, not power loss (no fsync). A reader sees a record only once all
// 59 bytes are there.
//
// Append outcomes: Committed (record fully written and flushed); NotWritten (known to have
// written nothing, retry is safe); Indeterminate (a write or flush failed after bytes may have
// reached the file). After Indeterminate this handle is blocked() and refuses every append
// (reported as NotWritten with blocked()==true; callers must check blocked() and halt). Only a
// fresh open_exclusive resolves it: the record is then either wholly present (replayed once),
// a torn tail (repaired away) or absent.
enum class AppendResult : std::uint8_t { Committed, NotWritten, Indeterminate };
enum class OpenStatus : std::uint8_t {
    Ok,             // existing journal read cleanly
    Created,        // new journal (or empty file) initialised
    RepairedTail,   // an incomplete final record (or torn header) was cut off
    Corrupt,        // bad checksum, impossible field, or damaged framing
    BadFormat,      // wrong magic or version (including a v1 file)
    ConfigMismatch, // written under a different configuration
    SequenceGap,    // in_seq not 1,2,3...
    IoError,        // cannot open, read, truncate or position the file
    NotOwner,       // another writer holds the file
};

[[nodiscard]] inline const char* open_status_name(OpenStatus s) noexcept {
    static constexpr const char* n[] = {"Ok", "Created", "RepairedTail", "Corrupt", "BadFormat",
                                        "ConfigMismatch", "SequenceGap", "IoError", "NotOwner"};
    return n[static_cast<std::size_t>(s)];
}
[[nodiscard]] inline bool open_status_usable(OpenStatus s) noexcept {
    return s == OpenStatus::Ok || s == OpenStatus::Created || s == OpenStatus::RepairedTail;
}

inline constexpr char kJournalMagicV2[8] = {'P', 'X', 'J', 'R', 'N', 'L', '0', '2'};
inline constexpr std::size_t kJournalHeaderBytesV2 = 24;
inline constexpr std::size_t kJournalRecordBytesV2 = 59;
inline constexpr std::size_t kRequestBytes = 30;

struct JournalEntry {
    std::uint64_t in_seq = 0;
    Command cmd;
};

namespace detail {

inline void encode_header_v2(std::uint8_t out[kJournalHeaderBytesV2], std::uint64_t config_id) noexcept {
    std::uint8_t* p = out;
    for (char c : kJournalMagicV2) put(p, static_cast<std::uint8_t>(c), 1);
    put(p, config_id, 8);
    put(p, fnv(out, 16), 8);
}

inline void encode_entry_v2(std::uint8_t out[kJournalRecordBytesV2], const JournalEntry& e) noexcept {
    std::uint8_t* p = out;
    put(p, e.in_seq, 8);
    put(p, static_cast<std::uint64_t>(e.cmd.kind), 1);
    put(p, e.cmd.session, 4);
    put(p, e.cmd.client_seq, 8);
    encode_request(p, e.cmd.req);
    put(p, fnv(out, kJournalRecordBytesV2 - 8), 8);
}

// False if the checksum fails or a field is outside its domain (the record is then Corrupt).
[[nodiscard]] inline bool decode_entry_v2(const std::uint8_t in[kJournalRecordBytesV2], JournalEntry& e) noexcept {
    const std::uint8_t* p = in;
    e.in_seq = get(p, 8);
    const std::uint64_t kind = get(p, 1);
    e.cmd.session = static_cast<std::uint32_t>(get(p, 4));
    e.cmd.client_seq = get(p, 8);
    e.cmd.req = decode_request(p);
    if (get(p, 8) != fnv(in, kJournalRecordBytesV2 - 8)) return false;
    if (kind > static_cast<std::uint64_t>(CmdKind::PullOrders)) return false;
    e.cmd.kind = static_cast<CmdKind>(kind);
    return true;
}

struct ScanResult {
    OpenStatus status = OpenStatus::Ok;
    std::uint64_t good_bytes = 0;     // length of the valid prefix (header + whole good records)
    std::uint64_t fail_offset = 0;    // where the first problem starts (== good_bytes if none)
    std::uint64_t last_in_seq = 0;
    bool torn_tail = false;           // an incomplete final record follows good_bytes
    bool torn_header = false;         // the file is a strict prefix of a header (no records possible)
};

// Scans bytes [0,n) of a v2 file. Appends good entries after `skip` records have already been
// consumed by a follower (skip_seq = last in_seq already returned, offset = bytes already valid).
// For a follower, header checks are done only when offset==0.
inline ScanResult scan_v2(const std::uint8_t* d, std::size_t n, const std::uint64_t* config_id,
                          std::uint64_t offset, std::uint64_t last_seq, std::vector<JournalEntry>& out) {
    ScanResult r;
    r.good_bytes = r.fail_offset = offset;
    r.last_in_seq = last_seq;
    auto fail = [&](OpenStatus s, std::uint64_t at) {
        r.status = s;
        r.fail_offset = at;
        return r;
    };
    if (offset == 0) {
        if (n == 0) return r; // empty
        if (n < kJournalHeaderBytesV2) {
            const std::size_t m = n < sizeof(kJournalMagicV2) ? n : sizeof(kJournalMagicV2);
            if (std::equal(d, d + m, reinterpret_cast<const std::uint8_t*>(kJournalMagicV2))) {
                r.torn_header = true;
                r.good_bytes = 0;
                r.fail_offset = 0;
                return r;
            }
            return fail(OpenStatus::BadFormat, 0);
        }
        if (!std::equal(d, d + 8, reinterpret_cast<const std::uint8_t*>(kJournalMagicV2)))
            return fail(OpenStatus::BadFormat, 0);
        const std::uint8_t* p = d + 8;
        const std::uint64_t cid = get(p, 8);
        if (get(p, 8) != fnv(d, 16)) return fail(OpenStatus::Corrupt, 0);
        if (config_id != nullptr && *config_id != cid) return fail(OpenStatus::ConfigMismatch, 8);
        r.good_bytes = r.fail_offset = offset = kJournalHeaderBytesV2;
    }
    while (n - offset >= kJournalRecordBytesV2) {
        JournalEntry e;
        if (!decode_entry_v2(d + offset, e)) return fail(OpenStatus::Corrupt, offset);
        if (e.in_seq != r.last_in_seq + 1) return fail(OpenStatus::SequenceGap, offset);
        out.push_back(e);
        r.last_in_seq = e.in_seq;
        offset += kJournalRecordBytesV2;
        r.good_bytes = r.fail_offset = offset;
    }
    const std::size_t rem = n - offset;
    if (rem > 0) {
        // A short suffix is a torn append only if what is visible matches the record due next.
        const std::uint8_t* p = d + offset;
        if (rem >= 8 && get(p, 8) != r.last_in_seq + 1) return fail(OpenStatus::Corrupt, offset);
        if (rem >= 9 && *p > static_cast<std::uint8_t>(CmdKind::PullOrders)) return fail(OpenStatus::Corrupt, offset);
        r.torn_tail = true;
        r.fail_offset = offset;
    }
    return r;
}

inline bool read_whole(std::FILE* f, std::vector<std::uint8_t>& buf) {
    if (std::fseek(f, 0, SEEK_END) != 0) return false;
    const long sz = std::ftell(f);
    if (sz < 0 || std::fseek(f, 0, SEEK_SET) != 0) return false;
    buf.resize(static_cast<std::size_t>(sz));
    return buf.empty() || std::fread(buf.data(), 1, buf.size(), f) == buf.size();
}

} // namespace detail

class JournalV2 {
public:
    // Deterministic fault injection. Counts append() calls on this handle from 0.
    // fail_write_at: write nothing, report NotWritten. short_write_at: write the first 10 bytes
    // of the record, then fail (Indeterminate). flush_fail_at: write the whole record, then report
    // the flush failed (Indeterminate). The real codec and file are used in every case.
    struct FaultPlan {
        int fail_write_at = -1;
        int short_write_at = -1;
        int flush_fail_at = -1;
    };

    JournalV2() = default;
    JournalV2(const JournalV2&) = delete;
    JournalV2& operator=(const JournalV2&) = delete;
    JournalV2(JournalV2&& o) noexcept { move_from(o); }
    JournalV2& operator=(JournalV2&& o) noexcept {
        if (this != &o) {
            close();
            move_from(o);
        }
        return *this;
    }
    ~JournalV2() { close(); }

    // Exclusive writer open. history_out receives every good entry, in order.
    [[nodiscard]] static JournalV2 open_exclusive(const std::string& path, std::uint64_t config_id,
                                                  std::vector<JournalEntry>& history_out) {
        JournalV2 j;
        history_out.clear();
        std::FILE* f = std::fopen(path.c_str(), "r+b");
        if (f == nullptr) {
            // Create it with a mode that never truncates. The lock is not held yet, so another
            // writer may have created the file, locked it and committed records since the line above.
            if (std::FILE* created = std::fopen(path.c_str(), "ab")) std::fclose(created);
            f = std::fopen(path.c_str(), "r+b");
        }
        if (f == nullptr) return j.fail(OpenStatus::IoError, 0, 0);
        j.f_ = f;
#if defined(__unix__) || defined(__APPLE__)
        if (::flock(::fileno(f), LOCK_EX | LOCK_NB) != 0) {
            const bool held = errno == EWOULDBLOCK;
            j.close();
            return j.fail(held ? OpenStatus::NotOwner : OpenStatus::IoError, 0, 0);
        }
#elif defined(_WIN32)
        // The single-writer lock on Windows: LockFileEx on one byte far beyond the end of the
        // file. Windows locks are mandatory for the locked range, so locking real data would
        // stop a standby from reading it; a byte at 2^62 is never data, and the lock is
        // released by the OS when the process dies, as flock is on POSIX.
        {
            const HANDLE h = reinterpret_cast<HANDLE>(::_get_osfhandle(::_fileno(f)));
            OVERLAPPED ov{};
            ov.Offset = 0;
            ov.OffsetHigh = 0x40000000u;
            if (h == INVALID_HANDLE_VALUE ||
                !::LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &ov)) {
                const bool held = h != INVALID_HANDLE_VALUE && ::GetLastError() == ERROR_LOCK_VIOLATION;
                j.close();
                return j.fail(held ? OpenStatus::NotOwner : OpenStatus::IoError, 0, 0);
            }
        }
#endif
        std::vector<std::uint8_t> buf;
        if (!detail::read_whole(f, buf)) return j.fail(OpenStatus::IoError, 0, 0, true);
        const detail::ScanResult s = detail::scan_v2(buf.data(), buf.size(), &config_id, 0, 0, history_out);
        j.good_bytes_ = s.good_bytes;
        j.fail_offset_ = s.fail_offset;
        j.last_in_seq_ = s.last_in_seq;
        if (s.status != OpenStatus::Ok) {
            history_out.clear();
            return j.fail(s.status, s.good_bytes, s.fail_offset, true);
        }
        const bool empty_or_header_torn = buf.empty() || s.torn_header;
        if (empty_or_header_torn) {
            // No record can exist yet: (re)write the header.
            if (!j.truncate_to(0)) return j.fail(OpenStatus::IoError, 0, 0, true);
            std::uint8_t h[kJournalHeaderBytesV2];
            detail::encode_header_v2(h, config_id);
            if (std::fwrite(h, 1, sizeof(h), f) != sizeof(h) || std::fflush(f) != 0)
                return j.fail(OpenStatus::IoError, 0, 0, true);
            j.good_bytes_ = j.fail_offset_ = kJournalHeaderBytesV2;
            j.status_ = buf.empty() ? OpenStatus::Created : OpenStatus::RepairedTail;
        } else if (s.torn_tail) {
            if (!j.truncate_to(s.good_bytes)) return j.fail(OpenStatus::IoError, s.good_bytes, s.fail_offset, true);
            j.status_ = OpenStatus::RepairedTail;
        } else {
            j.status_ = OpenStatus::Ok;
        }
        if (std::fseek(f, 0, SEEK_END) != 0 || static_cast<std::uint64_t>(std::ftell(f)) != j.good_bytes_)
            return j.fail(OpenStatus::IoError, j.good_bytes_, j.good_bytes_, true);
        j.writable_ = true;
        return j;
    }

    [[nodiscard]] OpenStatus status() const noexcept { return status_; }
    [[nodiscard]] bool writable() const noexcept { return writable_ && !blocked_; }
    [[nodiscard]] bool blocked() const noexcept { return blocked_; }
    [[nodiscard]] std::uint64_t last_in_seq() const noexcept { return last_in_seq_; }
    [[nodiscard]] std::uint64_t good_bytes() const noexcept { return good_bytes_; }
    [[nodiscard]] std::uint64_t fail_offset() const noexcept { return fail_offset_; }
    void set_fault_plan(const FaultPlan& p) noexcept { plan_ = p; }

    [[nodiscard]] AppendResult append(std::uint64_t in_seq, const Command& cmd) noexcept {
        const int call = calls_++;
        if (!writable_ || blocked_ || f_ == nullptr || in_seq != last_in_seq_ + 1) return AppendResult::NotWritten;
        if (call == plan_.fail_write_at) return AppendResult::NotWritten;
        std::uint8_t buf[kJournalRecordBytesV2];
        detail::encode_entry_v2(buf, JournalEntry{in_seq, cmd});
        if (call == plan_.short_write_at) {
            (void)std::fwrite(buf, 1, 10, f_);
            (void)std::fflush(f_);
            blocked_ = true;
            return AppendResult::Indeterminate;
        }
        const bool wrote = std::fwrite(buf, 1, sizeof(buf), f_) == sizeof(buf);
        const bool flushed = wrote && std::fflush(f_) == 0 && call != plan_.flush_fail_at;
        if (!flushed) {
            blocked_ = true; // bytes may or may not be in the file
            return AppendResult::Indeterminate;
        }
        last_in_seq_ = in_seq;
        good_bytes_ += sizeof(buf);
        fail_offset_ = good_bytes_;
        return AppendResult::Committed;
    }

private:
    JournalV2&& fail(OpenStatus s, std::uint64_t good, std::uint64_t at, bool close_file = false) {
        status_ = s;
        good_bytes_ = good;
        fail_offset_ = at;
        writable_ = false;
        if (close_file) close();
        return std::move(*this);
    }
    bool truncate_to(std::uint64_t size) noexcept {
        if (std::fflush(f_) != 0) return false;
#if defined(__unix__) || defined(__APPLE__)
        if (::ftruncate(::fileno(f_), static_cast<off_t>(size)) != 0) return false;
#elif defined(_WIN32)
        if (::_chsize_s(::_fileno(f_), static_cast<long long>(size)) != 0) return false;
#else
        return false;
#endif
        return std::fseek(f_, static_cast<long>(size), SEEK_SET) == 0;
    }
    void close() noexcept {
        if (f_ != nullptr) {
            if (!blocked_) (void)std::fflush(f_);
            std::fclose(f_);
            f_ = nullptr;
        }
    }
    void move_from(JournalV2& o) noexcept {
        f_ = o.f_; o.f_ = nullptr;
        status_ = o.status_; writable_ = o.writable_; blocked_ = o.blocked_;
        last_in_seq_ = o.last_in_seq_; good_bytes_ = o.good_bytes_; fail_offset_ = o.fail_offset_;
        plan_ = o.plan_; calls_ = o.calls_;
    }

    std::FILE* f_ = nullptr;
    OpenStatus status_ = OpenStatus::IoError;
    bool writable_ = false;
    bool blocked_ = false;
    std::uint64_t last_in_seq_ = 0, good_bytes_ = 0, fail_offset_ = 0;
    FaultPlan plan_;
    int calls_ = 0;
};

// Read-only follower for a standby. Never writes or truncates. A partial record at the end of the
// file (a writer mid-append) is simply not returned yet; call read_more() again later.
class JournalFollower {
public:
    explicit JournalFollower(std::string path, std::uint64_t config_id)
        : path_(std::move(path)), config_id_(config_id) {}

    // Appends the entries added since the last call. Ok with no entries means "nothing new /
    // waiting for the rest of a record". A non-usable status is sticky.
    OpenStatus read_more(std::vector<JournalEntry>& out) {
        if (!open_status_usable(status_)) return status_;
        std::FILE* f = std::fopen(path_.c_str(), "rb");
        if (f == nullptr) return OpenStatus::IoError; // writer may not have created it yet; not sticky
        std::vector<std::uint8_t> buf;
        const bool read_ok = detail::read_whole(f, buf);
        std::fclose(f);
        if (!read_ok) return OpenStatus::IoError;
        if (buf.size() < offset_) return status_ = OpenStatus::Corrupt; // shrank under us
        const detail::ScanResult s = detail::scan_v2(buf.data(), buf.size(), &config_id_, offset_, last_seq_, out);
        offset_ = s.good_bytes;
        last_seq_ = s.last_in_seq;
        fail_offset_ = s.fail_offset;
        if (s.status != OpenStatus::Ok) return status_ = s.status;
        return OpenStatus::Ok;
    }
    [[nodiscard]] std::uint64_t good_bytes() const noexcept { return offset_; }
    [[nodiscard]] std::uint64_t last_in_seq() const noexcept { return last_seq_; }
    [[nodiscard]] std::uint64_t fail_offset() const noexcept { return fail_offset_; }

private:
    std::string path_;
    std::uint64_t config_id_;
    std::uint64_t offset_ = 0, last_seq_ = 0, fail_offset_ = 0;
    OpenStatus status_ = OpenStatus::Ok;
};

} // namespace px::venue
