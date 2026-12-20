#pragma once

#include "../common/mem_backend.h"

#include <atomic>
#include <cstdint>
#include <string>

namespace kmem {

struct CeServerConfig {
    uint16_t port = 52736;
    bool bind_all = true;
    bool default_paged_only = true;
    bool verbose = false;
};

class CeServer {
public:
    explicit CeServer(MemBackend &backend);
    ~CeServer();

    bool start_and_serve(const CeServerConfig &cfg);
    void request_stop();

private:
    MemBackend &backend_;
    std::atomic<bool> stop_flag_{false};
    int listen_fd_ = -1;
};

} // namespace kmem
