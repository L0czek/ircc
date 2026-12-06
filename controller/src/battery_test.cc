#include "battery_test.hpp"

#include "FreeRTOS.h"
#include "log.hpp"
#include "task.h"

#include <cmath>

namespace {

constexpr uint32_t kBaselineMs = 5000;
constexpr uint32_t kBaselineStepMs = 200;
constexpr uint32_t kFastMs = 1000;            // r_fast sample after charging stops
constexpr uint32_t kRelaxStepMs = 100;        // until the fast sample
constexpr uint32_t kRelaxSlowStepMs = 500;
constexpr uint32_t kEndWindowMs = 2000;       // r_settled: average over the last 2 s
constexpr float kMinChargeA = 0.10f;
constexpr float kMinStepA = 0.05f;
constexpr float kUnstableFrac = 0.15f;        // IBAT spread allowed in the baseline
constexpr float kUnstableAbsA = 0.03f;

int32_t milli(float v) { return static_cast<int32_t>(std::lround(v * 1000.0f)); }

const char* error_name(BatteryTestError e) {
    switch (e) {
        case BatteryTestError_BATTERY_TEST_NOT_CHARGING: return "not in fast charge (CC) with IBAT >= 0.1 A";
        case BatteryTestError_BATTERY_TEST_INPUT_LOST:   return "input power or battery lost";
        case BatteryTestError_BATTERY_TEST_FAULT:        return "charger fault";
        case BatteryTestError_BATTERY_TEST_UNSTABLE:     return "charge current not stable";
        case BatteryTestError_BATTERY_TEST_CANCELLED:    return "cancelled";
        case BatteryTestError_BATTERY_TEST_I2C:          return "charger access failed";
        case BatteryTestError_BATTERY_TEST_NO_STEP:      return "current step too small";
        default:                                         return "ok";
    }
}

} // namespace

BatteryTest::StartResult BatteryTest::request_start(uint32_t settle_s) noexcept {
    if (running_.load() || req_.load() == Req::Start) {
        return StartResult::Busy;
    }
    settle_s = settle_s == 0 ? kDefaultSettleS : settle_s;
    settle_s = settle_s < kMinSettleS ? kMinSettleS : (settle_s > kMaxSettleS ? kMaxSettleS : settle_s);
    req_settle_s_.store(settle_s);
    req_.store(Req::Start);
    return StartResult::Started;
}

void BatteryTest::request_cancel() noexcept {
    if (running_.load() || req_.load() == Req::Start) {
        req_.store(Req::Cancel);
    }
}

bool BatteryTest::status(BatteryTestStatus& out) const noexcept {
    taskENTER_CRITICAL();
    const bool r = requested_;
    out = published_;
    taskEXIT_CRITICAL();
    return r;
}

BatteryTest::Sample BatteryTest::read() noexcept {
    Sample s;
    s.ok = charger_.get_status(s.st).has_value() && charger_.get_measurements(s.m).has_value();
    return s;
}

uint32_t BatteryTest::step(uint32_t now_ms) noexcept {
    const Req req = req_.exchange(Req::None);
    if (req == Req::Cancel && running_.load()) {
        fail(BatteryTestError_BATTERY_TEST_CANCELLED, now_ms);
        return kIdleStepMs;
    }
    if (req == Req::Start && !running_.load()) {
        begin(now_ms);
    }
    switch (phase_) {
        case BatteryTestPhase_BATTERY_TEST_BASELINE:
            step_baseline(now_ms);
            break;
        case BatteryTestPhase_BATTERY_TEST_RELAX:
            step_relax(now_ms);
            break;
        default:
            return kIdleStepMs;
    }
    if (phase_ == BatteryTestPhase_BATTERY_TEST_BASELINE) {
        return kBaselineStepMs;
    }
    if (phase_ == BatteryTestPhase_BATTERY_TEST_RELAX) {
        return have_fast_ ? kRelaxSlowStepMs : kRelaxStepMs;
    }
    return kIdleStepMs;
}

void BatteryTest::begin(uint32_t now_ms) noexcept {
    running_.store(true);
    phase_ = BatteryTestPhase_BATTERY_TEST_BASELINE;
    settle_ms_ = req_settle_s_.load() * 1000u;
    start_ms_ = now_ms;
    off_ms_ = 0;
    charging_off_ = false;
    n_base_ = 0;
    v_base_sum_ = i_base_sum_ = 0.0f;
    have_fast_ = false;
    n_end_ = 0;
    v_end_sum_ = i_end_sum_ = 0.0f;
    error_ = BatteryTestError_BATTERY_TEST_OK;
    have_result_ = false;
    taskENTER_CRITICAL();
    requested_ = true;
    taskEXIT_CRITICAL();
    os::info("Battery test: started (relax %u s)\n", static_cast<unsigned>(settle_ms_ / 1000u));
    publish(now_ms);
}

void BatteryTest::step_baseline(uint32_t now_ms) noexcept {
    const Sample s = read();
    if (!s.ok) {
        fail(BatteryTestError_BATTERY_TEST_I2C, now_ms);
        return;
    }
    if (s.st.fault_present) {
        fail(BatteryTestError_BATTERY_TEST_FAULT, now_ms);
        return;
    }
    if (!s.st.plugged_in || !s.st.battery_present) {
        fail(BatteryTestError_BATTERY_TEST_INPUT_LOST, now_ms);
        return;
    }
    const float i = s.m.has_ibat_current ? s.m.ibat_current : 0.0f;
    if (!s.st.enabled || s.st.charge_status != ChargeStatus_CHARGE_STATUS_FAST_CHARGE || i < kMinChargeA) {
        fail(BatteryTestError_BATTERY_TEST_NOT_CHARGING, now_ms);
        return;
    }
    if (n_base_ == 0) {
        i_base_min_ = i_base_max_ = i;
    }
    i_base_min_ = i < i_base_min_ ? i : i_base_min_;
    i_base_max_ = i > i_base_max_ ? i : i_base_max_;
    v_base_sum_ += s.m.vbat_voltage;
    i_base_sum_ += i;
    ++n_base_;

    if (now_ms - start_ms_ < kBaselineMs) {
        publish(now_ms);
        return;
    }
    v_charging_ = v_base_sum_ / static_cast<float>(n_base_);
    i_charging_ = i_base_sum_ / static_cast<float>(n_base_);
    if (i_base_max_ - i_base_min_ > kUnstableFrac * i_charging_ + kUnstableAbsA) {
        fail(BatteryTestError_BATTERY_TEST_UNSTABLE, now_ms);
        return;
    }
    // Step: charging off
    charging_off_ = true;   // set first: a failed write may still have reached the chip
    if (!charger_.set_enabled(false)) {
        fail(BatteryTestError_BATTERY_TEST_I2C, now_ms);
        return;
    }
    off_ms_ = now_ms;
    phase_ = BatteryTestPhase_BATTERY_TEST_RELAX;
    publish(now_ms);
}

void BatteryTest::step_relax(uint32_t now_ms) noexcept {
    const Sample s = read();
    if (!s.ok) {
        fail(BatteryTestError_BATTERY_TEST_I2C, now_ms);
        return;
    }
    if (s.st.fault_present) {
        fail(BatteryTestError_BATTERY_TEST_FAULT, now_ms);
        return;
    }
    if (!s.st.plugged_in || !s.st.battery_present) {
        fail(BatteryTestError_BATTERY_TEST_INPUT_LOST, now_ms);
        return;
    }
    const uint32_t t = now_ms - off_ms_;
    const float i = s.m.has_ibat_current ? s.m.ibat_current : 0.0f;
    if (!have_fast_ && t >= kFastMs) {
        have_fast_ = true;
        v_fast_ = s.m.vbat_voltage;
        i_fast_ = i;
        fast_ms_ = t;
    }
    if (t + kEndWindowMs >= settle_ms_) {
        v_end_sum_ += s.m.vbat_voltage;
        i_end_sum_ += i;
        ++n_end_;
    }
    if (t >= settle_ms_ && n_end_ > 0) {
        finish(now_ms);
        return;
    }
    publish(now_ms);
}

void BatteryTest::finish(uint32_t now_ms) noexcept {
    const float v_end = v_end_sum_ / static_cast<float>(n_end_);
    const float i_end = i_end_sum_ / static_cast<float>(n_end_);
    const float di_end = i_charging_ - i_end;
    const float di_fast = i_charging_ - i_fast_;
    if (di_end < kMinStepA || !have_fast_ || di_fast < kMinStepA) {
        fail(BatteryTestError_BATTERY_TEST_NO_STEP, now_ms);
        return;
    }
    v_end_sum_ = v_end;   // kept for publish()
    i_end_sum_ = i_end;
    n_end_ = 1;
    r_fast_ = (v_charging_ - v_fast_) / di_fast;
    r_settled_ = (v_charging_ - v_end) / di_end;
    have_result_ = true;
    if (!restore_charging()) {
        error_ = BatteryTestError_BATTERY_TEST_I2C;
        phase_ = BatteryTestPhase_BATTERY_TEST_FAILED;
        os::error("Battery test: could not switch charging back on\n");
    } else {
        phase_ = BatteryTestPhase_BATTERY_TEST_DONE;
    }
    os::info("Battery test: %d mV %d mA charging, %d mV after %u ms, %d mV %d mA after %u s: "
             "R fast %d mOhm, settled %d mOhm\n",
             static_cast<int>(milli(v_charging_)), static_cast<int>(milli(i_charging_)),
             static_cast<int>(milli(v_fast_)), static_cast<unsigned>(fast_ms_), static_cast<int>(milli(v_end)),
             static_cast<int>(milli(i_end)), static_cast<unsigned>(settle_ms_ / 1000u),
             static_cast<int>(milli(r_fast_)), static_cast<int>(milli(r_settled_)));
    publish(now_ms);
    running_.store(false);
}

void BatteryTest::fail(BatteryTestError err, uint32_t now_ms) noexcept {
    error_ = err;
    phase_ = BatteryTestPhase_BATTERY_TEST_FAILED;
    const bool restored = restore_charging();
    os::warn("Battery test failed: %s%s\n", error_name(err), restored ? "" : " (charging NOT switched back on)");
    publish(now_ms);
    running_.store(false);
}

bool BatteryTest::restore_charging() noexcept {
    if (!charging_off_) {
        return true;
    }
    // One retry: the bus transaction already retries once after a bus fault
    if (charger_.set_enabled(true) || charger_.set_enabled(true)) {
        charging_off_ = false;
        return true;
    }
    return false;
}

void BatteryTest::publish(uint32_t now_ms) noexcept {
    BatteryTestStatus p = BatteryTestStatus_init_zero;
    p.phase = phase_;
    p.elapsed_ms = now_ms - start_ms_;
    p.total_ms = kBaselineMs + settle_ms_;
    p.has_error = phase_ == BatteryTestPhase_BATTERY_TEST_FAILED;
    p.error = error_;
    if (n_base_ > 0) {
        p.has_vbat_charging = p.has_ibat_charging = true;
        const bool averaged = phase_ != BatteryTestPhase_BATTERY_TEST_BASELINE;
        p.vbat_charging = averaged ? v_charging_ : v_base_sum_ / static_cast<float>(n_base_);
        p.ibat_charging = averaged ? i_charging_ : i_base_sum_ / static_cast<float>(n_base_);
    }
    if (have_fast_) {
        p.has_vbat_fast = p.has_fast_ms = true;
        p.vbat_fast = v_fast_;
        p.fast_ms = fast_ms_;
    }
    if (have_result_) {
        p.has_vbat_settled = p.has_ibat_settled = p.has_r_fast = p.has_r_settled = true;
        p.vbat_settled = v_end_sum_;
        p.ibat_settled = i_end_sum_;
        p.r_fast = r_fast_;
        p.r_settled = r_settled_;
    }
    taskENTER_CRITICAL();
    published_ = p;
    taskEXIT_CRITICAL();
}
