#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <signal.h>
#include <thread>
#include <chrono>
#include <unistd.h>

namespace {
std::atomic<bool> g_stop{false};
std::atomic<int> g_bump_req{0};
const int32_t g_ro_const = 24680;

void on_sig(int sig) {
    if (sig == SIGUSR1) g_bump_req.fetch_add(1);
    else g_stop.store(true);
}

__attribute__((noinline))
void wp_writer_step(volatile int32_t *ptr) {
    *ptr = *ptr + 1;
}
} // namespace

struct ChildObj {
    int32_t energy;
    float atk_speed;
    int32_t coins;
    int32_t pad;
};

struct ObscuredInt32 {
    volatile uint32_t key;
    volatile uint32_t hidden;
};

struct ParentObj {
    int32_t hp;
    float speed;
    int32_t gold;
    int32_t magic;
    ChildObj *sub;
};

static ParentObj *volatile g_static_parent = nullptr;

int main() {
    ::signal(SIGUSR1, on_sig);
    ::signal(SIGTERM, on_sig);
    ::signal(SIGINT, on_sig);

    volatile int32_t noise_counter = 1;
    volatile int32_t static_target = 13579;
    volatile int32_t freeze_target = 999;
    volatile int32_t wp_target = 4242;

    volatile uint32_t enc_xor_val = 500u ^ 0x5A5A1234u;
    ObscuredInt32 enc_obscured{0x13572468u, 500u ^ 0x13572468u};
    volatile int32_t enc_lin_val = 500 * 2 + 100;

    int32_t code_word = 0;
    std::memcpy(&code_word, reinterpret_cast<const void *>(&wp_writer_step), sizeof(code_word));

    ChildObj *child = new ChildObj{888, 2.5f, 4321, 0};
    ParentObj *parent = new ParentObj{500, 1.25f, 7777, 123456, child};
    g_static_parent = parent;
    std::printf("STATIC_PTR_ADDR=%p\n", reinterpret_cast<const void *>(const_cast<ParentObj *const *>(&g_static_parent)));

    std::thread bg_writer([&wp_target]() {
        while (!g_stop.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(80));
            wp_writer_step(&wp_target);
        }
    });

    std::printf("PID=%d\n", static_cast<int>(::getpid()));
    std::printf("NOISE=%p (%d)\n", reinterpret_cast<const void *>(const_cast<const int32_t *>(&noise_counter)),
                noise_counter);
    std::printf("STATIC=%p (%d)\n", reinterpret_cast<const void *>(const_cast<const int32_t *>(&static_target)),
                static_target);
    std::printf("FREEZE=%p (%d)\n", reinterpret_cast<const void *>(const_cast<const int32_t *>(&freeze_target)),
                freeze_target);
    std::printf("WP_TARGET=%p (%d) WP_FN=%p ROCONST=%p (%d)\n",
                reinterpret_cast<const void *>(const_cast<const int32_t *>(&wp_target)),
                wp_target,
                reinterpret_cast<const void *>(&wp_writer_step),
                reinterpret_cast<const void *>(&g_ro_const),
                g_ro_const);
    std::printf("PARENT=%p HP=%p SPEED=%p GOLD=%p SUB_PTR=%p CHILD=%p ENERGY=%p ATK=%p\n",
                static_cast<void *>(parent),
                static_cast<void *>(&parent->hp),
                static_cast<void *>(&parent->speed),
                static_cast<void *>(&parent->gold),
                static_cast<void *>(&parent->sub),
                static_cast<void *>(child),
                static_cast<void *>(&child->energy),
                static_cast<void *>(&child->atk_speed));
    std::printf("RODATA=%p\n", reinterpret_cast<const void *>(&on_sig));
    std::printf("CODE_ADDR=%p CODE_WORD=%d ENC_XOR=%p ENC_OBS=%p ENC_OBS_KEY=0x%x ENC_LIN=%p\n",
                reinterpret_cast<const void *>(&wp_writer_step),
                code_word,
                reinterpret_cast<const void *>(const_cast<const uint32_t *>(&enc_xor_val)),
                reinterpret_cast<const void *>(const_cast<const uint32_t *>(&enc_obscured.hidden)),
                enc_obscured.key,
                reinterpret_cast<const void *>(const_cast<const int32_t *>(&enc_lin_val)));
    std::fflush(stdout);

    int tick = 0;
    while (!g_stop.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        noise_counter = noise_counter + 1;
        // Periodically try resetting freeze_target so freezer hold test is meaningful
        if (++tick % 4 == 0 && freeze_target != 55555) {
            freeze_target = 999;
        }
        int bumps = g_bump_req.exchange(0);
        if (bumps > 0) {
            parent->hp += 50 * bumps;
            parent->magic += 10 * bumps;
            enc_xor_val = static_cast<uint32_t>(parent->hp) ^ 0x5A5A1234u;
            uint32_t new_key = enc_obscured.key ^ 0x00112233u;
            enc_obscured.key = new_key;
            enc_obscured.hidden = static_cast<uint32_t>(parent->hp) ^ new_key;
            enc_lin_val = parent->hp * 2 + 100;
            std::printf("EVENT_BUMP hp=%d gold=%d static=%d freeze=%d child_energy=%d obs_key=0x%x\n",
                        parent->hp, parent->gold, static_target, freeze_target, child->energy, new_key);
            std::fflush(stdout);
        }
    }

    int32_t dec_xor = static_cast<int32_t>(enc_xor_val ^ 0x5A5A1234u);
    int32_t dec_obs = static_cast<int32_t>(enc_obscured.hidden ^ enc_obscured.key);
    int32_t dec_lin = (enc_lin_val - 100) / 2;
    std::printf("FINAL static=%d hp=%d speed=%.2f freeze=%d ro=%d wp=%d enc_xor=%d enc_obs=%d enc_lin=%d\n",
                static_target, parent->hp, parent->speed, freeze_target, g_ro_const, wp_target,
                dec_xor, dec_obs, dec_lin);
    std::fflush(stdout);
    bg_writer.join();
    delete child;
    delete parent;
    return 0;
}
