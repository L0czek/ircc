#include <cstdio>
#include <expected>
#include <memory>

#include "ctl.h"
#include "global.hpp"

#include "message_handler.hpp"
#include "broker.hpp"
#include "link.hpp"
#include "scope_service.hpp"
#include "diagnostics.hpp"
#include "charger.hpp"
#include "output_voltage_regulator.hpp"
#include "applet_runner.hpp"
#include "aux_pwm_applet.hpp"
#include "front_panel.hpp"
#include "cmsis_os2.h"
#include "config.hpp"
#include "log.hpp"
#include "thread.hpp"
#include "oscilloscope.hpp"
#include "memtest.hpp"
#include "board_io.hpp"
#include "power_path.hpp"
#include "usbpd_app.hpp"

MessageHandler message_handler;
static Diagnostics diagnostics;
Charger* charger = nullptr;
BatteryTest* battery_test = nullptr;
OutputVoltageRegulator* output_voltage_regulator = nullptr;

#if defined(resonant_converter_controller) && defined(OSCILLOSCOPE_SUPPORTED)
extern psram::PSRAMDriver* g_psram_driver;   // memtest.cc
Oscilloscope* oscilloscope = nullptr;
#endif


// Host links: requests on the ctrl UART and USB CDC are answered on the link they came
// from; the aux UART is a data-only link for bulk transfers (DataLinkConfigure sets its
// baud rate). See broker.hpp / scope_service.hpp and docs/host_protocol.md.
static void start_host_links() {
    static uint8_t ctrl_ring[1024];
    static UartLink ctrl_link(LinkId::CtrlUart, "ctrl-uart", BOARD_CONFIG.message_bus, ctrl_ring, sizeof(ctrl_ring));
    static Broker broker(message_handler);
    diagnostics.attach(broker);
    message_handler.set_diagnostics(&diagnostics);
    broker.add_link(ctrl_link, true);
    (void)ctrl_link.start();

#if defined(COMM_HAS_USB_CDC)
    static uint8_t usb_ring[2048];
    static UsbCdcLink usb_link(usb_ring, sizeof(usb_ring));
    broker.add_link(usb_link, true);
#endif

    UartLink* aux = nullptr;
#if defined(resonant_converter_controller)
    static uint8_t aux_ring[64];   // data-only link: received bytes are discarded
    static UartLink aux_link(LinkId::AuxUart, "aux-uart", g_board_aux_uart, aux_ring, sizeof(aux_ring));
    broker.add_link(aux_link, false);
    (void)aux_link.start();
    aux = &aux_link;
#endif

#if defined(resonant_converter_controller) && defined(OSCILLOSCOPE_SUPPORTED)
    static ScopeService scope_service(broker, oscilloscope, aux);
#else
    static ScopeService scope_service(broker, aux);
#endif
    message_handler.set_scope_service(&scope_service);
    scope_service.start();
    broker.start();
}

// Errors are logged (rate limited) inside service(); the loop just keeps going.
// The battery resistance test runs here too (it owns the charger while it runs) and asks
// for shorter steps (100-200 ms) while a test is active.
static void power_service(uint32_t period_ms) {
    uint32_t last_service = HAL_GetTick() - period_ms;
    for (;;) {
        const uint32_t now = HAL_GetTick();
        if (now - last_service >= period_ms) {
            last_service = now;
            if (charger) {
                (void)charger->service();
            }
            if (output_voltage_regulator) {
                (void)output_voltage_regulator->service();
            }
        }
        uint32_t wait = period_ms;
        if (battery_test) {
            const uint32_t w = battery_test->step(HAL_GetTick());
            wait = w < wait ? w : wait;
        }
        osDelay(wait);
    }
}

#if defined(resonant_converter_controller) && defined(OSCILLOSCOPE_SUPPORTED)
// PSRAM memory training + full test (memtest.cc), shown live on the front panel and in
// hostctl through SystemStatus.psram_test. Runs on defaultTask at low priority: the test
// busy-waits on the DMA, and the links, panel and log tasks must keep running meanwhile.
static osThreadId_t g_psram_test_task = nullptr;   // waits for reruns after the boot test
constexpr uint32_t kPsramRerunFlag = 0x1u;

memtest::RerunResult memtest::request_rerun() {
    if (!g_psram_test_task) {
        return RerunResult::Unavailable;
    }
    if (busy() || (g_psram_driver && g_psram_driver->psram_dma_active())) {
        return RerunResult::Busy;
    }
    if (oscilloscope) {
        const scope::State s = oscilloscope->state();
        if (s == scope::State::PreTrigger || s == scope::State::PostTrigger || s == scope::State::Stopping) {
            return RerunResult::Busy;
        }
    }
    mark_queued();   // busy() from now on: the oscilloscope refuses to touch the PSRAM
    Diagnostics::set_psram_state(false, "PSRAM test running");
    os::info("PSRAM test rerun requested\n");
    (void)osThreadFlagsSet(g_psram_test_task, kPsramRerunFlag);
    return RerunResult::Started;
}

static void run_psram_boot_test(psram::PSRAMDriver& psram) {
    const osThreadId_t self = osThreadGetId();
    const osPriority_t priority = osThreadGetPriority(self);
    (void)osThreadSetPriority(self, osPriorityLow);

    // Fastest QSPI clock that passes a 64 KB test; if none passes, back to the CubeMX clock.
    const uint32_t cubemx_division = g_board_psram_qspi->Init.ClockPrescaler + 1u;
    bool ok = memtest::train() != 0;
    if (!ok && psram.psram_set_clock_prescaler(cubemx_division)) {
        ok = psram.psram_init().has_value();
    }
    // Full-range test (16 MB: random write-all/read-all, walking 1s and 0s). A failure
    // marks the PSRAM unusable in the diagnostics.
    if (ok) {
        ok = memtest::run();
    }
    char config[192];
    psram.psram_describe_config(config, sizeof(config));
    Diagnostics::set_psram_state(ok, config);

    (void)osThreadSetPriority(self, priority);
}
#else
memtest::RerunResult memtest::request_rerun() { return RerunResult::Unavailable; }
#endif

extern "C" void controller_system_init(void) {

    os::init(os::LogLevel::Debug);
    Diagnostics::capture_reset_flags();
    diagnostics.start();   // keeps boot messages for the first host that subscribes
    os::info("Booting up\n");

    // Initialize charger with I2C handle from board config
    static Charger charger_instance(g_board_i2c_internal);
    charger = &charger_instance;
    if (!charger->initialize()) {
        os::error("Failed to initialize charger\n");
    }
    static BatteryTest battery_test_instance(charger_instance);
    battery_test = &battery_test_instance;

#if defined(resonant_converter_controller)
    // VOUT_ENABLE (PC15) -> TPS55289 EN/UVLO. Below 0.4 V the IC is in shutdown and does
    // not answer on I2C; above the 1.23 V UVLO threshold I2C is active (datasheet 7.3.5,
    // 7.3.7). The output stays off until the OE bit is set (MODE reg 06h resets to OE = 0),
    // so EN can be high from boot. Give the internal VCC LDO a few ms before probing.
    HAL_GPIO_WritePin(g_board_vout_enable.GPIOx, g_board_vout_enable.pin, GPIO_PIN_SET);
    osDelay(5);
#endif

    // Initialize output voltage regulator with I2C handle from board config
    static OutputVoltageRegulator output_voltage_regulator_instance(g_board_i2c_internal);
    output_voltage_regulator = &output_voltage_regulator_instance;
    if (!output_voltage_regulator->initialize()) {
        os::error("Failed to initialize output voltage regulator\n");
    }

#if defined(resonant_converter_controller)
    // USB-C power policy (docs/usb_pd.md): input selection, IINDPM/VINDPM from the PD
    // contract or the dock limit, USB-C source via VOUT (dock) or OTG (battery). The
    // stack is already running.
    static PowerPath power_path(*charger, *output_voltage_regulator, usb_pd_port());
    power_path.start();
    message_handler.set_power_path(&power_path);
    message_handler.set_usb_pd(&usb_pd_port());
#endif

#if defined(resonant_converter_controller) && defined(OSCILLOSCOPE_SUPPORTED)
    // PSRAM (2x APS6404L, QUADSPI dual-flash) and the long-trace oscilloscope on top of it.
    // A QUADSPI configuration that cannot meet the PSRAM timing is reported and leaves the
    // oscilloscope unusable (configure() returns PSRAM_NotInitialized).
    static psram::PSRAMDriver psram(g_board_psram_qspi);
    g_psram_driver = &psram;
    auto psram_ready = psram.psram_init();
    if (!psram_ready) {
        char config[192];
        psram.psram_describe_config(config, sizeof(config));
        os::error("PSRAM init failed: %s [%s]\n", psram_ready.error().message().c_str(), config);
        Diagnostics::set_psram_state(false, config);
    } else {
        // Training and the full test run at the end of this function, once the host links
        // and the front panel are up to show the progress.
        Diagnostics::set_psram_state(false, "PSRAM test running");
    }
    static Oscilloscope scope(psram, g_board_tim_adc_trgo);
    oscilloscope = &scope;
#endif

    // Applets: registered here, started on demand (host applet_start / front panel) through
    // the runner, which allows one at a time and calls step() of the running one.
    static AuxPwmAppletRegistration aux_pwm_registration;
    AppletRunner::instance().start_thread();

    MessageHandler::init();
    start_host_links();

    // Encoder (TIM20) and WS2812B LED (TIM5); the fan is started by its owner
    board::start_io();

    // Front panel: OLED, keypad, encoder (docs/lcd_ui.md)
    front_panel::start(message_handler);

    // Power-device housekeeping (shared internal I2C bus):
    //  - BQ25792: kick the I2C watchdog (40 s default; it resets ICHG/EN_CHG/ADC
    //    when it expires), re-apply settings after an expiry or a failed apply,
    //    retry init if the charger was absent at boot
    //  - TPS55289: retry init, latch clear-on-read SCP/OCP/OVP faults between
    //    host polls
    static osThreadAttr_t power_service_thread_attr = {
        .name = "power-service-thread",
        .attr_bits = osThreadDetached,
        .cb_mem = nullptr,
        .cb_size = 0,
        .stack_mem = nullptr,
        .stack_size = 2048,  // error path formats log messages (8 B left at 1024)
        .priority = osPriorityBelowNormal,
        .tz_module = 0,
        .reserved = 0
    };

    static auto power_service_thread = os::thread(
        &power_service_thread_attr,
        &power_service,
        uint32_t{1000}
    );

#if defined(resonant_converter_controller) && defined(OSCILLOSCOPE_SUPPORTED)
    if (psram_ready) {
        // defaultTask stays here and runs the test again on request (memtest::request_rerun).
        // Known before the boot test, so a request during it is refused as busy.
        g_psram_test_task = osThreadGetId();
        run_psram_boot_test(psram);
        for (;;) {
            const uint32_t flags = osThreadFlagsWait(kPsramRerunFlag, osFlagsWaitAny, osWaitForever);
            if (!(flags & osFlagsError)) {
                run_psram_boot_test(psram);
            }
        }
    }
#endif
}
