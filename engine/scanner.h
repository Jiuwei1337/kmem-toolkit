#pragma once

#include "../common/enc_spec.h"
#include "../common/mem_backend.h"

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace kmem {

constexpr size_t MAX_SCAN_RESULTS = 2000000;
constexpr size_t MAX_FUZZY_SNAPSHOT_BYTES = 256 * 1024 * 1024;
constexpr size_t FUZZY_MATERIALIZE_LIMIT = 400000;

enum class FuzzyOp : uint8_t {
    INC = 0,
    DEC,
    UNCHANGED,
    CHANGED,
};

struct ScanEntry {
    uint64_t addr = 0;
    ValueType type = ValueType::I32;
    uint64_t raw_val = 0;
    uint64_t prev_val = 0;
    uint32_t region_tag = REG_OTHER;
    EncSpec enc;
};

struct FuzzyChunk {
    uint64_t start = 0;
    uint64_t end = 0;
    uint32_t tag = REG_OTHER;
    std::vector<uint8_t> data;
    std::vector<uint8_t> alive_bits; // 1 bit per slot (stride = step)
    size_t alive_count = 0;
};

struct ScanStats {
    size_t total_pages = 0;
    size_t skipped_pages = 0;
    size_t scanned_bytes = 0;
    double elapsed_ms = 0.0;
};

struct WriteBackup {
    uint64_t addr = 0;
    ValueType type = ValueType::I32;
    uint64_t old_raw = 0;
};

class ScannerEngine {
public:
    explicit ScannerEngine(MemBackend &backend);

    void clear();
    size_t result_count() const;
    bool has_fuzzy_chunks() const { return fuzzy_active_; }
    bool has_enc_snapshot() const { return enc_active_; }
    size_t fuzzy_count() const;
    ScanStats last_stats() const { return last_stats_; }

    bool search_exact(ValueType type, const std::string &expr, uint32_t region_mask, std::string &err_out);
    bool refine_exact(ValueType type, const std::string &expr, std::string &err_out);

    bool fuzzy_init(ValueType type, uint32_t region_mask, std::string &err_out);
    bool fuzzy_refine(FuzzyOp op, std::string &err_out);

    bool enc_init(ValueType type, const std::string &expr, uint32_t region_mask, std::string &err_out);
    bool enc_refine(ValueType type, const std::string &expr, std::string &err_out);

    static uint64_t decode_entry_raw(const ScanEntry &e);
    static uint64_t encode_entry_val(const ScanEntry &e, uint64_t plain_raw);
    static std::string format_enc_tag(const ScanEntry &e);

    bool search_group(const std::string &expr, uint32_t region_mask, std::string &err_out);

    // Sample candidates repeatedly and drop addresses that fluctuate.
    size_t filter_stable(int samples = 3, int interval_ms = 350);

    // Binary split trial edit: backup & +1 first half, revert, or narrow half.
    size_t bisect_apply_plus1(std::string &err_out);
    size_t bisect_revert();
    size_t bisect_keep_half(bool first_half, bool auto_revert = true);
    bool has_bisect_backup() const { return !bisect_backup_.empty(); }

    size_t write_indices(const std::vector<size_t> &indices, const std::string &val_str);
    size_t write_all(const std::string &val_str);

    // Unified UNDO stack (scan refine / fuzzy bits / write edits).
    void push_write_undo(std::vector<WriteBackup> backups, const std::string &label);
    bool undo(std::string &desc_out);
    size_t undo_depth() const { return undo_stack_.size(); }

    // Refreshes live values for [offset, offset + limit) and returns slice.
    std::vector<ScanEntry> get_results_slice(size_t offset, size_t limit);
    const std::vector<ScanEntry> &results() const { return results_; }

private:
    struct UndoEntry {
        enum class Kind {
            WriteBytes = 0,
            ScanList,
            FuzzyBits,
        };
        Kind kind = Kind::WriteBytes;
        std::string label;
        ValueType type = ValueType::I32;
        std::vector<WriteBackup> writes;
        std::vector<ScanEntry> scan_results;
        std::vector<std::vector<uint8_t>> fuzzy_bits;
        std::vector<size_t> fuzzy_alive_counts;
    };

    void drop_fuzzy();
    bool capture_snapshot_chunks(ValueType type, uint32_t region_mask, std::string &err_out);
    void push_undo_entry(UndoEntry &&entry);
    void snapshot_scan_for_undo(const std::string &label);
    void snapshot_fuzzy_for_undo(const std::string &label);
    size_t materialize_fuzzy_chunks(std::vector<ScanEntry> &out);
    void read_batched_entries(std::vector<ScanEntry> &entries) const;
    void refresh_rel_keys(std::vector<ScanEntry> &entries) const;

    MemBackend &backend_;
    ValueType active_type_ = ValueType::I32;
    size_t fuzzy_step_ = 4;
    bool fuzzy_active_ = false;
    bool enc_active_ = false;
    uint64_t enc_v1_raw_ = 0;
    std::vector<FuzzyChunk> fuzzy_chunks_;
    std::vector<ScanEntry> results_;
    std::vector<WriteBackup> bisect_backup_;
    std::vector<UndoEntry> undo_stack_;
    ScanStats last_stats_;
};

} // namespace kmem
