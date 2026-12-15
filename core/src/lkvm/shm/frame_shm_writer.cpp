#include "lkvm/shm/frame_shm_writer.hpp"
#include "lkvm/net_win_util.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <sddl.h>

#include <atomic>
#include <cstring>
#include <vector>

namespace lkvm::shm {

namespace {

// Builds a current-user-only DACL (SYSTEM + current user full access) for the named SHM object.
// Caller must LocalFree(*out_sd) when non-null.
bool build_current_user_sd(PSECURITY_DESCRIPTOR* out_sd) noexcept {
    if (!out_sd) return false;
    *out_sd = nullptr;
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return false;

    DWORD needed = 0;
    GetTokenInformation(tok, TokenUser, nullptr, 0, &needed);
    if (needed == 0 || needed > 65536) {
        CloseHandle(tok);
        return false;
    }
    std::vector<uint8_t> buf(needed);
    const BOOL ok_info = GetTokenInformation(tok, TokenUser, buf.data(), needed, &needed);
    CloseHandle(tok);
    if (!ok_info) return false;

    const auto* tu = reinterpret_cast<const TOKEN_USER*>(buf.data());
    LPWSTR sid_str = nullptr;
    if (!ConvertSidToStringSidW(tu->User.Sid, &sid_str) || !sid_str) {
        return false;
    }
    const std::wstring sddl = std::wstring(L"D:P(A;;GA;;;SY)(A;;GA;;;") + sid_str + L")";
    LocalFree(sid_str);

    const BOOL ok_sd = ConvertStringSecurityDescriptorToSecurityDescriptorW(
        sddl.c_str(), SDDL_REVISION_1, out_sd, nullptr);
    return ok_sd != FALSE && *out_sd != nullptr;
}

bool is_pid_alive(uint32_t pid) noexcept {
    if (pid == 0) return false;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
    if (!h) {
        return GetLastError() == ERROR_ACCESS_DENIED;
    }
    DWORD exit_code = 0;
    const BOOL ok = GetExitCodeProcess(h, &exit_code);
    CloseHandle(h);
    return ok && exit_code == STILL_ACTIVE;
}

inline uint32_t load_u32_le(const uint8_t* p) noexcept {
    uint32_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

inline void store_u64_le(uint8_t* p, uint64_t v) noexcept {
    std::memcpy(p, &v, sizeof(v));
}

inline void store_u32_le(uint8_t* p, uint32_t v) noexcept {
    std::memcpy(p, &v, sizeof(v));
}

} // namespace

uint64_t qpc_now_ns() noexcept {
    static LARGE_INTEGER s_freq = []() {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        if (f.QuadPart <= 0) f.QuadPart = 10000000LL;
        return f;
    }();
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    const uint64_t ticks = static_cast<uint64_t>(now.QuadPart);
    const uint64_t freq = static_cast<uint64_t>(s_freq.QuadPart);
    const uint64_t sec = ticks / freq;
    const uint64_t rem = ticks % freq;
    return sec * 1000000000ULL + (rem * 1000000000ULL) / freq;
}

void bgra_to_bgr24(const uint8_t* src_bgra,
                   uint32_t width,
                   uint32_t height,
                   uint32_t src_stride_bytes,
                   uint8_t* dst_bgr24) noexcept {
    if (!src_bgra || !dst_bgr24 || width == 0 || height == 0 ||
        static_cast<uint64_t>(src_stride_bytes) < static_cast<uint64_t>(width) * 4ULL) {
        return;
    }

    const size_t dst_row_bytes = static_cast<size_t>(width) * 3u;
    const uint32_t w8 = width & ~7u;
    const uint32_t w4 = width & ~3u;

    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t* s = src_bgra + static_cast<size_t>(y) * static_cast<size_t>(src_stride_bytes);
        uint8_t* d = dst_bgr24 + static_cast<size_t>(y) * dst_row_bytes;

        uint32_t x = 0;
        // Fast 8-pixel loop: 32 bytes BGRA -> 3 x uint64_t stores (24 bytes compact BGR24).
        // Pure x64 integer bit-packing: zero SSSE3/AVX2 instructions, memory-bandwidth bound (< 0.6 ms @ 1080p).
        for (; x < w8; x += 8) {
            const uint64_t c0 = load_u32_le(s + 0)  & 0x00FFFFFFULL;
            const uint64_t c1 = load_u32_le(s + 4)  & 0x00FFFFFFULL;
            const uint64_t c2 = load_u32_le(s + 8)  & 0x00FFFFFFULL;
            const uint64_t c3 = load_u32_le(s + 12) & 0x00FFFFFFULL;
            const uint64_t c4 = load_u32_le(s + 16) & 0x00FFFFFFULL;
            const uint64_t c5 = load_u32_le(s + 20) & 0x00FFFFFFULL;
            const uint64_t c6 = load_u32_le(s + 24) & 0x00FFFFFFULL;
            const uint64_t c7 = load_u32_le(s + 28) & 0x00FFFFFFULL;

            const uint64_t w0 = c0 | (c1 << 24) | (c2 << 48);
            const uint64_t w1 = (c2 >> 16) | (c3 << 8) | (c4 << 32) | (c5 << 56);
            const uint64_t w2 = (c5 >> 8) | (c6 << 16) | (c7 << 40);

            store_u64_le(d + 0,  w0);
            store_u64_le(d + 8,  w1);
            store_u64_le(d + 16, w2);

            s += 32;
            d += 24;
        }

        // 4-pixel tail: 16 bytes BGRA -> 1 x uint64_t + 1 x uint32_t (12 bytes BGR24)
        if (x < w4) {
            const uint64_t c0 = load_u32_le(s + 0)  & 0x00FFFFFFULL;
            const uint64_t c1 = load_u32_le(s + 4)  & 0x00FFFFFFULL;
            const uint64_t c2 = load_u32_le(s + 8)  & 0x00FFFFFFULL;
            const uint32_t c3 = load_u32_le(s + 12) & 0x00FFFFFFu;

            const uint64_t w0 = c0 | (c1 << 24) | (c2 << 48);
            const uint32_t w1 = static_cast<uint32_t>(c2 >> 16) | (c3 << 8);

            store_u64_le(d + 0, w0);
            store_u32_le(d + 8, w1);

            s += 16;
            d += 12;
            x += 4;
        }

        // Remaining 0..3 pixels
        for (; x < width; ++x) {
            d[0] = s[0];
            d[1] = s[1];
            d[2] = s[2];
            s += 4;
            d += 3;
        }
    }
}

FrameShmWriter::~FrameShmWriter() {
    close();
}

void FrameShmWriter::close_locked() noexcept {
    if (view_) {
        ShmHeaderV1 cur{};
        std::memcpy(&cur, view_, sizeof(cur));
        if (std::memcmp(cur.magic, "LKVM", 4) == 0 && cur.writer_pid == self_pid_) {
            const uint32_t zero_pid = 0;
            std::atomic_thread_fence(std::memory_order_release);
            std::memcpy(view_ + offsetof(ShmHeaderV1, writer_pid), &zero_pid, sizeof(zero_pid));
        }
        UnmapViewOfFile(view_);
        view_ = nullptr;
    }
    if (map_handle_) {
        CloseHandle(static_cast<HANDLE>(map_handle_));
        map_handle_ = nullptr;
    }
}

bool FrameShmWriter::open(const std::string& name, std::string* err_out) {
    std::lock_guard<std::mutex> lk(mu_);
    close_locked();

    name_ = name.empty() ? std::string(kDefaultShmName) : name;
    self_pid_ = static_cast<uint32_t>(GetCurrentProcessId());
    conflict_pid_ = 0;
    last_error_.clear();
    last_w_ = 0;
    last_h_ = 0;
    active_slot_ = 0;
    seq_ = 0;

    // Exact mapping name with NO Global\ prefix (matches Python mmap tagname)
    const std::wstring wname = detail::utf8_to_wide(name_);
    if (wname.empty()) {
        last_error_ = "共享内存名称编码无效";
        if (err_out) *err_out = last_error_;
        return false;
    }
    const DWORD size_hi = static_cast<DWORD>((static_cast<uint64_t>(kShmTotalSize) >> 32) & 0xFFFFFFFFULL);
    const DWORD size_lo = static_cast<DWORD>(static_cast<uint64_t>(kShmTotalSize) & 0xFFFFFFFFULL);

    PSECURITY_DESCRIPTOR sd = nullptr;
    SECURITY_ATTRIBUTES sa{};
    SECURITY_ATTRIBUTES* psa = nullptr;
    if (build_current_user_sd(&sd)) {
        sa.nLength = sizeof(sa);
        sa.lpSecurityDescriptor = sd;
        sa.bInheritHandle = FALSE;
        psa = &sa;
    }

    // Serialize cross-process open() + dual-writer check + initial header write via named Win32 mutex
    // so two processes racing open() cannot both pass the writer_pid guard.
    // Hash long SHM names so the kernel object name never exceeds MAX_PATH (260).
    std::wstring mut_name = L"Local\\ObsLkvm_ShmInit_";
    if (wname.size() <= 200) {
        for (wchar_t ch : wname) {
            mut_name.push_back((ch == L'\\' || ch == L'/') ? L'_' : ch);
        }
    } else {
        uint64_t h = 14695981039346656037ULL;
        for (wchar_t ch : wname) {
            h ^= static_cast<uint64_t>(static_cast<uint16_t>(ch));
            h *= 1099511628211ULL;
        }
        static constexpr wchar_t kHex[] = L"0123456789abcdef";
        mut_name.push_back(L'h');
        for (int shift = 60; shift >= 0; shift -= 4) {
            mut_name.push_back(kHex[(h >> shift) & 0xFULL]);
        }
    }
    HANDLE hinit_mut = CreateMutexW(psa, FALSE, mut_name.c_str());
    bool init_mut_held = false;
    if (hinit_mut) {
        const DWORD wr = WaitForSingleObject(hinit_mut, 2000);
        init_mut_held = (wr == WAIT_OBJECT_0 || wr == WAIT_ABANDONED);
    }
    struct InitMutexGuard {
        HANDLE h = nullptr;
        bool held = false;
        PSECURITY_DESCRIPTOR sd_ptr = nullptr;
        ~InitMutexGuard() {
            if (h) {
                if (held) ReleaseMutex(h);
                CloseHandle(h);
            }
            if (sd_ptr) LocalFree(sd_ptr);
        }
    } init_guard{hinit_mut, init_mut_held, sd};

    HANDLE hmap = CreateFileMappingW(
        INVALID_HANDLE_VALUE,
        psa,
        PAGE_READWRITE,
        size_hi,
        size_lo,
        wname.c_str());
    const DWORD create_err = GetLastError();
    if (!hmap) {
        last_error_ = "创建共享内存 '" + name_ + "' 失败 (Win32=" + std::to_string(create_err) + ")";
        if (err_out) *err_out = last_error_;
        return false;
    }

    void* ptr = MapViewOfFile(hmap, FILE_MAP_ALL_ACCESS, 0, 0, kShmTotalSize);
    if (!ptr) {
        const DWORD gle = GetLastError();
        CloseHandle(hmap);
        last_error_ = "映射共享内存 '" + name_ + "' 失败 (Win32=" + std::to_string(gle) + ")";
        if (err_out) *err_out = last_error_;
        return false;
    }

    auto* base = static_cast<uint8_t*>(ptr);

    // Dual-writer safety check: never clobber a live external writer!
    // Retry briefly if we collide with a live writer's transient seqlock (odd seq) or init (magic=0) window.
    bool recovered_existing = false;
    uint64_t init_odd_seq = 1ULL;
    if (create_err == ERROR_ALREADY_EXISTS) {
        ShmHeaderV1 existing{};
        for (int attempt = 0; attempt < 16; ++attempt) {
            uint64_t seq1 = 0;
            std::memcpy(&seq1, base + offsetof(ShmHeaderV1, seq), sizeof(seq1));
            MemoryBarrier();
            std::memcpy(&existing, base, sizeof(existing));
            MemoryBarrier();
            uint64_t seq2 = 0;
            std::memcpy(&seq2, base + offsetof(ShmHeaderV1, seq), sizeof(seq2));
            const bool has_magic = (std::memcmp(existing.magic, "LKVM", 4) == 0 && existing.version == kShmVersion);
            if (has_magic && seq1 == seq2 && (seq1 & 1ULL) == 0ULL) {
                break;
            }
            if (existing.writer_pid != 0 && existing.writer_pid != self_pid_ && is_pid_alive(existing.writer_pid)) {
                break;
            }
            SwitchToThread();
        }
        const bool has_magic = (std::memcmp(existing.magic, "LKVM", 4) == 0 && existing.version == kShmVersion);
        const bool mid_write_crashed =
            (!has_magic && existing.version == kShmVersion && existing.slot_size == kShmSlotSize && existing.seq > 0);
        if (existing.writer_pid != 0 && existing.writer_pid != self_pid_ && is_pid_alive(existing.writer_pid)) {
            conflict_pid_ = existing.writer_pid;
            last_error_ = "共享内存 '" + name_ + "' 正由外部进程 PID=" +
                          std::to_string(existing.writer_pid) + " 写入，已拒绝覆盖";
            UnmapViewOfFile(ptr);
            CloseHandle(hmap);
            if (err_out) *err_out = last_error_;
            return false;
        }
        if (has_magic || mid_write_crashed) {
            // Dead previous writer: strictly advance to the NEXT even sequence (10->12, 11->12, 0->2)
            // so concurrent seqlock readers never observe a reused even seq with torn init metadata!
            seq_ = (existing.seq + 2ULL) & ~1ULL;
            init_odd_seq = seq_ - 1ULL;
            active_slot_ = existing.active_slot & 1u;
            recovered_existing = true;
        }
    }

    map_handle_ = hmap;
    view_ = base;

    ShmHeaderV1 init_hdr{};
    std::memcpy(init_hdr.magic, "LKVM", 4);
    init_hdr.version = kShmVersion;
    init_hdr.slot_size = kShmSlotSize;
    init_hdr.active_slot = active_slot_;
    init_hdr.width = 0;
    init_hdr.height = 0;
    init_hdr.fmt_code = kShmFmtBgr;
    init_hdr.data_len = 0;
    init_hdr.seq = seq_;
    init_hdr.timestamp_ns = qpc_now_ns();
    init_hdr.writer_pid = self_pid_;
    std::memset(init_hdr.reserved, 0, sizeof(init_hdr.reserved));
    if (recovered_existing) {
        write_header_seqlock_locked(init_hdr, init_odd_seq, seq_);
    } else {
        // Fresh mapping: keep magic=0 until all metadata fields are written, then atomically publish "LKVM".
        uint32_t magic_u32 = 0;
        std::memcpy(&magic_u32, "LKVM", 4);
        const auto* hdr_bytes = reinterpret_cast<const uint8_t*>(&init_hdr);
        InterlockedExchange(reinterpret_cast<volatile LONG*>(view_), 0L);
        std::memcpy(view_ + sizeof(uint32_t), hdr_bytes + sizeof(uint32_t), sizeof(ShmHeaderV1) - sizeof(uint32_t));
        std::atomic_thread_fence(std::memory_order_release);
        InterlockedExchange(reinterpret_cast<volatile LONG*>(view_), static_cast<LONG>(magic_u32));
    }
    return true;
}

void FrameShmWriter::close() noexcept {
    std::lock_guard<std::mutex> lk(mu_);
    close_locked();
}

bool FrameShmWriter::is_open() const noexcept {
    std::lock_guard<std::mutex> lk(mu_);
    return view_ != nullptr;
}

void FrameShmWriter::write_header_seqlock_locked(const ShmHeaderV1& hdr, uint64_t odd_seq, uint64_t even_seq) noexcept {
    // Even/odd seqlock combined with atomic magic gating:
    //   1. Invalidate magic (0) & bump seq to odd BEFORE touching metadata bytes.
    //      - Legacy readers checking magic=="LKVM" retry immediately without seeing torn fields.
    //      - Seqlock readers checking pre/post seq MUST observe s2 != s1 or odd seq.
    //   2. Write all metadata fields (bytes 4..31 and 40..63).
    //   3. Restore magic ("LKVM") with release barrier, then publish even seq LAST.
    uint32_t magic_u32 = 0;
    std::memcpy(&magic_u32, "LKVM", 4);
    const auto* hdr_bytes = reinterpret_cast<const uint8_t*>(&hdr);
    constexpr size_t kMagicSz = sizeof(uint32_t);
    constexpr size_t kSeqOff = offsetof(ShmHeaderV1, seq);
    constexpr size_t kAfterSeqOff = kSeqOff + sizeof(uint64_t);

    std::atomic_thread_fence(std::memory_order_release);
    InterlockedExchange(reinterpret_cast<volatile LONG*>(view_), 0L);
    InterlockedExchange64(reinterpret_cast<volatile LONG64*>(view_ + kSeqOff), static_cast<LONG64>(odd_seq));
    std::memcpy(view_ + kMagicSz, hdr_bytes + kMagicSz, kSeqOff - kMagicSz);
    std::memcpy(view_ + kAfterSeqOff, hdr_bytes + kAfterSeqOff, sizeof(ShmHeaderV1) - kAfterSeqOff);
    std::atomic_thread_fence(std::memory_order_release);
    InterlockedExchange(reinterpret_cast<volatile LONG*>(view_), static_cast<LONG>(magic_u32));
    InterlockedExchange64(reinterpret_cast<volatile LONG64*>(view_ + kSeqOff), static_cast<LONG64>(even_seq));
}

bool FrameShmWriter::publish_header_locked(uint32_t slot_idx, uint32_t width, uint32_t height, uint32_t data_len) {
    const uint64_t odd_seq = seq_ + 1ULL;
    const uint64_t even_seq = seq_ + 2ULL;
    seq_ = even_seq;
    active_slot_ = slot_idx & 1u;
    last_w_ = width;
    last_h_ = height;

    ShmHeaderV1 hdr{};
    std::memcpy(hdr.magic, "LKVM", 4);
    hdr.version = kShmVersion;
    hdr.slot_size = kShmSlotSize;
    hdr.active_slot = active_slot_;
    hdr.width = width;
    hdr.height = height;
    hdr.fmt_code = kShmFmtBgr;
    hdr.data_len = data_len;
    hdr.seq = even_seq;
    hdr.timestamp_ns = qpc_now_ns();
    hdr.writer_pid = self_pid_;
    std::memset(hdr.reserved, 0, sizeof(hdr.reserved));

    write_header_seqlock_locked(hdr, odd_seq, even_seq);
    return true;
}

bool FrameShmWriter::publish_bgra(const uint8_t* bgra_data, uint32_t width, uint32_t height, uint32_t stride_bytes) {
    if (!bgra_data || width == 0 || height == 0 ||
        static_cast<uint64_t>(stride_bytes) < static_cast<uint64_t>(width) * 4ULL) {
        return false;
    }
    const uint64_t data_len64 = static_cast<uint64_t>(width) * static_cast<uint64_t>(height) * 3ULL;
    if (data_len64 == 0 || data_len64 > kShmSlotSize) {
        std::lock_guard<std::mutex> lk(mu_);
        last_error_ = "帧尺寸超出 16 MiB 单槽上限";
        return false;
    }

    std::lock_guard<std::mutex> lk(mu_);
    if (!view_) return false;

    const uint32_t next_slot = (active_slot_ ^ 1u) & 1u;
    uint8_t* dst_ptr = view_ + kShmHeaderSize + static_cast<size_t>(next_slot) * static_cast<size_t>(kShmSlotSize);

    bgra_to_bgr24(bgra_data, width, height, stride_bytes, dst_ptr);
    return publish_header_locked(next_slot, width, height, static_cast<uint32_t>(data_len64));
}

bool FrameShmWriter::publish_bgr24(const uint8_t* bgr_data, uint32_t width, uint32_t height, uint32_t stride_bytes) {
    if (!bgr_data || width == 0 || height == 0 ||
        static_cast<uint64_t>(stride_bytes) < static_cast<uint64_t>(width) * 3ULL) {
        return false;
    }
    const uint64_t row_bytes = static_cast<uint64_t>(width) * 3ULL;
    const uint64_t data_len64 = row_bytes * static_cast<uint64_t>(height);
    if (data_len64 == 0 || data_len64 > kShmSlotSize) {
        std::lock_guard<std::mutex> lk(mu_);
        last_error_ = "帧尺寸超出 16 MiB 单槽上限";
        return false;
    }

    std::lock_guard<std::mutex> lk(mu_);
    if (!view_) return false;

    const uint32_t next_slot = (active_slot_ ^ 1u) & 1u;
    uint8_t* dst_ptr = view_ + kShmHeaderSize + static_cast<size_t>(next_slot) * static_cast<size_t>(kShmSlotSize);

    if (stride_bytes == row_bytes) {
        std::memcpy(dst_ptr, bgr_data, static_cast<size_t>(data_len64));
    } else {
        for (uint32_t y = 0; y < height; ++y) {
            std::memcpy(dst_ptr + static_cast<size_t>(y) * static_cast<size_t>(row_bytes),
                        bgr_data + static_cast<size_t>(y) * static_cast<size_t>(stride_bytes),
                        static_cast<size_t>(row_bytes));
        }
    }
    return publish_header_locked(next_slot, width, height, static_cast<uint32_t>(data_len64));
}

ShmWriterStatus FrameShmWriter::status() const {
    std::lock_guard<std::mutex> lk(mu_);
    ShmWriterStatus s{};
    s.open = (view_ != nullptr);
    s.name = name_;
    s.width = last_w_;
    s.height = last_h_;
    s.seq = seq_;
    s.writer_pid = (view_ != nullptr) ? self_pid_ : 0u;
    s.conflict_pid = conflict_pid_;
    s.last_error = last_error_;
    return s;
}

} // namespace lkvm::shm
