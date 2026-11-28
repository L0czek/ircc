#ifndef __MEMTEST_HPP__
#define __MEMTEST_HPP__

#include <cstdint>

namespace memtest {

/// Results of the last run() (KB/s = 1024 bytes per second).
struct Stats {
    uint32_t clock_hz;          ///< QSPI clock during the test
    uint32_t raw_write_kbps;    ///< DMA write, no CPU work between 1 KB transfers
    uint32_t raw_read_kbps;     ///< DMA read, same
    uint32_t test_write_kbps;   ///< random pattern write incl. generating the data
    uint32_t test_read_kbps;    ///< random pattern read incl. checking the data
    uint32_t duration_ms;       ///< whole run()
    bool passed;
    uint32_t cpu_write_kbps;    ///< CPU-polled psram_write, 1 KB blocks
    uint32_t cpu_read_kbps;     ///< CPU-polled psram_read, 1 KB blocks
};

/**
 * @brief Full PSRAM test over the whole memory, through the QUADSPI DMA: raw DMA
 *        bandwidth, then 3 iterations of random / walking-ones / walking-zeros, each
 *        writing the whole memory before reading it back (catches aliased addresses).
 *        Destroys the PSRAM content.
 *
 * Needs g_psram_driver set and initialized, and no DMA session active.
 * @return true if all tests passed
 */
bool run();

/**
 * @brief Memory training: the fastest QSPI clock division (fCLK = fkernel / division)
 *        at which psram_init() and a 64 KB random DMA test pass. Leaves the clock there.
 * @return the division, or 0 if none works
 */
uint32_t train();

/// What train()/run() are doing, for progress displays (host, front panel).
enum class Phase : uint8_t { Idle, Training, Bandwidth, Random, WalkingOnes, WalkingZeros, Passed, Failed };

/// Live progress. Written by the test task only; each field is a single word, so a
/// reader in another task sees consistent values per field.
struct Progress {
    volatile Phase phase;
    volatile uint8_t iteration;      ///< 1-based, pattern phases
    volatile uint8_t iterations;
    volatile bool reading;           ///< read pass of the current phase
    volatile uint32_t bytes_done;    ///< whole run()
    volatile uint32_t bytes_total;
    volatile uint32_t rate_kbps;     ///< current pass
    volatile uint32_t start_ms;
    volatile uint32_t end_ms;        ///< 0 while running
    volatile uint32_t clock_hz;
    volatile uint32_t runs;          ///< run() calls since boot (each one overwrites the PSRAM)
};

const Progress& progress();

/// A test is running or queued: the PSRAM belongs to memtest (the oscilloscope keeps off).
inline bool busy() {
    const Phase p = progress().phase;
    return p != Phase::Idle && p != Phase::Passed && p != Phase::Failed;
}

/// Mark a requested rerun as started (busy() true) before its worker picks it up.
void mark_queued();

enum class RerunResult { Started, Busy, Unavailable };

/**
 * @brief Ask for a rerun of training + full test (front panel, host request). Runs on
 *        the task that ran the boot test; defined in ctl.cc, which owns that task.
 */
RerunResult request_rerun();

/// Duration of the last run() in milliseconds.
extern uint32_t last_duration_ms;

/// Results of the last run().
extern Stats last_stats;

} // namespace memtest

#endif // __MEMTEST_HPP__
