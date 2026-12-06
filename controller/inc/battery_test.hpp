#ifndef __BATTERY_TEST_HPP__
#define __BATTERY_TEST_HPP__

#include "charger.hpp"
#include "protocol.pb.h"

#include <atomic>
#include <cstdint>

/**
 * @brief Apparent battery pack resistance from a charge current step (BatteryTestRequest).
 *
 *  1. BASELINE (5 s): the charger must be in fast charge (CC) with IBAT >= 0.1 A. VBAT and
 *     IBAT are averaged, and IBAT must stay stable.
 *  2. RELAX: charging off (EN_CHG = 0). VBAT is sampled about 1 s later (r_fast) and averaged
 *     over the last 2 s of settle_s (r_settled). Input or battery loss, or a charger fault,
 *     aborts the test.
 *  3. Charging back on (also after a failure or a cancel). R = dVBAT / dIBAT.
 *
 * The front panel and hostctl level estimate (battery_soc.hpp) takes r_settled once a test
 * passes. Nothing is stored across a reset.
 *
 * Threads: request_*() and status() from any thread; step() only from the power-service
 * thread, which also does every charger access.
 */
class BatteryTest {
public:
    enum class StartResult : uint8_t { Started, Busy };

    explicit BatteryTest(Charger& charger) noexcept : charger_(charger) {}

    StartResult request_start(uint32_t settle_s) noexcept;
    void request_cancel() noexcept;

    /** @brief Copy the status; false until the first request */
    bool status(BatteryTestStatus& out) const noexcept;

    /** @brief Run the state machine; returns the ms until it wants the next step */
    uint32_t step(uint32_t now_ms) noexcept;

    static constexpr uint32_t kIdleStepMs = 1000;
    static constexpr uint32_t kDefaultSettleS = 30;
    static constexpr uint32_t kMinSettleS = 5;
    static constexpr uint32_t kMaxSettleS = 300;

private:
    enum class Req : uint8_t { None, Start, Cancel };

    struct Sample {
        bool ok = false;
        ChargerStatus st = ChargerStatus_init_zero;
        ChargerMeasurements m = ChargerMeasurements_init_zero;
    };
    Sample read() noexcept;

    void begin(uint32_t now_ms) noexcept;
    void step_baseline(uint32_t now_ms) noexcept;
    void step_relax(uint32_t now_ms) noexcept;
    void finish(uint32_t now_ms) noexcept;
    void fail(BatteryTestError err, uint32_t now_ms) noexcept;
    bool restore_charging() noexcept;
    void publish(uint32_t now_ms) noexcept;

    Charger& charger_;

    // Requests (any thread)
    std::atomic<Req> req_{Req::None};
    std::atomic<uint32_t> req_settle_s_{kDefaultSettleS};
    std::atomic<bool> running_{false};

    // State machine (power-service thread)
    BatteryTestPhase phase_ = BatteryTestPhase_BATTERY_TEST_IDLE;
    uint32_t settle_ms_ = kDefaultSettleS * 1000;
    uint32_t start_ms_ = 0;
    uint32_t off_ms_ = 0;          // charging switched off
    bool charging_off_ = false;    // EN_CHG = 0 written by the test

    uint32_t n_base_ = 0;
    float v_base_sum_ = 0.0f, i_base_sum_ = 0.0f;
    float i_base_min_ = 0.0f, i_base_max_ = 0.0f;
    float v_charging_ = 0.0f, i_charging_ = 0.0f;
    bool have_fast_ = false;
    float v_fast_ = 0.0f, i_fast_ = 0.0f;
    uint32_t fast_ms_ = 0;
    uint32_t n_end_ = 0;
    float v_end_sum_ = 0.0f, i_end_sum_ = 0.0f;
    BatteryTestError error_ = BatteryTestError_BATTERY_TEST_OK;
    float r_fast_ = 0.0f, r_settled_ = 0.0f;
    bool have_result_ = false;

    // Published copy (read by status(), guarded by a critical section)
    bool requested_ = false;
    BatteryTestStatus published_ = BatteryTestStatus_init_zero;
};

#endif
