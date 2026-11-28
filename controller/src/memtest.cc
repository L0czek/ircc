#include <cstdint>
#include <cstddef>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <system_error>

#include "aps6404l.hpp"
#include "log.hpp"
#include "board.h"
#include "tasks.hpp"
#include "memtest.hpp"

// Set by controller_system_init() (ctl.cc). Defined at global scope: it used to be
// defined inside namespace memtest, so the global declaration had no definition.
psram::PSRAMDriver* g_psram_driver = nullptr;

namespace memtest {

constexpr size_t QUICK_TEST_SIZE = 64 * 1024;  // region used while training the clock
constexpr size_t BUFFER_SIZE = 1024;           // 2 x 1 KB static ping-pong buffers (RAM is tight)
constexpr int NUM_ITERATIONS = 3;              // full test iterations
constexpr uint32_t kDmaTimeoutMs = 100;        // one 1 KB bulk transfer takes ~15 us

// QSPI clock division factors to try, fastest first (fCLK = fkernel / factor).
// Factors that violate the PSRAM timing (> 84 MHz, or too slow for tCEM) are
// rejected by the driver and skipped.
constexpr uint32_t PRESCALER_VALUES[] = {2, 3, 4, 5, 6, 8, 10, 12, 16};

// Ping-pong buffers: the DMA moves one while the CPU fills/checks the other.
alignas(32) uint32_t g_buffers[2][BUFFER_SIZE / 4];

uint32_t last_duration_ms = 0;
Stats last_stats{};

namespace {
Progress g_progress{};
}

const Progress& progress() { return g_progress; }

void mark_queued() {
    g_progress.phase = Phase::Training;
    g_progress.start_ms = HAL_GetTick();
    g_progress.end_ms = 0;
    g_progress.bytes_done = 0;
    g_progress.bytes_total = 0;
}

namespace {

// ---- DMA completion (called from the QUADSPI DMA interrupt, NVIC priority 0: no RTOS calls)
volatile bool g_dma_done = false;
volatile int g_dma_error = 0;

void dma_done(void* /*context*/, std::error_code result) {
    g_dma_error = result.value();
    g_dma_done = true;
}

// ---- Progress (memtest::progress())
uint32_t g_pass_start_ms = 0;
uint32_t g_pass_bytes = 0;
bool g_counting = false;   // run() counts bytes; training does not

void begin_pass(Phase phase, bool reading) {
    g_progress.phase = phase;
    g_progress.reading = reading;
    g_pass_start_ms = HAL_GetTick();
    g_pass_bytes = 0;
}

void advance(size_t n) {
    if (!g_counting) {
        return;
    }
    g_progress.bytes_done = g_progress.bytes_done + static_cast<uint32_t>(n);
    g_pass_bytes += static_cast<uint32_t>(n);
    const uint32_t dt = HAL_GetTick() - g_pass_start_ms;
    if (dt >= 20) {
        g_progress.rate_kbps = static_cast<uint32_t>(static_cast<uint64_t>(g_pass_bytes) * 1000u / 1024u / dt);
    }
}

// ---- Cycle counter for throughput
void cycle_counter_start() {
    CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
    DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
}

uint32_t kbps(size_t bytes, uint32_t cycles) {
    if (cycles == 0) {
        return 0;
    }
    return static_cast<uint32_t>(static_cast<uint64_t>(bytes) * SystemCoreClock / 1024u / cycles);
}

// ---- Test patterns, generated word by word (writes fill a buffer, reads compare in place)
enum class Pattern { Random, WalkingOnes, WalkingZeros };

Phase phase_of(Pattern p) {
    switch (p) {
        case Pattern::Random: return Phase::Random;
        case Pattern::WalkingOnes: return Phase::WalkingOnes;
        case Pattern::WalkingZeros: return Phase::WalkingZeros;
    }
    return Phase::Random;
}

const char* pattern_name(Pattern p) {
    switch (p) {
        case Pattern::Random: return "random";
        case Pattern::WalkingOnes: return "walking ones";
        case Pattern::WalkingZeros: return "walking zeros";
    }
    return "?";
}

class Generator {
public:
    Generator(Pattern p, uint32_t seed) : pattern_(p), state_(seed ? seed : 1u) {}

    uint32_t next() {
        switch (pattern_) {
            case Pattern::Random:
                // xorshift32: 4 bytes per step and 4 B of state
                state_ ^= state_ << 13;
                state_ ^= state_ >> 17;
                state_ ^= state_ << 5;
                return state_;
            case Pattern::WalkingOnes:
                // bytes 01 02 04 08 10 20 40 80 repeating (little endian words)
                return (index_++ & 1u) ? 0x80402010u : 0x08040201u;
            case Pattern::WalkingZeros:
                return (index_++ & 1u) ? ~0x80402010u : ~0x08040201u;
        }
        return 0;
    }

private:
    Pattern pattern_;
    uint32_t state_;
    uint32_t index_ = 0;
};

class MemTest {
public:
    // Full test: raw DMA bandwidth, then NUM_ITERATIONS x the three patterns over the whole memory.
    bool run_tests() {
        const size_t size = g_psram_driver->psram_get_size();
        cycle_counter_start();
        if (g_progress.phase != Phase::Training) {
            g_progress.start_ms = HAL_GetTick();   // else: elapsed includes the training
        }
        g_progress.end_ms = 0;
        g_progress.iteration = 0;
        g_progress.iterations = NUM_ITERATIONS;
        g_progress.bytes_done = 0;
        g_progress.bytes_total = static_cast<uint32_t>(size * (4 + NUM_ITERATIONS * 3 * 2));
        g_progress.clock_hz = g_psram_driver->psram_get_clock_hz();
        g_progress.runs = g_progress.runs + 1;
        g_counting = true;
        os::info("PSRAM test: %u bytes, %d iterations, DMA\n", static_cast<unsigned>(size), NUM_ITERATIONS);
        const uint32_t start_ms = HAL_GetTick();

        bool ok = measure_bandwidth(size);
        for (int iter = 0; ok && iter < NUM_ITERATIONS; ++iter) {
            const uint32_t seed = 0xDEADBEEFu + static_cast<uint32_t>(iter) * 0x12345678u;
            g_progress.iteration = static_cast<uint8_t>(iter + 1);
            for (Pattern p : {Pattern::Random, Pattern::WalkingOnes, Pattern::WalkingZeros}) {
                if (!test_pattern(p, seed, size, iter == 0 && p == Pattern::Random)) {
                    os::error("PSRAM %s test failed on iteration %d\n", pattern_name(p), iter + 1);
                    ok = false;
                    break;
                }
            }
        }

        last_duration_ms = HAL_GetTick() - start_ms;
        last_stats.duration_ms = last_duration_ms;
        last_stats.passed = ok;
        g_counting = false;
        g_progress.end_ms = HAL_GetTick();
        g_progress.phase = ok ? Phase::Passed : Phase::Failed;
        if (ok) {
            os::info("PSRAM test passed in %lu ms\n", static_cast<unsigned long>(last_duration_ms));
        } else {
            os::error("PSRAM test failed after %lu ms\n", static_cast<unsigned long>(last_duration_ms));
        }
        return ok;
    }

    // Fastest clock division whose init and a QUICK_TEST_SIZE random test pass (0 = none).
    uint32_t find_fastest_prescaler() {
        cycle_counter_start();
        g_progress.phase = Phase::Training;
        g_progress.start_ms = HAL_GetTick();
        g_progress.end_ms = 0;
        g_progress.bytes_done = 0;
        g_progress.bytes_total = 0;
        for (uint32_t division : PRESCALER_VALUES) {
            auto result = g_psram_driver->psram_set_clock_prescaler(division);
            if (!result) {
                continue;   // clock outside the PSRAM limits
            }
            result = g_psram_driver->psram_init();
            if (!result) {
                os::warn("PSRAM training: init failed at /%u: %s\n", static_cast<unsigned>(division),
                         result.error().message().c_str());
                continue;
            }
            if (test_pattern(Pattern::Random, 0xDEADBEEFu, QUICK_TEST_SIZE, false)) {
                os::info("PSRAM training: /%u (%lu Hz) passed\n", static_cast<unsigned>(division),
                         static_cast<unsigned long>(g_psram_driver->psram_get_clock_hz()));
                return division;
            }
            os::warn("PSRAM training: /%u failed\n", static_cast<unsigned>(division));
        }
        return 0;
    }

private:
    uint8_t* buffer(size_t i) { return reinterpret_cast<uint8_t*>(g_buffers[i & 1u]); }

    // Start one bulk DMA transfer of a whole buffer.
    bool start(bool is_read, uint32_t address, size_t i) {
        g_dma_done = false;
        auto r = g_psram_driver->psram_dma_transfer(is_read, address, buffer(i), BUFFER_SIZE);
        if (!r) {
            os::error("PSRAM DMA %s start at 0x%06lX: %s\n", is_read ? "read" : "write",
                      static_cast<unsigned long>(address), r.error().message().c_str());
            return false;
        }
        return true;
    }

    bool wait(uint32_t address) {
        const uint32_t t0 = HAL_GetTick();
        while (!g_dma_done) {
            if (HAL_GetTick() - t0 > kDmaTimeoutMs) {
                os::error("PSRAM DMA timeout at 0x%06lX\n", static_cast<unsigned long>(address));
                return false;
            }
        }
        if (g_dma_error != 0) {
            os::error("PSRAM DMA error %d at 0x%06lX\n", g_dma_error, static_cast<unsigned long>(address));
            return false;
        }
        return true;
    }

    bool begin() {
        auto r = g_psram_driver->psram_dma_begin(&dma_done, nullptr);
        if (!r) {
            os::error("PSRAM DMA session: %s\n", r.error().message().c_str());
            return false;
        }
        return true;
    }

    void fill(size_t i, Generator& gen) {
        uint32_t* w = g_buffers[i & 1u];
        for (size_t k = 0; k < BUFFER_SIZE / 4; ++k) {
            w[k] = gen.next();
        }
    }

    bool check(size_t i, Generator& gen, uint32_t address) {
        const uint32_t* w = g_buffers[i & 1u];
        for (size_t k = 0; k < BUFFER_SIZE / 4; ++k) {
            const uint32_t expected = gen.next();
            if (w[k] != expected) {
                os::error("PSRAM mismatch at 0x%06lX: wrote %08lX read %08lX\n",
                          static_cast<unsigned long>(address + k * 4), static_cast<unsigned long>(expected),
                          static_cast<unsigned long>(w[k]));
                return false;
            }
        }
        return true;
    }

    // Write the whole region, then read it all back (catches aliased addresses).
    // The DMA works on one buffer while the CPU fills or checks the other.
    bool test_pattern(Pattern p, uint32_t seed, size_t size, bool record) {
        const size_t blocks = size / BUFFER_SIZE;
        if (!begin()) {
            return false;
        }
        bool ok = true;

        // Write pass: fill block b+1 while block b is on the bus.
        Generator wgen(p, seed);
        begin_pass(phase_of(p), false);
        uint32_t t0 = DWT->CYCCNT;
        fill(0, wgen);
        for (size_t b = 0; ok && b < blocks; ++b) {
            const uint32_t address = static_cast<uint32_t>(b * BUFFER_SIZE);
            ok = start(false, address, b);
            if (ok && b + 1 < blocks) {
                fill(b + 1, wgen);
            }
            ok = ok && wait(address);
            if (ok) {
                advance(BUFFER_SIZE);
            }
        }
        const uint32_t write_cycles = DWT->CYCCNT - t0;

        // Read pass: read block b+1 while block b is checked.
        Generator rgen(p, seed);
        begin_pass(phase_of(p), true);
        t0 = DWT->CYCCNT;
        ok = ok && start(true, 0, 0);
        for (size_t b = 0; ok && b < blocks; ++b) {
            const uint32_t address = static_cast<uint32_t>(b * BUFFER_SIZE);
            ok = wait(address);
            if (ok && b + 1 < blocks) {
                ok = start(true, static_cast<uint32_t>((b + 1) * BUFFER_SIZE), b + 1);
            }
            ok = ok && check(b, rgen, address);
            if (ok) {
                advance(BUFFER_SIZE);
            }
        }
        const uint32_t read_cycles = DWT->CYCCNT - t0;

        (void)g_psram_driver->psram_dma_end();
        if (ok && record) {
            last_stats.test_write_kbps = kbps(size, write_cycles);
            last_stats.test_read_kbps = kbps(size, read_cycles);
            os::info("PSRAM %s write+fill %lu KB/s, read+check %lu KB/s\n", pattern_name(p),
                     static_cast<unsigned long>(last_stats.test_write_kbps),
                     static_cast<unsigned long>(last_stats.test_read_kbps));
        }
        return ok;
    }

    // Raw throughput: back-to-back 1 KB transfers, no CPU work in between. First the
    // CPU-polled path (psram_write/psram_read), then the DMA path.
    bool measure_bandwidth(size_t size) {
        const size_t blocks = size / BUFFER_SIZE;
        bool ok = true;
        begin_pass(Phase::Bandwidth, false);
        uint32_t t0 = DWT->CYCCNT;
        for (size_t b = 0; ok && b < blocks; ++b) {
            ok = g_psram_driver->psram_write(static_cast<uint32_t>(b * BUFFER_SIZE), buffer(0), BUFFER_SIZE).has_value();
            advance(BUFFER_SIZE);
        }
        const uint32_t cpu_write_cycles = DWT->CYCCNT - t0;
        begin_pass(Phase::Bandwidth, true);
        t0 = DWT->CYCCNT;
        for (size_t b = 0; ok && b < blocks; ++b) {
            ok = g_psram_driver->psram_read(static_cast<uint32_t>(b * BUFFER_SIZE), buffer(0), BUFFER_SIZE).has_value();
            advance(BUFFER_SIZE);
        }
        const uint32_t cpu_read_cycles = DWT->CYCCNT - t0;
        if (!ok) {
            os::error("PSRAM CPU-polled bandwidth pass failed\n");
            return false;
        }
        last_stats.cpu_write_kbps = kbps(size, cpu_write_cycles);
        last_stats.cpu_read_kbps = kbps(size, cpu_read_cycles);
        os::info("PSRAM CPU-polled: write %lu KB/s, read %lu KB/s\n",
                 static_cast<unsigned long>(last_stats.cpu_write_kbps),
                 static_cast<unsigned long>(last_stats.cpu_read_kbps));

        if (!begin()) {
            return false;
        }
        begin_pass(Phase::Bandwidth, false);
        t0 = DWT->CYCCNT;
        for (size_t b = 0; ok && b < blocks; ++b) {
            const uint32_t address = static_cast<uint32_t>(b * BUFFER_SIZE);
            ok = start(false, address, 0) && wait(address);
            advance(BUFFER_SIZE);
        }
        const uint32_t write_cycles = DWT->CYCCNT - t0;
        begin_pass(Phase::Bandwidth, true);
        t0 = DWT->CYCCNT;
        for (size_t b = 0; ok && b < blocks; ++b) {
            const uint32_t address = static_cast<uint32_t>(b * BUFFER_SIZE);
            ok = start(true, address, 0) && wait(address);
            advance(BUFFER_SIZE);
        }
        const uint32_t read_cycles = DWT->CYCCNT - t0;
        (void)g_psram_driver->psram_dma_end();

        if (ok) {
            last_stats.raw_write_kbps = kbps(size, write_cycles);
            last_stats.raw_read_kbps = kbps(size, read_cycles);
            last_stats.clock_hz = g_psram_driver->psram_get_clock_hz();
            os::info("PSRAM raw DMA at %lu Hz: write %lu KB/s, read %lu KB/s\n",
                     static_cast<unsigned long>(last_stats.clock_hz),
                     static_cast<unsigned long>(last_stats.raw_write_kbps),
                     static_cast<unsigned long>(last_stats.raw_read_kbps));
        }
        return ok;
    }
};

} // namespace

bool run() {
    if (!g_psram_driver) {
        os::error("PSRAM driver not initialized\n");
        return false;
    }
    MemTest tester;
    return tester.run_tests();
}

uint32_t train() {
    if (!g_psram_driver) {
        os::error("PSRAM driver not initialized\n");
        return 0;
    }
    MemTest tester;
    const uint32_t division = tester.find_fastest_prescaler();
    if (division == 0) {
        os::error("PSRAM training: no clock works\n");
    }
    return division;
}

} // namespace memtest
