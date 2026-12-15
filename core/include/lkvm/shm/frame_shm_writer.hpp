#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>

namespace lkvm::shm {

// Byte-exact LocalKVM_Frame_v1 constants (64B header + dual 16 MiB BGR24 slots)
constexpr const char* kDefaultShmName = "LocalKVM_Frame_v1";
constexpr uint32_t kShmVersion = 1;
constexpr uint32_t kShmFmtBgr = 1;
constexpr uint32_t kShmHeaderSize = 64;
constexpr uint32_t kShmSlotSize = 16u * 1024u * 1024u; // 16 MiB per slot
constexpr size_t   kShmTotalSize = kShmHeaderSize + 2u * static_cast<size_t>(kShmSlotSize); // 33,554,496 B

#pragma pack(push, 1)
struct ShmHeaderV1 {
    char magic[4];         // "LKVM"
    uint32_t version;      // 1
    uint32_t slot_size;    // 16,777,216
    uint32_t active_slot;  // 0 or 1
    uint32_t width;        // frame width (px)
    uint32_t height;       // frame height (px)
    uint32_t fmt_code;     // 1 = compact top-down BGR24
    uint32_t data_len;     // width * height * 3
    uint64_t seq;          // monotonic frame sequence starting at 1
    uint64_t timestamp_ns; // Windows QPC monotonic nanoseconds (matches Python time.perf_counter_ns())
    uint32_t writer_pid;   // current writer PID (0 when closed)
    uint8_t reserved[12];  // zero-filled
};
#pragma pack(pop)

static_assert(sizeof(ShmHeaderV1) == 64, "ShmHeaderV1 MUST be exactly 64 bytes");
static_assert(offsetof(ShmHeaderV1, magic) == 0);
static_assert(offsetof(ShmHeaderV1, version) == 4);
static_assert(offsetof(ShmHeaderV1, slot_size) == 8);
static_assert(offsetof(ShmHeaderV1, active_slot) == 12);
static_assert(offsetof(ShmHeaderV1, width) == 16);
static_assert(offsetof(ShmHeaderV1, height) == 20);
static_assert(offsetof(ShmHeaderV1, fmt_code) == 24);
static_assert(offsetof(ShmHeaderV1, data_len) == 28);
static_assert(offsetof(ShmHeaderV1, seq) == 32);
static_assert(offsetof(ShmHeaderV1, timestamp_ns) == 40);
static_assert(offsetof(ShmHeaderV1, writer_pid) == 48);
static_assert(offsetof(ShmHeaderV1, reserved) == 52);

struct ShmWriterStatus {
    bool open = false;
    std::string name;
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t seq = 0;
    uint32_t writer_pid = 0;
    uint32_t conflict_pid = 0;
    std::string last_error;
};

// Monotonic nanoseconds from Windows QPC matching Python's time.perf_counter_ns().
[[nodiscard]] uint64_t qpc_now_ns() noexcept;

// High-speed pure C++20 BGRA8 (with arbitrary row stride) -> compact top-down BGR24 converter.
// Zero OpenCV, zero AVX/SSSE3 instructions (100% x64 SSE2 baseline compatible, < 1 ms @ 1080p).
void bgra_to_bgr24(const uint8_t* src_bgra,
                   uint32_t width,
                   uint32_t height,
                   uint32_t src_stride_bytes,
                   uint8_t* dst_bgr24) noexcept;

// Double-buffered LocalKVM_Frame_v1 shared memory frame writer.
// Safe to call from background worker thread (NEVER call from OBS graphics render thread!).
class FrameShmWriter {
public:
    FrameShmWriter() = default;
    ~FrameShmWriter();

    FrameShmWriter(const FrameShmWriter&) = delete;
    FrameShmWriter& operator=(const FrameShmWriter&) = delete;

    // Opens or creates the named pagefile-backed shared memory mapping.
    // Refuses to clobber if another live external writer_pid is actively writing.
    bool open(const std::string& name = kDefaultShmName, std::string* err_out = nullptr);

    // Zeroes writer_pid (if owned by current process), unmaps view, and closes handle.
    void close() noexcept;

    [[nodiscard]] bool is_open() const noexcept;

    // Converts BGRA8 frame directly into the inactive BGR24 slot and publishes header atomically.
    bool publish_bgra(const uint8_t* bgra_data, uint32_t width, uint32_t height, uint32_t stride_bytes);

    // Publishes an already-compact or strided BGR24 frame directly into the inactive slot.
    bool publish_bgr24(const uint8_t* bgr_data, uint32_t width, uint32_t height, uint32_t stride_bytes);

    [[nodiscard]] ShmWriterStatus status() const;

private:
    void close_locked() noexcept;
    void write_header_seqlock_locked(const ShmHeaderV1& hdr, uint64_t odd_seq, uint64_t even_seq) noexcept;
    bool publish_header_locked(uint32_t slot_idx, uint32_t width, uint32_t height, uint32_t data_len);

    mutable std::mutex mu_;
    void* map_handle_ = nullptr;
    uint8_t* view_ = nullptr;
    std::string name_;
    uint32_t self_pid_ = 0;
    uint32_t active_slot_ = 0;
    uint32_t last_w_ = 0;
    uint32_t last_h_ = 0;
    uint64_t seq_ = 0;
    uint32_t conflict_pid_ = 0;
    std::string last_error_;
};

} // namespace lkvm::shm
