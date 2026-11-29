#ifndef __OSCILLOSCOPE_HPP__
#define __OSCILLOSCOPE_HPP__

#include "board.h"
#include "error.hpp"
#include "mutex.hpp"
#include "scope_capture_core.hpp"
#include <array>
#include <cstdint>
#include <expected>

#if defined(HAL_ADC_MODULE_ENABLED) && defined(HAL_QSPI_MODULE_ENABLED) && \
    defined(HAL_DMA_MODULE_ENABLED) && defined(HAL_TIM_MODULE_ENABLED)
#define OSCILLOSCOPE_SUPPORTED 1

#include "aps6404l.hpp"

/**
 * @brief Long-trace oscilloscope: regular-group ADC scans streamed into PSRAM
 *
 * Data path (no CPU per sample):
 *
 *   sample timer (TIM8) TRGO ──► one regular scan on every ADC used (EXTSEL = T8_TRGO)
 *   ADC regular data ──► the ADC's own DMA (circular, DMA continuous requests) ──► the
 *        ADC's SRAM ring: one frame per tick = the ADC's channels in rank order
 *   SRAM ring half/full events ──► PSRAM writer: bulk QUADSPI DMA transfers
 *        (psram::PSRAMDriver::psram_dma_transfer), chained from its completion interrupt
 *
 * Each ADC is one capture stream (scope::CaptureCore): it delivers exactly one frame per
 * tick, so sample indices are common to all channels. The channels of a stream are stored
 * interleaved (frames) in its SRAM ring and PSRAM region; read() de-interleaves. Up to
 * kScopeMaxChannels channels in total over up to scope::kMaxStreams ADCs. The ADCs used
 * belong to the oscilloscope while it runs (their regular group is reprogrammed at
 * arm()); keep control-loop sampling on another ADC.
 *
 * Capture: a pre-trigger ring per stream in PSRAM. Recording runs until a trigger
 * (software, ADC analog watchdog on a channel, comparator, or external via
 * trigger_from_isr()) and then for post_trigger_samples more; see scope::CaptureCore.
 *
 * CubeMX requirements (validated at configure()/arm(), errors are logged):
 *  - TIM8 (sample timer): TRGO = update.
 *  - Every ADC used: a DMA request linked to it (peripheral to memory, circular,
 *    memory halfword, memory increment). The oscilloscope sets the sequence, the
 *    T8_TRGO trigger, scan and DMA continuous requests itself.
 *  - QUADSPI: DMA request (memory-to-peripheral), interrupt of that DMA channel
 *    enabled, FifoThreshold >= 4, timing valid for the PSRAM (see PSRAMDriver).
 *  - The ADC DMA channels and the QUADSPI DMA channel at the same NVIC priority (their
 *    handlers share state without locking). Trigger interrupts (ADC, COMP EXTI) at the
 *    same or a lower priority. Analog watchdog trigger needs the ADC global interrupt;
 *    comparator trigger needs the COMP EXTI interrupt (rising edge) and the comparator
 *    started.
 *
 * The oscilloscope overrides the weak HAL callbacks HAL_ADC_LevelOutOfWindowCallback
 * and HAL_COMP_TriggerCallback.
 */

constexpr uint32_t kScopeMaxChannels = 8;

enum class ScopeTriggerSource : uint8_t {
    Software = 0,
    AnalogWatchdog = 1,
    Comparator = 2,
    External = 3,
};

struct ScopeChannel {
    ADC_HandleTypeDef* adc = nullptr;
    uint32_t channel = 0;                              // ADC_CHANNEL_x
    uint32_t sampling_time = ADC_SAMPLETIME_6CYCLES_5; // ADC_SAMPLETIME_x
};

struct ScopeTriggerConfig {
    bool software = true;

    // Analog watchdog 1 on one channel: trigger when the sample leaves [low, high]
    bool analog_watchdog = false;
    uint32_t awd_stream = 0;                    // channel index (order of ScopeConfig::channels)
    uint16_t awd_low = 0;
    uint16_t awd_high = 4095;

#if defined(HAL_COMP_MODULE_ENABLED)
    COMP_HandleTypeDef* comparator = nullptr;   // trigger on its EXTI event
#endif

    bool external = false;                      // accept trigger_from_isr(External)
    bool require_full_pretrigger = true;        // ignore triggers until pre samples recorded
};

struct ScopeConfig {
    std::array<ScopeChannel, kScopeMaxChannels> channels{};
    uint32_t num_channels = 0;
    uint32_t sample_rate_hz = 0;
    uint32_t pre_trigger_samples = 0;
    uint32_t post_trigger_samples = 0;
    ScopeTriggerConfig trigger{};
};

struct ScopeCaptureInfo {
    ScopeTriggerSource trigger_source;
    uint32_t num_channels;
    uint32_t sample_rate_hz;   // actual rate (timer quantised)
    uint64_t trigger_index;    // absolute sample index of the trigger
    uint64_t first_index;      // oldest sample available
    uint64_t end_index;        // one past the last sample (trigger + post)
};

class Oscilloscope {
public:
    static constexpr uint32_t kRingSamples = 4096;   // SRAM ring per ADC, halfwords (8 KB)

    Oscilloscope(psram::PSRAMDriver& psram, TIM_HandleTypeDef* sample_timer);
    ~Oscilloscope();
    Oscilloscope(const Oscilloscope&) = delete;
    Oscilloscope& operator=(const Oscilloscope&) = delete;

    /** @brief Validate and store a configuration (not running) */
    std::expected<void, ControllerError> configure(const ScopeConfig& config) noexcept;

    /** @brief Start recording into the pre-trigger ring */
    std::expected<void, ControllerError> arm() noexcept;

    /** @brief Software trigger (if enabled in the configuration) */
    std::expected<void, ControllerError> force_trigger() noexcept;

    /** @brief Abort a running capture */
    std::expected<void, ControllerError> stop() noexcept;

    /**
     * @brief Wait until the capture is complete (or failed) and release the hardware.
     * @return capture info, HAL_TIMEOUT if still running after timeout_ms
     */
    std::expected<ScopeCaptureInfo, ControllerError> wait_done(uint32_t timeout_ms) noexcept;

    scope::State state() const noexcept;

    /** @brief Info of the last completed capture */
    std::expected<ScopeCaptureInfo, ControllerError> info() const noexcept;

    /**
     * @brief Copy samples of a completed capture
     * @param channel  channel index (order of ScopeConfig::channels)
     * @param offset   first sample relative to the trigger (negative = pre-trigger)
     */
    std::expected<void, ControllerError> read(uint32_t channel, int64_t offset, uint16_t* out,
                                              uint32_t count) noexcept;

    /** @brief Trigger from an interrupt (HRTIM fault, user code, ...); ISR safe */
    void trigger_from_isr(ScopeTriggerSource source) noexcept;

    // ---- interrupt glue (called from HAL callbacks) ----
    static Oscilloscope* active() noexcept { return active_; }
    void on_analog_watchdog_isr(ADC_HandleTypeDef* hadc) noexcept;
#if defined(HAL_COMP_MODULE_ENABLED)
    void on_comparator_isr(COMP_HandleTypeDef* hcomp) noexcept;
#endif

private:
    // One ADC: its regular sequence (the channels using it, in order), one DMA, one ring
    struct Stream {
        ADC_HandleTypeDef* adc = nullptr;
        DMA_HandleTypeDef* dma = nullptr;     // the ADC's DMA (adc->DMA_Handle)
        uint32_t width = 0;                   // channels in the sequence = halfwords per frame
        std::array<uint8_t, kScopeMaxChannels> channel_of_rank{};
        volatile uint32_t laps = 0;           // completed passes over the SRAM ring
        uint32_t psram_base = 0;              // byte address of the stream's PSRAM region
    };
    struct ChannelSlot {
        uint8_t stream = 0;                   // index into streams_
        uint8_t rank = 0;                     // 0-based position in that ADC's frame
    };

    psram::PSRAMDriver& psram_;
    TIM_HandleTypeDef* timer_;
    mutable os::mutex mutex_;

    ScopeConfig config_{};
    bool configured_ = false;
    bool hardware_running_ = false;
    uint32_t memtest_runs_at_arm_ = 0;   // memtest::progress().runs when armed (a later test overwrote the capture)
    std::array<Stream, scope::kMaxStreams> streams_{};
    uint32_t num_streams_ = 0;
    std::array<ChannelSlot, kScopeMaxChannels> slots_{};
    uint32_t num_channels_ = 0;
    uint32_t ring_frames_ = 0;                // frames per SRAM ring (all streams)
    uint32_t prescaler_ = 0;
    uint32_t period_ = 0;
    uint32_t actual_rate_hz_ = 0;
    uint32_t region_frames_ = 0;              // frames per PSRAM region (all streams)
    std::array<bool, 5> calibrated_{};        // ADC1..ADC5

    scope::CaptureCore core_;
    volatile bool psram_error_ = false;
    ControllerError last_psram_error_ = ControllerError::HAL_OK;

    static Oscilloscope* active_;
    static uint16_t rings_[scope::kMaxStreams][kRingSamples];
    static constexpr uint32_t kReadBufferHalfwords = 256;
    static uint16_t read_buffer_[kReadBufferHalfwords];   // read(): PSRAM frames to de-interleave

    // configuration helpers
    std::expected<void, ControllerError> plan_timing() noexcept;
    std::expected<void, ControllerError> setup_adcs() noexcept;
    std::expected<void, ControllerError> start_streams() noexcept;
    void start_timer() noexcept;
    void stop_timer() noexcept;
    void release_hardware() noexcept;
    std::expected<ScopeCaptureInfo, ControllerError> make_info() const noexcept;
    ControllerError fault_error() const noexcept;

    // interrupt-side helpers (DMA handlers share one priority, no locking between them)
    uint64_t position(uint32_t stream) const noexcept;
    void on_ring_event_isr(uint32_t stream, bool full) noexcept;
    void stop_production_isr() noexcept;
    void kick_writer_isr() noexcept;
    void fail_isr(scope::Fault fault) noexcept;
    static void dma_half_isr(DMA_HandleTypeDef* hdma);
    static void dma_full_isr(DMA_HandleTypeDef* hdma);
    static void dma_error_isr(DMA_HandleTypeDef* hdma);
    static void burst_done_isr(void* context, std::error_code result);
    int stream_of(const DMA_HandleTypeDef* hdma) const noexcept;
};

#endif // HAL modules
#endif
