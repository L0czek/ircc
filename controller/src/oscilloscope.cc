#include "oscilloscope.hpp"

#if defined(OSCILLOSCOPE_SUPPORTED)

#include "board_timer.hpp"
#include "log.hpp"
#include <algorithm>
#include <cstring>
#include <mutex>

#include "memtest.hpp"

namespace {

constexpr uint32_t kRing = Oscilloscope::kRingSamples;
constexpr uint32_t kRegionAlignBytes = 2048;   // PSRAM page in dual-flash bus space
constexpr uint32_t kBurstTargetBytes = 512;    // PSRAM write per ring burst (the driver splits it for tCEM)
constexpr uint32_t kAdcTriggerLatencyHalfCycles = 2 * 8;   // trigger sync + margin, in ADC half cycles

// Masks interrupts for a short critical section shared with the capture ISRs.
class IrqLock {
public:
    IrqLock() : primask_(__get_PRIMASK()) { __disable_irq(); }
    ~IrqLock() { __set_PRIMASK(primask_); }
    IrqLock(const IrqLock&) = delete;
    IrqLock& operator=(const IrqLock&) = delete;
private:
    uint32_t primask_;
};

uint32_t adc_clock_hz(const ADC_HandleTypeDef* hadc) {
    switch (hadc->Init.ClockPrescaler) {
        case ADC_CLOCK_SYNC_PCLK_DIV1: return HAL_RCC_GetHCLKFreq();
        case ADC_CLOCK_SYNC_PCLK_DIV2: return HAL_RCC_GetHCLKFreq() / 2u;
        case ADC_CLOCK_SYNC_PCLK_DIV4: return HAL_RCC_GetHCLKFreq() / 4u;
        default: break;
    }
    const bool adc12 = hadc->Instance == ADC1 || hadc->Instance == ADC2;
    const uint32_t kernel = HAL_RCCEx_GetPeriphCLKFreq(adc12 ? RCC_PERIPHCLK_ADC12 : RCC_PERIPHCLK_ADC345);
    static constexpr struct { uint32_t prescaler; uint32_t div; } kAsync[] = {
        {ADC_CLOCK_ASYNC_DIV1, 1},   {ADC_CLOCK_ASYNC_DIV2, 2},     {ADC_CLOCK_ASYNC_DIV4, 4},
        {ADC_CLOCK_ASYNC_DIV6, 6},   {ADC_CLOCK_ASYNC_DIV8, 8},     {ADC_CLOCK_ASYNC_DIV10, 10},
        {ADC_CLOCK_ASYNC_DIV12, 12}, {ADC_CLOCK_ASYNC_DIV16, 16},   {ADC_CLOCK_ASYNC_DIV32, 32},
        {ADC_CLOCK_ASYNC_DIV64, 64}, {ADC_CLOCK_ASYNC_DIV128, 128}, {ADC_CLOCK_ASYNC_DIV256, 256},
    };
    for (const auto& e : kAsync) {
        if (e.prescaler == hadc->Init.ClockPrescaler) {
            return kernel / e.div;
        }
    }
    return 0;
}

// Sampling time in ADC half cycles (0 = unknown)
uint32_t sampling_half_cycles(uint32_t sampling_time) {
    switch (sampling_time) {
        case ADC_SAMPLETIME_2CYCLES_5:   return 5;
        case ADC_SAMPLETIME_6CYCLES_5:   return 13;
        case ADC_SAMPLETIME_12CYCLES_5:  return 25;
        case ADC_SAMPLETIME_24CYCLES_5:  return 49;
        case ADC_SAMPLETIME_47CYCLES_5:  return 95;
        case ADC_SAMPLETIME_92CYCLES_5:  return 185;
        case ADC_SAMPLETIME_247CYCLES_5: return 495;
        case ADC_SAMPLETIME_640CYCLES_5: return 1281;
        default:                         return 0;
    }
}

// Successive-approximation time in ADC half cycles for the configured resolution
uint32_t conversion_half_cycles(const ADC_HandleTypeDef* hadc) {
    switch (hadc->Init.Resolution) {
        case ADC_RESOLUTION_10B: return 21;
        case ADC_RESOLUTION_8B:  return 17;
        case ADC_RESOLUTION_6B:  return 13;
        case ADC_RESOLUTION_12B:
        default:                 return 25;
    }
}

int adc_index(const ADC_HandleTypeDef* hadc) {
    const ADC_TypeDef* i = hadc->Instance;
    if (i == ADC1) return 0;
    if (i == ADC2) return 1;
    if (i == ADC3) return 2;
#if defined(ADC4)
    if (i == ADC4) return 3;
#endif
#if defined(ADC5)
    if (i == ADC5) return 4;
#endif
    return -1;
}

constexpr uint32_t kRegularRanks[kScopeMaxChannels] = {
    ADC_REGULAR_RANK_1, ADC_REGULAR_RANK_2, ADC_REGULAR_RANK_3, ADC_REGULAR_RANK_4,
    ADC_REGULAR_RANK_5, ADC_REGULAR_RANK_6, ADC_REGULAR_RANK_7, ADC_REGULAR_RANK_8,
};

// The ADC's DMA as the oscilloscope needs it: circular, halfword into an incrementing buffer
bool dma_fits(const DMA_HandleTypeDef* dma) {
    return dma && dma->Instance && dma->Init.Direction == DMA_PERIPH_TO_MEMORY && dma->Init.Mode == DMA_CIRCULAR &&
           dma->Init.MemDataAlignment == DMA_MDATAALIGN_HALFWORD && dma->Init.MemInc == DMA_MINC_ENABLE &&
           dma->Init.PeriphInc == DMA_PINC_DISABLE;
}

} // namespace

Oscilloscope* Oscilloscope::active_ = nullptr;
alignas(4) uint16_t Oscilloscope::rings_[scope::kMaxStreams][Oscilloscope::kRingSamples];
alignas(4) uint16_t Oscilloscope::read_buffer_[Oscilloscope::kReadBufferHalfwords];

Oscilloscope::Oscilloscope(psram::PSRAMDriver& psram, TIM_HandleTypeDef* sample_timer)
    : psram_(psram), timer_(sample_timer), mutex_(nullptr)
{
}

Oscilloscope::~Oscilloscope() {
    (void)stop();
}

// =============================================================================
// Configuration
// =============================================================================

std::expected<void, ControllerError> Oscilloscope::configure(const ScopeConfig& config) noexcept {
    std::lock_guard lock(mutex_);
    if (hardware_running_) {
        return std::unexpected(ControllerError::HAL_BUSY);
    }
    configured_ = false;

    if (!timer_ || timer_->Instance != TIM8) {
        // The regular trigger (EXTSEL = T8_TRGO) is tied to TIM8.
        os::error("Oscilloscope: sample timer must be TIM8\n");
        return std::unexpected(ControllerError::OscilloscopeNotConfigured);
    }
    if (config.num_channels == 0 || config.num_channels > kScopeMaxChannels || config.sample_rate_hz == 0) {
        os::error("Oscilloscope: need 1..%u channels and a sample rate\n", static_cast<unsigned>(kScopeMaxChannels));
        return std::unexpected(ControllerError::OscilloscopeInvalidChannel);
    }
    if (config.trigger.analog_watchdog && config.trigger.awd_stream >= config.num_channels) {
        return std::unexpected(ControllerError::OscilloscopeInvalidChannel);
    }
    if (!psram_.psram_is_initialized() || memtest::busy()) {
        os::error("Oscilloscope: PSRAM not initialised or under test\n");
        return std::unexpected(ControllerError::PSRAM_NotInitialized);
    }

    // Streams: one per ADC, its channels in request order (= rank order of the scan).
    num_streams_ = 0;
    for (uint32_t c = 0; c < config.num_channels; ++c) {
        const ScopeChannel& ch = config.channels[c];
        if (!ch.adc || adc_index(ch.adc) < 0 || sampling_half_cycles(ch.sampling_time) == 0) {
            os::error("Oscilloscope: channel %u: invalid ADC or sampling time\n", static_cast<unsigned>(c));
            return std::unexpected(ControllerError::OscilloscopeInvalidChannel);
        }
        uint32_t s = 0;
        while (s < num_streams_ && streams_[s].adc != ch.adc) {
            ++s;
        }
        if (s == num_streams_) {
            if (num_streams_ == scope::kMaxStreams) {
                os::error("Oscilloscope: more than %u ADCs\n", static_cast<unsigned>(scope::kMaxStreams));
                return std::unexpected(ControllerError::OscilloscopeInvalidChannel);
            }
            if (!dma_fits(ch.adc->DMA_Handle)) {
                os::error("Oscilloscope: ADC%d needs its DMA request in CubeMX (periph->mem, circular, "
                          "memory halfword, memory increment)\n", adc_index(ch.adc) + 1);
                return std::unexpected(ControllerError::OscilloscopeNotConfigured);
            }
            Stream& st = streams_[s];
            st = Stream{};
            st.adc = ch.adc;
            st.dma = ch.adc->DMA_Handle;
            ++num_streams_;
        }
        Stream& st = streams_[s];
        for (uint32_t r = 0; r < st.width; ++r) {
            if (config.channels[st.channel_of_rank[r]].channel == ch.channel) {
                os::error("Oscilloscope: channel %u repeats an input of ADC%d\n", static_cast<unsigned>(c),
                          adc_index(ch.adc) + 1);
                return std::unexpected(ControllerError::OscilloscopeInvalidChannel);
            }
        }
        st.channel_of_rank[st.width] = static_cast<uint8_t>(c);
        slots_[c] = ChannelSlot{static_cast<uint8_t>(s), static_cast<uint8_t>(st.width)};
        ++st.width;
    }
    num_channels_ = config.num_channels;
    config_ = config;

    auto r = plan_timing();
    if (!r) {
        return r;
    }

    // Common frame counts for all streams (each stream gets one frame per tick).
    uint32_t max_width = 0;
    for (uint32_t s = 0; s < num_streams_; ++s) {
        max_width = std::max(max_width, streams_[s].width);
    }
    // Burst: even number of frames (the core needs even bursts; 2 frames = 4-byte multiple).
    uint32_t burst_frames = (kBurstTargetBytes / (2u * max_width)) & ~1u;
    burst_frames = std::max<uint32_t>(burst_frames, 2u);
    ring_frames_ = (kRing / max_width) / (2u * burst_frames) * (2u * burst_frames);
    if (ring_frames_ == 0) {
        return std::unexpected(ControllerError::OscilloscopeNotConfigured);
    }
    const uint32_t region_bytes =
        static_cast<uint32_t>(psram_.psram_get_size() / num_streams_) / kRegionAlignBytes * kRegionAlignBytes;
    region_frames_ = region_bytes / (2u * max_width) / burst_frames * burst_frames;
    for (uint32_t s = 0; s < num_streams_; ++s) {
        streams_[s].psram_base = s * region_bytes;
    }

    scope::CoreConfig core{};
    core.num_streams = num_streams_;
    core.ring_samples = ring_frames_;
    core.burst_samples = burst_frames;
    core.region_samples = region_frames_;
    core.pre_samples = config.pre_trigger_samples;
    core.post_samples = config.post_trigger_samples;
    core.require_full_pretrigger = config.trigger.require_full_pretrigger;
    if (!core_.configure(core)) {
        os::error("Oscilloscope: pre (%lu) + post (%lu) + %lu exceeds %lu samples per channel\n",
                  static_cast<unsigned long>(config.pre_trigger_samples),
                  static_cast<unsigned long>(config.post_trigger_samples), static_cast<unsigned long>(ring_frames_),
                  static_cast<unsigned long>(region_frames_));
        return std::unexpected(ControllerError::OscilloscopeBufferOverflow);
    }

    configured_ = true;
    return {};
}

std::expected<void, ControllerError> Oscilloscope::plan_timing() noexcept {
    const uint32_t f_tim = board_timer::clock_hz(timer_->Instance);
    const uint64_t ticks = (static_cast<uint64_t>(f_tim) + config_.sample_rate_hz / 2u) / config_.sample_rate_hz;
    if (ticks < 4) {
        return std::unexpected(ControllerError::OscilloscopeNotConfigured);
    }
    prescaler_ = static_cast<uint32_t>((ticks - 1u) / 65536u);
    const uint32_t f_cnt = f_tim / (prescaler_ + 1u);
    period_ = static_cast<uint32_t>((static_cast<uint64_t>(f_cnt) + config_.sample_rate_hz / 2u) /
                                    config_.sample_rate_hz) - 1u;
    actual_rate_hz_ = f_cnt / (period_ + 1u);

    // A whole scan (all ranks of the ADC) must end before the next trigger.
    for (uint32_t s = 0; s < num_streams_; ++s) {
        const Stream& st = streams_[s];
        const uint32_t f_adc = adc_clock_hz(st.adc);
        if (f_adc == 0) {
            return std::unexpected(ControllerError::OscilloscopeNotConfigured);
        }
        uint64_t half_cycles = kAdcTriggerLatencyHalfCycles;
        for (uint32_t r = 0; r < st.width; ++r) {
            half_cycles += sampling_half_cycles(config_.channels[st.channel_of_rank[r]].sampling_time) +
                           conversion_half_cycles(st.adc);
        }
        const uint64_t need = (half_cycles * f_cnt + 2ull * f_adc - 1u) / (2ull * f_adc);
        if (need + 1u >= period_) {
            os::error("Oscilloscope: %lu Hz too fast for the %lu channel(s) on ADC%d (scan needs %llu of %lu "
                      "timer ticks)\n", static_cast<unsigned long>(config_.sample_rate_hz),
                      static_cast<unsigned long>(st.width), adc_index(st.adc) + 1,
                      static_cast<unsigned long long>(need + 1u), static_cast<unsigned long>(period_));
            return std::unexpected(ControllerError::OscilloscopeNotConfigured);
        }
    }
    return {};
}

// =============================================================================
// Run control
// =============================================================================

std::expected<void, ControllerError> Oscilloscope::setup_adcs() noexcept {
    for (uint32_t s = 0; s < num_streams_; ++s) {
        Stream& st = streams_[s];
        ADC_HandleTypeDef* adc = st.adc;
        if (HAL_ADC_GetState(adc) & HAL_ADC_STATE_REG_BUSY) {
            (void)HAL_ADC_Stop_DMA(adc);
        }
        const int a = adc_index(adc);
        if (!calibrated_[a] && (adc->Instance->CR & ADC_CR_ADEN) == 0) {
            if (HAL_ADCEx_Calibration_Start(adc, ADC_SINGLE_ENDED) == HAL_OK) {
                calibrated_[a] = true;
            }
        }

        // Regular group: the stream's channels as one scan per T8_TRGO, every result to the DMA.
        adc->Init.ScanConvMode = st.width > 1 ? ADC_SCAN_ENABLE : ADC_SCAN_DISABLE;
        adc->Init.NbrOfConversion = st.width;
        adc->Init.ContinuousConvMode = DISABLE;
        adc->Init.DiscontinuousConvMode = DISABLE;
        adc->Init.ExternalTrigConv = ADC_EXTERNALTRIG_T8_TRGO;
        adc->Init.ExternalTrigConvEdge = ADC_EXTERNALTRIGCONVEDGE_RISING;
        adc->Init.DMAContinuousRequests = ENABLE;
        adc->Init.Overrun = ADC_OVR_DATA_OVERWRITTEN;
        HAL_StatusTypeDef init = HAL_ADC_Init(adc);
        if (init != HAL_OK) {
            os::error("Oscilloscope: ADC%d init failed (%d)\n", a + 1, static_cast<int>(init));
            return std::unexpected(from_hal_status(init));
        }
        for (uint32_t r = 0; r < st.width; ++r) {
            const ScopeChannel& ch = config_.channels[st.channel_of_rank[r]];
            ADC_ChannelConfTypeDef cc = {};
            cc.Channel = ch.channel;
            cc.Rank = kRegularRanks[r];
            cc.SamplingTime = ch.sampling_time;
            cc.SingleDiff = ADC_SINGLE_ENDED;
            cc.OffsetNumber = ADC_OFFSET_NONE;
            cc.Offset = 0;
            HAL_StatusTypeDef cs = HAL_ADC_ConfigChannel(adc, &cc);
            if (cs != HAL_OK) {
                os::error("Oscilloscope: ADC%d rank %lu config failed (%d)\n", a + 1,
                          static_cast<unsigned long>(r + 1u), static_cast<int>(cs));
                return std::unexpected(from_hal_status(cs));
            }
        }

        if (config_.trigger.analog_watchdog && slots_[config_.trigger.awd_stream].stream == s) {
            ADC_AnalogWDGConfTypeDef awd = {};
            awd.WatchdogNumber = ADC_ANALOGWATCHDOG_1;
            awd.WatchdogMode = ADC_ANALOGWATCHDOG_SINGLE_REG;
            awd.Channel = config_.channels[config_.trigger.awd_stream].channel;
            awd.ITMode = DISABLE;   // enabled once the pre-trigger holdoff has passed
            awd.HighThreshold = config_.trigger.awd_high;
            awd.LowThreshold = config_.trigger.awd_low;
            awd.FilteringConfig = ADC_AWD_FILTERING_NONE;
            HAL_StatusTypeDef awd_st = HAL_ADC_AnalogWDGConfig(adc, &awd);
            if (awd_st != HAL_OK) {
                return std::unexpected(from_hal_status(awd_st));
            }
            __HAL_ADC_CLEAR_FLAG(adc, ADC_FLAG_AWD1);
        }
    }
    return {};
}

// Enable each ADC with its DMA running into the ring; conversions wait for T8_TRGO.
std::expected<void, ControllerError> Oscilloscope::start_streams() noexcept {
    for (uint32_t s = 0; s < num_streams_; ++s) {
        Stream& st = streams_[s];
        st.laps = 0;
        HAL_StatusTypeDef r = HAL_ADC_Start_DMA(st.adc, reinterpret_cast<uint32_t*>(&rings_[s][0]),
                                                ring_frames_ * st.width);
        if (r != HAL_OK) {
            os::error("Oscilloscope: ADC%d DMA start failed (%d)\n", adc_index(st.adc) + 1, static_cast<int>(r));
            return std::unexpected(ControllerError::OscilloscopeDMAError);
        }
        // HAL_ADC_Start_DMA set its own callbacks; the timer is stopped, so no event yet.
        st.dma->XferHalfCpltCallback = &Oscilloscope::dma_half_isr;
        st.dma->XferCpltCallback = &Oscilloscope::dma_full_isr;
        st.dma->XferErrorCallback = &Oscilloscope::dma_error_isr;
        st.dma->XferAbortCallback = nullptr;
        // Overrun is expected to be impossible with the DMA reading every result; the ADC
        // interrupt is not ours (and may be off in NVIC).
        __HAL_ADC_DISABLE_IT(st.adc, ADC_IT_OVR);
    }
    return {};
}

void Oscilloscope::start_timer() noexcept {
    TIM_TypeDef* t = timer_->Instance;
    t->CR1 &= ~TIM_CR1_CEN;
    t->DIER &= ~(TIM_DIER_CC1DE | TIM_DIER_CC2DE | TIM_DIER_CC3DE | TIM_DIER_CC4DE | TIM_DIER_UDE);
    t->PSC = prescaler_;
    t->ARR = period_;
    t->CR2 = (t->CR2 & ~TIM_CR2_MMS) | TIM_TRGO_UPDATE;   // TRGO on update -> regular trigger
    t->CNT = 0;
    // UG loads PSC/ARR and raises TRGO: scan 0 starts now, then one scan per period.
    t->EGR = TIM_EGR_UG;
    t->SR = 0;
    t->CR1 |= TIM_CR1_CEN;
}

void Oscilloscope::stop_timer() noexcept {
    TIM_TypeDef* t = timer_->Instance;
    t->CR1 &= ~TIM_CR1_CEN;
    __DSB();
}

std::expected<void, ControllerError> Oscilloscope::arm() noexcept {
    std::lock_guard lock(mutex_);
    if (!configured_) {
        return std::unexpected(ControllerError::OscilloscopeNotConfigured);
    }
    if (hardware_running_) {
        return std::unexpected(ControllerError::HAL_BUSY);
    }
    if (active_ && active_ != this) {
        return std::unexpected(ControllerError::HAL_BUSY);
    }
    if (memtest::busy()) {
        return std::unexpected(ControllerError::PSRAM_NotInitialized);
    }
    memtest_runs_at_arm_ = memtest::progress().runs;

    stop_timer();
    auto adcs = setup_adcs();
    if (!adcs) {
        return adcs;
    }

    auto psram_dma = psram_.psram_dma_begin(&Oscilloscope::burst_done_isr, this);
    if (!psram_dma) {
        os::error("Oscilloscope: PSRAM DMA unavailable: %s\n", psram_dma.error().message().c_str());
        return std::unexpected(from_psram_error(psram_dma.error()));
    }
    last_psram_error_ = ControllerError::HAL_OK;
    active_ = this;

    auto fail_arm = [&](ControllerError e) -> std::expected<void, ControllerError> {
        release_hardware();
        return std::unexpected(e);
    };

    {
        IrqLock irq;
        core_.arm();
        hardware_running_ = true;
    }
    auto streams = start_streams();
    if (!streams) {
        return fail_arm(streams.error());
    }
    if (config_.trigger.analog_watchdog &&
        (!config_.trigger.require_full_pretrigger || config_.pre_trigger_samples == 0)) {
        __HAL_ADC_ENABLE_IT(streams_[slots_[config_.trigger.awd_stream].stream].adc, ADC_IT_AWD1);
    }
    start_timer();
    return {};
}

std::expected<void, ControllerError> Oscilloscope::force_trigger() noexcept {
    if (!config_.trigger.software) {
        return std::unexpected(ControllerError::OscilloscopeNotConfigured);
    }
    if (!hardware_running_ || core_.state() != scope::State::PreTrigger) {
        return std::unexpected(ControllerError::OscilloscopeNotConfigured);
    }
    trigger_from_isr(ScopeTriggerSource::Software);
    if (core_.state() == scope::State::PreTrigger) {
        return std::unexpected(ControllerError::OscilloscopeBufferEmpty);   // holdoff: pre-trigger not filled yet
    }
    return {};
}

std::expected<void, ControllerError> Oscilloscope::stop() noexcept {
    std::lock_guard lock(mutex_);
    if (!hardware_running_) {
        return {};
    }
    {
        IrqLock irq;
        stop_timer();
        core_.abort();
    }
    release_hardware();
    return {};
}

void Oscilloscope::release_hardware() noexcept {
    {
        IrqLock irq;
        stop_timer();
        hardware_running_ = false;
        for (uint32_t s = 0; s < num_streams_; ++s) {
            Stream& st = streams_[s];
            if (st.dma) {
                st.dma->XferHalfCpltCallback = nullptr;
                st.dma->XferCpltCallback = nullptr;
                st.dma->XferErrorCallback = nullptr;
            }
        }
        (void)psram_.psram_dma_end();
        if (active_ == this) {
            active_ = nullptr;
        }
    }
    // ADC stop polls with HAL_GetTick timeouts: outside the critical section.
    for (uint32_t s = 0; s < num_streams_; ++s) {
        ADC_HandleTypeDef* adc = streams_[s].adc;
        __HAL_ADC_DISABLE_IT(adc, ADC_IT_AWD1);
        (void)HAL_ADC_Stop_DMA(adc);   // stops the scan, aborts the DMA, disables the ADC
    }
}

scope::State Oscilloscope::state() const noexcept {
    return core_.state();
}

ControllerError Oscilloscope::fault_error() const noexcept {
    switch (core_.fault()) {
        case scope::Fault::Overrun:    return ControllerError::OscilloscopeOverrun;
        case scope::Fault::WriteError: return last_psram_error_ != ControllerError::HAL_OK
                                              ? last_psram_error_ : ControllerError::OscilloscopeDMAError;
        case scope::Fault::DmaError:   return ControllerError::OscilloscopeDMAError;
        case scope::Fault::Aborted:    return ControllerError::OscilloscopeAborted;
        case scope::Fault::None:
        default:                       return ControllerError::UnknownError;
    }
}

std::expected<ScopeCaptureInfo, ControllerError> Oscilloscope::make_info() const noexcept {
    if (core_.state() == scope::State::Error) {
        return std::unexpected(fault_error());
    }
    if (core_.state() != scope::State::Done) {
        return std::unexpected(ControllerError::OscilloscopeBufferEmpty);
    }
    const scope::Window w = core_.window();
    ScopeCaptureInfo info{};
    info.trigger_source = static_cast<ScopeTriggerSource>(core_.trigger_source());
    info.num_channels = num_channels_;
    info.sample_rate_hz = actual_rate_hz_;
    info.trigger_index = w.trigger;
    info.first_index = w.first;
    info.end_index = w.end;
    return info;
}

std::expected<ScopeCaptureInfo, ControllerError> Oscilloscope::wait_done(uint32_t timeout_ms) noexcept {
    const uint32_t start = os::timestamp_ms();
    for (;;) {
        const scope::State st = core_.state();
        if (st == scope::State::Done || st == scope::State::Error) {
            std::lock_guard lock(mutex_);
            if (hardware_running_) {
                release_hardware();
            }
            auto info = make_info();
            if (!info) {
                os::error("Oscilloscope: capture failed: %s\n", to_string(info.error()));
            }
            return info;
        }
        if (st == scope::State::Idle) {
            return std::unexpected(ControllerError::OscilloscopeNotConfigured);
        }
        if (os::timestamp_ms() - start >= timeout_ms) {
            return std::unexpected(ControllerError::HAL_TIMEOUT);
        }
        os::delay(1);
    }
}

std::expected<ScopeCaptureInfo, ControllerError> Oscilloscope::info() const noexcept {
    std::lock_guard lock(mutex_);
    return make_info();
}

std::expected<void, ControllerError> Oscilloscope::read(uint32_t channel, int64_t offset, uint16_t* out,
                                                        uint32_t count) noexcept {
    std::lock_guard lock(mutex_);
    if (hardware_running_ || core_.state() != scope::State::Done) {
        return std::unexpected(ControllerError::OscilloscopeBufferEmpty);
    }
    // A PSRAM test since the capture overwrote it
    if (memtest::busy() || memtest::progress().runs != memtest_runs_at_arm_) {
        return std::unexpected(ControllerError::OscilloscopeBufferEmpty);
    }
    if (channel >= num_channels_ || !out) {
        return std::unexpected(ControllerError::OscilloscopeInvalidChannel);
    }
    const scope::Window w = core_.window();
    const int64_t first = static_cast<int64_t>(w.trigger) + offset;
    if (first < static_cast<int64_t>(w.first) || first + count > static_cast<int64_t>(w.end)) {
        return std::unexpected(ControllerError::OscilloscopeOutOfRange);
    }
    const Stream& st = streams_[slots_[channel].stream];
    const uint32_t rank = slots_[channel].rank;
    const uint32_t frame_bytes = 2u * st.width;
    const uint32_t chunk_frames = kReadBufferHalfwords / st.width;
    uint64_t index = static_cast<uint64_t>(first);
    while (count > 0) {
        // Frames are stored interleaved: read whole frames and keep this channel's rank.
        const uint32_t in_region = static_cast<uint32_t>(index % region_frames_);
        const uint32_t n = std::min({count, region_frames_ - in_region, chunk_frames});
        const uint32_t address = st.psram_base + in_region * frame_bytes;
        auto r = psram_.psram_read(address, reinterpret_cast<uint8_t*>(read_buffer_), n * frame_bytes);
        if (!r) {
            return std::unexpected(from_psram_error(r.error()));
        }
        for (uint32_t i = 0; i < n; ++i) {
            out[i] = read_buffer_[i * st.width + rank];
        }
        out += n;
        index += n;
        count -= n;
    }
    return {};
}

// =============================================================================
// Interrupt side
// =============================================================================

int Oscilloscope::stream_of(const DMA_HandleTypeDef* hdma) const noexcept {
    for (uint32_t s = 0; s < num_streams_; ++s) {
        if (streams_[s].dma == hdma) {
            return static_cast<int>(s);
        }
    }
    return -1;
}

// Absolute number of frames the stream's DMA has written (partial frame not counted).
uint64_t Oscilloscope::position(uint32_t s) const noexcept {
    const Stream& st = streams_[s];
    const uint32_t ring_halfwords = ring_frames_ * st.width;
    const uint32_t tc_flag = DMA_FLAG_TC1 << (st.dma->ChannelIndex & 0x1Fu);
    uint32_t laps;
    uint32_t remaining;
    bool tc_pending;
    do {   // consistent snapshot of laps / TC flag / CNDTR
        laps = st.laps;
        tc_pending = (st.dma->DmaBaseAddress->ISR & tc_flag) != 0u;
        remaining = st.dma->Instance->CNDTR;
    } while (laps != st.laps || tc_pending != ((st.dma->DmaBaseAddress->ISR & tc_flag) != 0u));
    uint64_t pos = static_cast<uint64_t>(laps) * ring_frames_ + (ring_halfwords - remaining) / st.width;
    if (tc_pending) {
        pos += ring_frames_;   // wrapped, transfer-complete not yet handled
    }
    if (pos < core_.produced(s)) {
        pos += ring_frames_;   // preempted a handler between flag clear and lap update
    }
    return pos;
}

void Oscilloscope::dma_half_isr(DMA_HandleTypeDef* hdma) {
    Oscilloscope* self = active_;
    if (self) {
        const int s = self->stream_of(hdma);
        if (s >= 0) {
            self->on_ring_event_isr(static_cast<uint32_t>(s), false);
        }
    }
}

void Oscilloscope::dma_full_isr(DMA_HandleTypeDef* hdma) {
    Oscilloscope* self = active_;
    if (self) {
        const int s = self->stream_of(hdma);
        if (s >= 0) {
            self->on_ring_event_isr(static_cast<uint32_t>(s), true);
        }
    }
}

void Oscilloscope::dma_error_isr(DMA_HandleTypeDef* hdma) {
    Oscilloscope* self = active_;
    if (self) {
        if (self->stream_of(hdma) >= 0) {
            self->fail_isr(scope::Fault::DmaError);
        }
    }
}

void Oscilloscope::on_ring_event_isr(uint32_t s, bool full) noexcept {
    if (!hardware_running_) {
        return;
    }
    const scope::State state = core_.state();
    if (state != scope::State::PreTrigger && state != scope::State::PostTrigger) {
        return;   // production stopped: late events carry no new data
    }
    Stream& st = streams_[s];
    if (full) {
        st.laps = st.laps + 1u;
    }
    const uint64_t committed = static_cast<uint64_t>(st.laps) * ring_frames_ + (full ? 0u : ring_frames_ / 2u);
    // If the DMA is already past the next half, an event was handled too late (or
    // lost): data may have been overwritten unnoticed.
    if (position(s) >= committed + ring_frames_ / 2u) {
        fail_isr(scope::Fault::Overrun);
        return;
    }
    core_.on_produced(s, committed);
    if (core_.state() == scope::State::Error) {
        fail_isr(core_.fault());
        return;
    }

    // Analog watchdog: armed only after the pre-trigger holdoff (avoids an interrupt
    // per conversion while the signal is outside the window during holdoff).
    if (config_.trigger.analog_watchdog && s == slots_[config_.trigger.awd_stream].stream &&
        core_.state() == scope::State::PreTrigger && committed >= config_.pre_trigger_samples) {
        ADC_HandleTypeDef* adc = st.adc;
        if ((adc->Instance->IER & ADC_IT_AWD1) == 0u) {
            __HAL_ADC_CLEAR_FLAG(adc, ADC_FLAG_AWD1);
            __HAL_ADC_ENABLE_IT(adc, ADC_IT_AWD1);
        }
    }

    if (core_.should_stop_production()) {
        stop_production_isr();
    }
    kick_writer_isr();
}

void Oscilloscope::stop_production_isr() noexcept {
    stop_timer();
    std::array<uint64_t, scope::kMaxStreams> final_count{};
    for (uint32_t s = 0; s < num_streams_; ++s) {
        final_count[s] = position(s);
    }
    core_.production_stopped(final_count);
    if (core_.state() == scope::State::Error) {
        fail_isr(core_.fault());
    }
}

void Oscilloscope::kick_writer_isr() noexcept {
    if (psram_.psram_dma_busy() || core_.burst_in_flight()) {
        return;
    }
    const auto burst = core_.next_burst();
    if (!burst) {
        return;
    }
    const Stream& st = streams_[burst->stream];
    const uint32_t frame_bytes = 2u * st.width;
    const uint32_t address = st.psram_base + burst->region_offset * frame_bytes;
    // Bulk transfer: the driver splits it at the page and tCEM limits and reports once.
    auto r = psram_.psram_dma_transfer(false, address, &rings_[burst->stream][burst->ring_offset * st.width],
                                       burst->samples * frame_bytes);
    if (!r) {
        last_psram_error_ = from_psram_error(r.error());
        core_.burst_done(false);
        fail_isr(scope::Fault::WriteError);
    }
}

void Oscilloscope::burst_done_isr(void* context, std::error_code result) {
    auto* self = static_cast<Oscilloscope*>(context);
    if (!self->hardware_running_) {
        return;
    }
    if (result) {
        self->last_psram_error_ = from_psram_error(result);
        self->core_.burst_done(false);
        self->fail_isr(scope::Fault::WriteError);
        return;
    }
    self->core_.burst_done(true);
    self->kick_writer_isr();
}

void Oscilloscope::fail_isr(scope::Fault fault) noexcept {
    stop_timer();
    core_.fail(fault);
}

void Oscilloscope::trigger_from_isr(ScopeTriggerSource source) noexcept {
    if (active_ != this || !hardware_running_) {
        return;
    }
    switch (source) {
        case ScopeTriggerSource::Software:       if (!config_.trigger.software) return; break;
        case ScopeTriggerSource::AnalogWatchdog: if (!config_.trigger.analog_watchdog) return; break;
#if defined(HAL_COMP_MODULE_ENABLED)
        case ScopeTriggerSource::Comparator:     if (!config_.trigger.comparator) return; break;
#else
        case ScopeTriggerSource::Comparator:     return;
#endif
        case ScopeTriggerSource::External:       if (!config_.trigger.external) return; break;
        default:                                 return;
    }
    IrqLock irq;
    if (core_.state() != scope::State::PreTrigger) {
        return;
    }
    // Trigger instant = number of frames stream 0 has delivered (± interrupt latency).
    (void)core_.trigger(position(0), static_cast<uint8_t>(source));
}

void Oscilloscope::on_analog_watchdog_isr(ADC_HandleTypeDef* hadc) noexcept {
    if (!config_.trigger.analog_watchdog || streams_[slots_[config_.trigger.awd_stream].stream].adc != hadc) {
        return;
    }
    // One interrupt per arming; re-armed from the ring events if still waiting.
    __HAL_ADC_DISABLE_IT(hadc, ADC_IT_AWD1);
    trigger_from_isr(ScopeTriggerSource::AnalogWatchdog);
}

#if defined(HAL_COMP_MODULE_ENABLED)
void Oscilloscope::on_comparator_isr(COMP_HandleTypeDef* hcomp) noexcept {
    if (config_.trigger.comparator == hcomp) {
        trigger_from_isr(ScopeTriggerSource::Comparator);
    }
}
#endif

// =============================================================================
// HAL weak callback overrides
// =============================================================================

extern "C" void HAL_ADC_LevelOutOfWindowCallback(ADC_HandleTypeDef* hadc) {
    Oscilloscope* scope = Oscilloscope::active();
    if (scope) {
        scope->on_analog_watchdog_isr(hadc);
    }
}

#if defined(HAL_COMP_MODULE_ENABLED)
extern "C" void HAL_COMP_TriggerCallback(COMP_HandleTypeDef* hcomp) {
    Oscilloscope* scope = Oscilloscope::active();
    if (scope) {
        scope->on_comparator_isr(hcomp);
    }
}
#endif

#endif // OSCILLOSCOPE_SUPPORTED
