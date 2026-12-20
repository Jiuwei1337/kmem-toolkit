#pragma once

#include <cstdint>
#include <cstddef>
#include <string>
#include <vector>
#include <sys/types.h>

#include "../driver/kmem_drv.h"

namespace kmem {

constexpr size_t KMEM_MAX_CHUNK = 2 * 1024 * 1024; // 2MB chunked transfers
constexpr size_t KMEM_PAGE_SIZE = 4096;

// Strip ARM64 TBI (Top Byte Ignore, e.g. Scudo 0xb4... heap tags) for VMA lookup.
inline uint64_t untag_addr(uint64_t addr) {
#ifdef __aarch64__
    return addr & 0x00FFFFFFFFFFFFFFULL;
#else
    return addr;
#endif
}

enum RegionMask : uint32_t {
    REG_A     = 1u << 0,
    REG_CA    = 1u << 1,
    REG_CD    = 1u << 2,
    REG_CB    = 1u << 3,
    REG_JH    = 1u << 4,
    REG_OTHER = 1u << 5,
    REG_XA    = 1u << 6,
    REG_XS    = 1u << 7,
    REG_DEFAULT = REG_A | REG_CA | REG_CD | REG_CB,
    REG_ALL   = REG_A | REG_CA | REG_CD | REG_CB | REG_JH | REG_OTHER | REG_XA | REG_XS,
};

enum class ValueType : uint8_t {
    I8 = 0,  // B
    I16,     // W
    I32,     // D
    F32,     // F
    I64,     // Q
    F64,     // E
};

struct MapRegion {
    uint64_t start = 0;
    uint64_t end = 0;
    uint64_t offset = 0;
    bool r = false;
    bool w = false;
    bool x = false;
    bool is_private = false;
    uint32_t tag = REG_OTHER;
    std::string path;

    uint64_t size() const { return (end > start) ? (end - start) : 0; }
    bool is_rw_private() const { return r && w && is_private; }
};

struct MemSpan {
    uint64_t start = 0;
    uint64_t end = 0;
    uint32_t tag = REG_OTHER;
    bool r = false;
    bool w = false;
    bool x = false;
    bool is_private = false;

    uint64_t size() const { return (end > start) ? (end - start) : 0; }
};

struct BatchMemOp {
    uint64_t addr = 0;
    void *buf = nullptr;
    size_t len = 0;
    ssize_t result = -1;
};

struct DriverInfo {
    bool available = false;
    uint32_t version = 0;
    uint32_t num_brps = 0;
    uint32_t num_wrps = 0;
    bool has_step_fix = false;
    uint32_t active_slots = 0;
};

struct ProcInfo {
    int pid = 0;
    int uid = 0;
    std::string name;
};

size_t value_type_size(ValueType t);
const char *value_type_code(ValueType t);
bool parse_value_type(const std::string &s, ValueType &out);
const char *region_tag_name(uint32_t tag);
uint32_t parse_region_mask(const std::string &s);
bool parse_value_bytes(ValueType t, const std::string &text, uint64_t &raw_out);
std::string format_value_bytes(ValueType t, uint64_t raw);

class MemBackend {
public:
    MemBackend();
    ~MemBackend();

    MemBackend(const MemBackend &) = delete;
    MemBackend &operator=(const MemBackend &) = delete;

    // Kernel driver integration (/dev/kmem_drv)
    bool reopen_driver();
    void close_driver();
    void set_use_kernel_driver(bool enabled) { use_driver_ = enabled; }
    bool use_kernel_driver() const { return use_driver_; }
    bool has_kernel_driver() const { return drv_fd_ >= 0 && use_driver_; }
    DriverInfo driver_info() const;

    // Hardware watchpoint / breakpoint IOCTLs (ptrace-less)
    bool wp_add(int pid, int tid, uint32_t slot, uint32_t bptype, uint32_t bpsize,
                uint64_t addr, uint32_t *attached_threads = nullptr, int *err_out = nullptr) const;
    bool wp_del(uint32_t slot) const;
    bool wp_clear() const;
    int wp_poll(uint32_t timeout_ms, std::vector<kmem_wp_event> &events, uint32_t max_events = 64,
                uint32_t *dropped_out = nullptr) const;

    std::vector<ProcInfo> list_processes(bool user_apps_only = true) const;
    bool attach(int pid);
    void detach();
    int target_pid() const { return pid_; }
    bool is_target_alive() const;

    static bool is_process_64bit(int pid);
    static std::vector<int> list_threads(int pid);
    static int get_process_uid(int pid);
    static std::vector<MapRegion> read_maps_for_pid(int pid);

    bool refresh_maps() const;
    std::vector<MapRegion> get_maps(bool writable_only = false) const;
    uint64_t get_module_base(const std::string &so_name) const;
    bool is_addr_in_rw_private(uint64_t addr, size_t len) const;
    uint32_t classify_addr(uint64_t addr) const;

    // Pagemap-filtered present/swapped spans (skips uncommitted zero pages & unmapped holes).
    std::vector<MemSpan> get_present_spans(uint32_t region_mask, bool writable_only,
                                           bool skip_shared = false,
                                           size_t *skipped_pages_out = nullptr,
                                           size_t *total_pages_out = nullptr) const;
    static std::vector<MemSpan> get_present_spans_for_pid(int pid, const std::vector<MapRegion> &maps,
                                                           uint32_t region_mask, bool writable_only,
                                                           bool skip_shared = false,
                                                           size_t *skipped_pages_out = nullptr,
                                                           size_t *total_pages_out = nullptr);

    // Memory R/W (supports arbitrary rw-p and r-xp/r--p via kernel driver or /proc/<pid>/mem fallback).
    ssize_t read_mem(uint64_t addr, void *buf, size_t len) const;
    ssize_t write_mem(uint64_t addr, const void *buf, size_t len) const;

    // Per-PID direct R/W (used by concurrent CE Server clients).
    ssize_t read_mem_pid(int pid, uint64_t addr, void *buf, size_t len, int mem_fd = -1) const;
    ssize_t write_mem_pid(int pid, uint64_t addr, const void *buf, size_t len, int mem_fd = -1) const;

    // Batched scatter/gather R/W (up to 1024 ops per kernel ioctl or process_vm_* call).
    size_t read_batch(std::vector<BatchMemOp> &ops) const;
    size_t write_batch(std::vector<BatchMemOp> &ops) const;

    template <typename T>
    bool read_val(uint64_t addr, T &out) const {
        return read_mem(addr, &out, sizeof(T)) == static_cast<ssize_t>(sizeof(T));
    }

    template <typename T>
    bool write_val(uint64_t addr, const T &val) const {
        return write_mem(addr, &val, sizeof(T)) == static_cast<ssize_t>(sizeof(T));
    }

private:
    static uint32_t classify_region(const MapRegion &reg);
    static bool find_in_maps(const std::vector<MapRegion> &maps, uint64_t addr, size_t len, uint32_t *tag_out);
    void ensure_mem_fd() const;
    void close_mem_fd() const;

    int drv_fd_ = -1;
    bool use_driver_ = true;
    int pid_ = -1;
    mutable int mem_fd_ = -1;
    mutable std::vector<MapRegion> cached_maps_;
};

} // namespace kmem
