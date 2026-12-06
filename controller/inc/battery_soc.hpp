#ifndef __BATTERY_SOC_HPP__
#define __BATTERY_SOC_HPP__

#include "protocol.pb.h"

#include <cmath>
#include <cstdint>

/**
 * @brief Battery level estimate for the displays (front panel and hostctl), from the BQ25792
 *        readings in SystemStatus. The charger has no fuel gauge, so this is an estimate.
 *
 * - Open-circuit voltage: VBAT - IBAT x pack resistance (IBAT + = charging). This removes the
 *   jump when a charger is plugged in or a load starts. The result goes through a resting
 *   Li-ion curve per cell; the cell count comes from VREG / 4.2 V.
 * - Taper (CV) and top-off: progress comes from the falling charge current. It maps
 *   ICHG..ITERM onto cv_start_percent..100 and reaches 100 % when the charger reports DONE.
 *   Before the taper phase, charging is capped just below cv_start_percent.
 * - Smoothing: first-order filter (tau_s). The level only rises while charging and only
 *   falls while discharging. Large steps are taken at once: the first sample, a new battery,
 *   or DONE.
 *
 * The pack values default to the macros below; override them with -D, or at run time
 * with Estimator::set_model(). A passed battery resistance test (SystemStatus.battery_test,
 * controller/src/battery_test.cc) replaces the pack resistance with its r_settled.
 */

/** Ohm, whole pack (cells + wiring + sense resistor); look up / measure for the real pack */
#ifndef BATTERY_PACK_RESISTANCE_OHM
#define BATTERY_PACK_RESISTANCE_OHM 0.15f
#endif

/** A, charge termination current: BQ25792 ITERM (REG09). Firmware keeps the default, 200 mA */
#ifndef BATTERY_TERMINATION_CURRENT_A
#define BATTERY_TERMINATION_CURRENT_A 0.20f
#endif

/** %, level at which the charger enters the taper (CV) phase */
#ifndef BATTERY_CV_START_PERCENT
#define BATTERY_CV_START_PERCENT 80.0f
#endif

namespace battery {

struct Model {
    float pack_resistance_ohm = BATTERY_PACK_RESISTANCE_OHM;
    float termination_current_a = BATTERY_TERMINATION_CURRENT_A;
    float cv_start_percent = BATTERY_CV_START_PERCENT;
    float tau_s = 20.0f;              // smoothing time constant
    float idle_current_a = 0.05f;     // |IBAT| below this is neither charging nor discharging
};

enum class Flow : uint8_t {
    Unknown,       // no charger readings
    Absent,        // no battery
    Idle,          // not charging, |IBAT| small
    Charging,      // trickle / pre / fast (CC)
    Taper,         // taper (CV) / top-off
    Full,          // charge done
    Discharging,   // IBAT < -idle_current_a
};

struct State {
    Flow flow = Flow::Unknown;
    float percent = 0.0f;       // smoothed, 0..100 (valid for Idle..Discharging)
    float raw_percent = 0.0f;   // this sample, unsmoothed
    float ocv_cell_v = 0.0f;    // estimated open-circuit voltage per cell
    float ibat_a = 0.0f;        // + charging, - discharging
    int cells = 1;

    bool valid() const noexcept { return flow != Flow::Unknown && flow != Flow::Absent; }
    bool charging() const noexcept { return flow == Flow::Charging || flow == Flow::Taper; }
};

/** @brief Cells from the charge voltage limit (VREG / 4.2 V), 1..6; 1 without a config */
inline int cells(const SystemStatus& s) noexcept {
    if (!s.has_charger_config) {
        return 1;
    }
    const int n = static_cast<int>(std::lround(s.charger_config.charge_voltage_limit / 4.2f));
    return n < 1 ? 1 : (n > 6 ? 6 : n);
}

/** @brief Resting Li-ion curve: open-circuit cell voltage -> 0..100 % */
inline float percent_from_ocv(float cell_v) noexcept {
    static constexpr float kCurve[][2] = {
        {3.30f, 0}, {3.50f, 5}, {3.60f, 10}, {3.70f, 25}, {3.80f, 45},
        {3.90f, 62}, {4.00f, 78}, {4.10f, 91}, {4.18f, 100},
    };
    constexpr size_t kN = sizeof(kCurve) / sizeof(kCurve[0]);
    if (!(cell_v > kCurve[0][0])) {   // NaN too
        return 0.0f;
    }
    for (size_t i = 1; i < kN; ++i) {
        if (cell_v < kCurve[i][0]) {
            const float t = (cell_v - kCurve[i - 1][0]) / (kCurve[i][0] - kCurve[i - 1][0]);
            return kCurve[i - 1][1] + t * (kCurve[i][1] - kCurve[i - 1][1]);
        }
    }
    return 100.0f;
}

inline float clamp_percent(float p) noexcept { return p < 0.0f ? 0.0f : (p > 100.0f ? 100.0f : p); }

/** @brief One unsmoothed estimate (State::percent = raw_percent) */
inline State estimate(const SystemStatus& s, const Model& m) noexcept {
    State st;
    if (!s.has_charger_measurements) {
        return st;
    }
    if (s.has_charger && !s.charger.battery_present) {
        st.flow = Flow::Absent;
        return st;
    }
    const auto& meas = s.charger_measurements;
    st.cells = cells(s);
    st.ibat_a = meas.has_ibat_current ? meas.ibat_current : 0.0f;
    st.ocv_cell_v = (meas.vbat_voltage - st.ibat_a * m.pack_resistance_ohm) / static_cast<float>(st.cells);
    const float by_voltage = percent_from_ocv(st.ocv_cell_v);

    const ChargeStatus phase = s.has_charger ? s.charger.charge_status : ChargeStatus_CHARGE_STATUS_NOT_CHARGING;
    const float cv = m.cv_start_percent;
    float p = by_voltage;
    switch (phase) {
        case ChargeStatus_CHARGE_STATUS_TRICKLE_CHARGE:
        case ChargeStatus_CHARGE_STATUS_PRECHARGE:
        case ChargeStatus_CHARGE_STATUS_FAST_CHARGE:
            st.flow = Flow::Charging;
            p = by_voltage < cv - 1.0f ? by_voltage : cv - 1.0f;
            break;
        case ChargeStatus_CHARGE_STATUS_TAPER_CHARGE:
        case ChargeStatus_CHARGE_STATUS_TOP_OFF: {
            st.flow = Flow::Taper;
            const float ichg = s.has_charger_config ? s.charger_config.charge_current_limit : 0.0f;
            const float span = ichg - m.termination_current_a;
            if (span > 0.05f && meas.has_ibat_current) {
                float t = (ichg - st.ibat_a) / span;
                t = t < 0.0f ? 0.0f : (t > 1.0f ? 1.0f : t);
                p = cv + t * (100.0f - cv);
            } else {
                p = by_voltage > cv ? by_voltage : cv;   // ICHG too close to ITERM to track
            }
            p = p < 99.0f ? p : 99.0f;   // 100 only on DONE
            break;
        }
        case ChargeStatus_CHARGE_STATUS_CHARGE_DONE:
            st.flow = Flow::Full;
            p = 100.0f;
            break;
        case ChargeStatus_CHARGE_STATUS_NOT_CHARGING:
        default:
            st.flow = st.ibat_a < -m.idle_current_a ? Flow::Discharging : Flow::Idle;
            break;
    }
    st.raw_percent = clamp_percent(p);
    st.percent = st.raw_percent;
    return st;
}

/** @brief Smoothed estimate; call with every new status (or on every frame) */
class Estimator {
public:
    explicit Estimator(const Model& m = {}) noexcept : model_(m) {}

    void set_model(const Model& m) noexcept { model_ = m; }
    const Model& model() const noexcept { return model_; }

    const State& update(const SystemStatus& s, uint32_t now_ms) noexcept {
        adopt_measured_resistance(s);
        State st = estimate(s, model_);
        if (!st.valid()) {
            have_ = false;
            state_ = st;
            return state_;
        }
        const float raw = st.raw_percent;
        if (!have_ || st.flow == Flow::Full || std::fabs(raw - level_) > 25.0f) {
            level_ = raw;
        } else {
            const float dt = static_cast<float>(now_ms - last_ms_) / 1000.0f;
            const float a = dt <= 0.0f ? 0.0f : (dt >= model_.tau_s ? 1.0f : dt / model_.tau_s);
            const float next = level_ + a * (raw - level_);
            if (st.charging()) {
                level_ = next > level_ ? next : level_;
            } else if (st.flow == Flow::Discharging) {
                level_ = next < level_ ? next : level_;
            } else {
                level_ = next;
            }
        }
        have_ = true;
        last_ms_ = now_ms;
        st.percent = clamp_percent(level_);
        state_ = st;
        return state_;
    }

    const State& state() const noexcept { return state_; }

    /** @brief true once the pack resistance came from a battery resistance test */
    bool resistance_measured() const noexcept { return measured_; }

private:
    void adopt_measured_resistance(const SystemStatus& s) noexcept {
        if (!s.has_battery_test) {
            return;
        }
        const BatteryTestStatus& t = s.battery_test;
        if (t.phase == BatteryTestPhase_BATTERY_TEST_DONE && t.has_r_settled && t.r_settled > 0.001f &&
            t.r_settled < 5.0f) {
            model_.pack_resistance_ohm = t.r_settled;
            measured_ = true;
        }
    }

    Model model_;
    State state_;
    bool have_ = false;
    bool measured_ = false;
    float level_ = 0.0f;
    uint32_t last_ms_ = 0;
};

} // namespace battery

#endif
