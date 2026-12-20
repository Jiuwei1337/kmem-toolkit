#pragma once

#include "../common/enc_spec.h"
#include "../common/mem_backend.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace kmem {

struct SavedItem {
    int id = 0;
    uint64_t addr = 0;
    ValueType type = ValueType::I32;
    std::string name;
    uint64_t raw_val = 0;
    uint64_t plain_raw = 0;
    std::string val_str;
    bool frozen = false;
    std::string live_val;
    EncSpec enc;
};

struct RadarChange {
    int32_t offset = 0;
    uint64_t addr = 0;
    int32_t old_i32 = 0;
    int32_t new_i32 = 0;
    float old_f32 = 0.0f;
    float new_f32 = 0.0f;
};

struct SubPtrHit {
    int32_t offset_in_parent = 0;
    uint64_t ptr_addr = 0;
    uint32_t region_tag = REG_OTHER;
    int32_t i32[4] = {0, 0, 0, 0};
    float f32[4] = {0.0f, 0.0f, 0.0f, 0.0f};
};

struct PtrChainHit {
    std::string module_name;
    uint64_t base_offset = 0;
    std::vector<uint64_t> offsets;
    uint64_t resolved_addr = 0;
};

class FreezerEngine {
public:
    explicit FreezerEngine(MemBackend &backend);
    ~FreezerEngine();

    void start();
    void stop();
    void set_interval_ms(int ms);
    int interval_ms() const;

    int add_item(uint64_t addr, ValueType type, const std::string &name,
                 const std::string &val_str, bool frozen = false,
                 const EncSpec &enc = EncSpec{});
    bool remove_item(int id);
    bool update_item(int id, const std::string *name, const std::string *val_str, const int *frozen);
    void set_all_frozen(bool frozen);
    void clear();
    std::vector<SavedItem> list_items();

    // Nearby +/-4KB delta radar
    bool radar_snapshot(uint64_t center_addr, std::string &err_out);
    std::vector<RadarChange> radar_diff(std::string &err_out);
    // 1-level heap sub-pointer inspector (+/-512B around center_addr, auto 32/64-bit)
    std::vector<SubPtrHit> radar_sub_pointers(uint64_t center_addr, std::string &err_out);
    // 1~2 level static module base pointer scanner (auto 32/64-bit) + cross-restart rescan
    std::vector<PtrChainHit> ptr_scan(uint64_t target_addr, uint64_t max_offset, int max_depth,
                                      const std::string &save_path, std::string &err_out);
    std::vector<PtrChainHit> ptr_rescan(uint64_t new_target_addr, const std::string &save_path,
                                        std::string &err_out);

private:
    void worker_loop();

    MemBackend &backend_;
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::thread worker_;
    bool running_ = false;
    bool started_ = false;
    int interval_ms_ = 100;
    int next_id_ = 1;
    std::vector<SavedItem> items_;

    // Radar state
    uint64_t radar_base_ = 0;
    uint64_t radar_center_ = 0;
    std::vector<uint8_t> radar_buf_;
};

} // namespace kmem
