#include "message_handler.hpp"
#include "cmsis_os2.h"
#include "FreeRTOS.h"
#include "log.hpp"
#include "scope_service.hpp"
#include "diagnostics.hpp"
#include "usbpd_app.hpp"
#include "pb.h"
#include "pb_decode.h"
#include "pb_encode.h"
#include "protocol.pb.h"
#include "board.h"
#include "stm32g4xx_hal_def.h"
#include "charger.hpp"
#include "battery_test.hpp"
#include "output_voltage_regulator.hpp"
#include "power_path.hpp"
#include "applet.hpp"
#include "applet_runner.hpp"
#include "response_codes.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <expected>

#include "memtest.hpp"

static_assert(static_cast<int>(memtest::Phase::Training) == PsramTestPhase_PSRAM_TEST_TRAINING &&
                  static_cast<int>(memtest::Phase::Failed) == PsramTestPhase_PSRAM_TEST_FAILED,
              "memtest::Phase must match PsramTestPhase");

// Global instances - initialized in ctl.cc
extern Charger* charger;
extern BatteryTest* battery_test;
extern OutputVoltageRegulator* output_voltage_regulator;

namespace {

ResponseStatusCode status_for(ControllerError ec) {
    switch (ec) {
        case ControllerError::BQ25792_InvalidParameter:
        case ControllerError::BQ25792_InvalidAddress:
        case ControllerError::TPS55289_InvalidParameter:
        case ControllerError::TPS55289_InvalidAddress:
        case ControllerError::DAC_INVALID_PARAMETER:
        case ControllerError::DAC_INVALID_MODE:
        case ControllerError::MCP44XX_InvalidParameter:
        case ControllerError::MCP44XX_InvalidWiper:
        case ControllerError::MCP44XX_InvalidSlot:
        case ControllerError::PSRAM_InvalidAddress:
        case ControllerError::PSRAM_InvalidSize:
        case ControllerError::OscilloscopeInvalidChannel:
        case ControllerError::OscilloscopeOutOfRange:
        case ControllerError::Peripheral_InvalidParameter:
        case ControllerError::USBPD_InvalidParameter:
            return ResponseStatusCode_RESPONSE_STATUS_INVALID_PARAMETERS;
        case ControllerError::HAL_TIMEOUT:
        case ControllerError::BQ25792_Timeout:
        case ControllerError::TPS55289_Timeout:
        case ControllerError::DAC_TIMEOUT:
        case ControllerError::MCP44XX_Timeout:
        case ControllerError::PSRAM_Timeout:
            return ResponseStatusCode_RESPONSE_STATUS_TIMEOUT;
        case ControllerError::BQ25792_NotInitialized:
        case ControllerError::TPS55289_NotInitialized:
        case ControllerError::DAC_NOT_INITIALIZED:
        case ControllerError::PSRAM_NotInitialized:
        case ControllerError::PSRAM_Busy:
        case ControllerError::OscilloscopeNotConfigured:
        case ControllerError::USBPD_NotAttached:
        case ControllerError::USBPD_StackBusy:
            return ResponseStatusCode_RESPONSE_STATUS_INVALID_STATE;
        case ControllerError::MemoryAllocationFailed:
            return ResponseStatusCode_RESPONSE_STATUS_NO_MEMORY;
        default:
            return ResponseStatusCode_RESPONSE_STATUS_FAILURE;
    }
}

// Collects the first error of a command and reports it in Response.result.
class CommandOutcome {
public:
    template <typename T>
    void track(const std::expected<T, ControllerError>& r) noexcept {
        if (!r && !failed_) {
            failed_ = true;
            error_ = r.error();
        }
    }

    void fill(Response& resp) const noexcept {
        resp.has_result = true;
        resp.result.status = failed_ ? status_for(error_) : ResponseStatusCode_RESPONSE_STATUS_SUCCESS;
        resp.result.has_error = failed_;
        resp.result.error = static_cast<ControllerErrorCode>(error_);
    }

private:
    bool failed_ = false;
    ControllerError error_ = ControllerError::HAL_OK;
};

// TODO: make it global
UsbPdPort* g_usb_pd = nullptr;   // MessageHandler::set_usb_pd (resonant board only)
PowerPath* g_power_path = nullptr;   // MessageHandler::set_power_path (resonant board only)

void fill_system_status(SystemStatus& status, CommandOutcome& outcome) noexcept {
#if defined(resonant_converter_controller)
    if (g_usb_pd) {
        // Not tracked: the port state is in RAM and cannot fail
        status.has_usb_pd = true;
        g_usb_pd->fill_status(status.usb_pd);
        status.has_usb_pd_config = true;
        g_usb_pd->fill_config(status.usb_pd_config);
    }
#endif
    if (g_power_path) {
        status.has_power_off = g_power_path->power_off_status(status.power_off);
    }
    if (battery_test) {
        status.has_battery_test = battery_test->status(status.battery_test);
    }
    {
        // Boot-time PSRAM test progress (front panel progress screen, host progress bar)
        const memtest::Progress& p = memtest::progress();
        if (p.phase != memtest::Phase::Idle) {
            PsramTestStatus& t = status.psram_test;
            status.has_psram_test = true;
            t.phase = static_cast<PsramTestPhase>(p.phase);
            const uint32_t total = p.bytes_total;
            const uint32_t done = p.bytes_done;
            const bool finished = p.phase == memtest::Phase::Passed || p.phase == memtest::Phase::Failed;
            t.permille = finished ? 1000u
                       : total ? static_cast<uint32_t>(static_cast<uint64_t>(done) * 1000u / total) : 0u;
            t.has_iteration = p.iteration != 0;
            t.iteration = p.iteration;
            t.has_iterations = true;
            t.iterations = p.iterations;
            t.has_reading = true;
            t.reading = p.reading;
            t.has_rate_kbps = !finished;
            t.rate_kbps = p.rate_kbps;
            const uint32_t elapsed = (finished ? p.end_ms : HAL_GetTick()) - p.start_ms;
            t.has_elapsed_ms = true;
            t.elapsed_ms = elapsed;
            t.has_eta_ms = !finished && done > 0 && total > done;
            t.eta_ms = t.has_eta_ms ? static_cast<uint32_t>(static_cast<uint64_t>(elapsed) * (total - done) / done) : 0u;
            t.has_clock_hz = p.clock_hz != 0;
            t.clock_hz = p.clock_hz;
            const memtest::Stats& st = memtest::last_stats;
            t.has_dma_write_kbps = st.raw_write_kbps != 0;
            t.dma_write_kbps = st.raw_write_kbps;
            t.has_dma_read_kbps = st.raw_read_kbps != 0;
            t.dma_read_kbps = st.raw_read_kbps;
        }
    }
    if (charger) {
        outcome.track(charger->get_status(status));
        outcome.track(charger->get_measurements(status));
        outcome.track(charger->get_config(status));
    }
    if (output_voltage_regulator) {
        outcome.track(output_voltage_regulator->get_status(status));
        outcome.track(output_voltage_regulator->get_measurements(status));
        outcome.track(output_voltage_regulator->get_config(status));
    }
}

// ---- Applet parameter commands (applet_control.hpp) ----

ResponseStatusCode status_for(const AppletParamError& error) noexcept {
    return error.kind == AppletParamError::Kind::UnknownParam ? ResponseStatusCode_RESPONSE_STATUS_NOT_FOUND
                                                              : ResponseStatusCode_RESPONSE_STATUS_INVALID_PARAMETERS;
}

ResponseStatusCode status_for(AppletError error) noexcept {
    return error == AppletError::OutOfRange ? ResponseStatusCode_RESPONSE_STATUS_INVALID_PARAMETERS
                                            : ResponseStatusCode_RESPONSE_STATUS_INVALID_STATE;
}

// `applet_command <name> params | get [key] | set <key> <value>` (argv[0] = applet name):
// parse, apply a set through the runner (the only action), then write the reply.
// Returns false when argv[1] is not one of these verbs (the applet's own command).
bool run_applet_param_command(AppletRunner& runner, size_t index, int argc, char** argv, AppletStatus& st) noexcept {
    const Applet& applet = *runner.applet(index);
    const auto cmd = AppletParamCommand::parse(applet, static_cast<size_t>(argc - 1), argv + 1);
    if (!cmd && cmd.error().kind == AppletParamError::Kind::NotParamCommand) {
        return false;
    }
    AppletParamText reply(st.text, sizeof(st.text));
    if (!cmd) {
        st.status_code = status_for(cmd.error());
        reply.write_parse_error(cmd.error());
        return true;
    }
    if (cmd->verb == AppletParamCommand::Verb::Set) {
        const auto set = runner.set_param(index, static_cast<size_t>(cmd->param), cmd->value);
        if (!set) {
            st.status_code = status_for(set.error());
            reply.write_set_error(applet, *cmd, set.error());
            return true;
        }
    }
    st.status_code = ResponseStatusCode_RESPONSE_STATUS_SUCCESS;
    reply.write_reply(applet, *cmd);
    return true;
}

void not_present(Response& resp) noexcept {
    resp.has_result = true;
    resp.result.status = ResponseStatusCode_RESPONSE_STATUS_UNSUPPORTED_COMMAND;
}

} // namespace

void MessageHandler::set_usb_pd(UsbPdPort* port) noexcept {
    g_usb_pd = port;
}

void MessageHandler::set_power_path(PowerPath* power_path) noexcept {
    g_power_path = power_path;
}

void MessageHandler::set_scope_service(ScopeService* scope) noexcept {
    scope_ = scope;
}

void MessageHandler::after_response(LinkId origin) noexcept {
    if (scope_) {
        scope_->after_response(origin);
    }
}

namespace {
StaticSemaphore_t g_handle_mutex_cb;
osMutexId_t g_handle_mutex = nullptr;
std::atomic<uint32_t> g_last_host_request_ms{0};

osMutexId_t handle_mutex() noexcept {
    // Created by the first caller: controller_system_init() (broker start) runs before the
    // panel thread exists, so there is no race on creation.
    if (g_handle_mutex == nullptr) {
        osMutexAttr_t attr{};
        attr.name = "msg-handler";
        attr.attr_bits = osMutexPrioInherit;
        attr.cb_mem = &g_handle_mutex_cb;
        attr.cb_size = sizeof(g_handle_mutex_cb);
        g_handle_mutex = osMutexNew(&attr);
    }
    return g_handle_mutex;
}

class HandleLock {
public:
    HandleLock() noexcept : m_(handle_mutex()) {
        if (m_) {
            (void)osMutexAcquire(m_, osWaitForever);
        }
    }
    ~HandleLock() {
        if (m_) {
            (void)osMutexRelease(m_);
        }
    }
    HandleLock(const HandleLock&) = delete;
    HandleLock& operator=(const HandleLock&) = delete;

private:
    osMutexId_t m_;
};
} // namespace

void MessageHandler::init() noexcept {
    (void)handle_mutex();
}

void MessageHandler::handle(const Request &req, LinkId origin, Response &resp) noexcept {
    g_last_host_request_ms.store(osKernelGetTickCount(), std::memory_order_relaxed);
    HandleLock lock;
    handle_locked(req, origin, resp);
}

bool MessageHandler::handle_local(const Request &req, Response &resp) noexcept {
    switch (req.which_command) {
        // Link-bound requests (streams, subscriptions) only make sense from a host link
        case Request_scope_configure_tag:
        case Request_scope_arm_tag:
        case Request_scope_force_trigger_tag:
        case Request_scope_stop_tag:
        case Request_scope_get_status_tag:
        case Request_scope_read_tag:
        case Request_scope_read_cancel_tag:
        case Request_data_link_configure_tag:
        case Request_log_subscribe_tag:
            return false;
        default:
            break;
    }
    HandleLock lock;
    handle_locked(req, LinkId::CtrlUart, resp);
    return true;
}

bool MessageHandler::host_active(uint32_t window_ms) noexcept {
    const uint32_t last = g_last_host_request_ms.load(std::memory_order_relaxed);
    return last != 0 && osKernelGetTickCount() - last < window_ms;
}

void MessageHandler::handle_locked(const Request &req, LinkId origin, Response &resp) noexcept {
    switch (req.which_command) {
        case Request_scope_configure_tag:
        case Request_scope_arm_tag:
        case Request_scope_force_trigger_tag:
        case Request_scope_stop_tag:
        case Request_scope_get_status_tag:
        case Request_scope_read_tag:
        case Request_scope_read_cancel_tag:
        case Request_data_link_configure_tag:
            if (scope_) {
                scope_->handle(req, origin, resp);
            } else {
                resp.has_result = true;
                resp.result.status = ResponseStatusCode_RESPONSE_STATUS_UNSUPPORTED_COMMAND;
            }
            break;

        case Request_log_subscribe_tag:
        case Request_get_device_info_tag:
            if (diagnostics_) {
                diagnostics_->handle(req, origin, resp);
            } else {
                not_present(resp);
            }
            break;

        case Request_ping_tag:
            os::debug("Received ping command\n");
            resp.which_payload = Response_pong_tag;
            break;

        case Request_get_system_status_tag: {
            os::debug("Received get system status command\n");
            resp.which_payload = Response_system_status_tag;
            CommandOutcome outcome;
            fill_system_status(resp.payload.system_status, outcome);
            outcome.fill(resp);
            break;
        }

        case Request_set_charger_config_tag: {
            os::debug("Received set charger config command\n");
            if (!charger) {
                not_present(resp);
                break;
            }
            CommandOutcome outcome;
            outcome.track(charger->set_config(req.command.set_charger_config));
            // Return the updated state
            resp.which_payload = Response_system_status_tag;
            fill_system_status(resp.payload.system_status, outcome);
            outcome.fill(resp);
            break;
        }

        case Request_set_usb_pd_config_tag:
        case Request_usb_pd_renegotiate_tag: {
#if defined(resonant_converter_controller)
            if (g_usb_pd) {
                CommandOutcome outcome;
                if (req.which_command == Request_set_usb_pd_config_tag) {
                    outcome.track(g_usb_pd->set_config(req.command.set_usb_pd_config));
                } else {
                    outcome.track(g_usb_pd->renegotiate(req.command.usb_pd_renegotiate));
                }
                resp.which_payload = Response_system_status_tag;
                fill_system_status(resp.payload.system_status, outcome);
                outcome.fill(resp);
                break;
            }
#endif
            not_present(resp);
            break;
        }

        case Request_set_output_regulator_config_tag: {
            os::debug("Received set output regulator config command\n");
            if (!output_voltage_regulator) {
                not_present(resp);
                break;
            }
            CommandOutcome outcome;
            outcome.track(output_voltage_regulator->set_config(req.command.set_output_regulator_config));
            // Return the updated state
            resp.which_payload = Response_system_status_tag;
            fill_system_status(resp.payload.system_status, outcome);
            outcome.fill(resp);
            break;
        }

        case Request_power_off_tag: {
            const PowerOffAction action = req.command.power_off.action;
            os::info("Power off request: %s\n", action == PowerOffAction_POWER_OFF_SOFT   ? "soft stop"
                                                : action == PowerOffAction_POWER_OFF_SHIP ? "ship mode"
                                                                                          : "cancel");
            CommandOutcome outcome;
            if (action == PowerOffAction_POWER_OFF_SHIP || action == PowerOffAction_POWER_OFF_CANCEL) {
                if (!g_power_path) {
                    not_present(resp);
                    break;
                }
            }
            if (action != PowerOffAction_POWER_OFF_CANCEL) {
                // Soft stop: everything that drives power out of the board
                AppletRunner::instance().stop_all();
                if (output_voltage_regulator) {
                    OutputRegulatorConfigRequest off = OutputRegulatorConfigRequest_init_zero;
                    off.has_enabled = true;
                    off.enabled = false;
                    outcome.track(output_voltage_regulator->set_config(off));
                }
            }
            if (action == PowerOffAction_POWER_OFF_SHIP) {
                g_power_path->request_ship_mode();
            } else if (action == PowerOffAction_POWER_OFF_CANCEL) {
                g_power_path->cancel_power_off();
            }
            resp.which_payload = Response_system_status_tag;
            fill_system_status(resp.payload.system_status, outcome);
            outcome.fill(resp);
            break;
        }

        case Request_psram_test_tag: {
            const memtest::RerunResult r = memtest::request_rerun();
            if (r == memtest::RerunResult::Unavailable) {
                not_present(resp);
                break;
            }
            CommandOutcome outcome;
            resp.which_payload = Response_system_status_tag;
            fill_system_status(resp.payload.system_status, outcome);
            outcome.fill(resp);
            resp.has_result = true;
            resp.result.status = r == memtest::RerunResult::Started ? ResponseStatusCode_RESPONSE_STATUS_SUCCESS
                                                                    : ResponseStatusCode_RESPONSE_STATUS_INVALID_STATE;
            break;
        }

        case Request_battery_test_tag: {
            const BatteryTestRequest& b = req.command.battery_test;
            if (!battery_test || !charger || !charger->is_initialized()) {
                not_present(resp);
                break;
            }
            bool ok = true;
            if (b.has_cancel && b.cancel) {
                os::info("Battery test: cancel requested\n");
                battery_test->request_cancel();
            } else {
                ok = battery_test->request_start(b.has_settle_s ? b.settle_s : 0) == BatteryTest::StartResult::Started;
            }
            CommandOutcome outcome;
            resp.which_payload = Response_system_status_tag;
            fill_system_status(resp.payload.system_status, outcome);
            outcome.fill(resp);
            resp.has_result = true;
            resp.result.status = ok ? ResponseStatusCode_RESPONSE_STATUS_SUCCESS
                                    : ResponseStatusCode_RESPONSE_STATUS_INVALID_STATE;
            break;
        }

        case Request_set_dac_config_tag:
            // The DAC controller has been removed.
            os::debug("Received set dac config command (unsupported)\n");
            resp.which_payload = Response_system_status_tag;
            resp.has_result = true;
            resp.result.status = ResponseStatusCode_RESPONSE_STATUS_UNSUPPORTED_COMMAND;
            break;

        case Request_applet_start_tag: {
            os::debug("Received applet start command\n");
            resp.which_payload = Response_applet_status_tag;
            auto& st = resp.payload.applet_status;
            AppletRunner& runner = AppletRunner::instance();
            const int index = runner.index_of(AppletRegistry::load().fetch_by_name(req.command.applet_start.applet_name));
            if (index < 0) {
                st.status_code = ResponseStatusCode_RESPONSE_STATUS_NOT_FOUND;
                std::snprintf(st.text, sizeof(st.text), "applet not found: %s", req.command.applet_start.applet_name);
                break;
            }
            st.exists = true;
            // Arguments (if any) go to configure() first, then the applet is started
            if (req.command.applet_start.args_count > 0) {
                std::array<char*, 16> argv{};
                argv[0] = const_cast<char*>(req.command.applet_start.applet_name);
                for (pb_size_t i = 0; i < req.command.applet_start.args_count && i < 15; ++i) {
                    argv[i + 1] = const_cast<char*>(req.command.applet_start.args[i]);
                }
                const int argc = static_cast<int>(req.command.applet_start.args_count) + 1;
                auto configured = runner.configure(static_cast<size_t>(index), argc, argv.data());
                if (!configured) {
                    st.status_code = ResponseStatusCode_RESPONSE_STATUS_INVALID_PARAMETERS;
                    std::snprintf(st.text, sizeof(st.text), "%s configure failed", req.command.applet_start.applet_name);
                    break;
                }
            }
            auto started = runner.start(static_cast<size_t>(index));
            st.running = started.has_value();
            st.status_code = started ? ResponseStatusCode_RESPONSE_STATUS_SUCCESS : ResponseStatusCode_RESPONSE_STATUS_FAILURE;
            std::snprintf(st.text, sizeof(st.text), "%s %s", req.command.applet_start.applet_name,
                          started ? "started" : applet_error_text(started.error()));
            break;
        }

        case Request_applet_stop_tag: {
            os::debug("Received applet stop command\n");
            resp.which_payload = Response_applet_status_tag;
            auto& st = resp.payload.applet_status;
            AppletRunner& runner = AppletRunner::instance();
            const int index = runner.index_of(AppletRegistry::load().fetch_by_name(req.command.applet_stop.applet_name));
            if (index < 0) {
                st.status_code = ResponseStatusCode_RESPONSE_STATUS_NOT_FOUND;
                std::snprintf(st.text, sizeof(st.text), "applet not found: %s", req.command.applet_stop.applet_name);
                break;
            }
            runner.stop(static_cast<size_t>(index));
            st.exists = true;
            st.running = false;
            st.status_code = ResponseStatusCode_RESPONSE_STATUS_SUCCESS;
            std::snprintf(st.text, sizeof(st.text), "%s stopped", req.command.applet_stop.applet_name);
            break;
        }

        case Request_applet_command_tag: {
            os::debug("Received applet command\n");
            resp.which_payload = Response_applet_status_tag;
            auto& st = resp.payload.applet_status;
            const auto& cmd = req.command.applet_command;
            AppletRunner& runner = AppletRunner::instance();
            const int index = runner.index_of(AppletRegistry::load().fetch_by_name(cmd.applet_name));
            if (index < 0) {
                st.status_code = ResponseStatusCode_RESPONSE_STATUS_NOT_FOUND;
                std::strncpy(st.text, response_status_code_to_string(ResponseStatusCode_RESPONSE_STATUS_NOT_FOUND), sizeof(st.text) - 1);
                break;
            }
            Applet* applet = runner.applet(static_cast<size_t>(index));
            st.exists = true;
            std::array<char*, 16> argv{};
            argv[0] = const_cast<char*>(cmd.applet_name);
            for (pb_size_t i = 0; i < cmd.args_count && i < 15; ++i) {
                argv[i + 1] = const_cast<char*>(cmd.args[i]);
            }
            const int argc = static_cast<int>(std::min<pb_size_t>(cmd.args_count, 15)) + 1;
            // Generic parameter commands first: params | get [key] | set <key> <value>
            if (run_applet_param_command(runner, static_cast<size_t>(index), argc, argv.data(), st)) {
                st.running = applet->run_state() == AppletRun::Running;
                break;
            }
            auto result = runner.on_message(static_cast<size_t>(index), argc, argv.data());
            st.running = applet->run_state() == AppletRun::Running;
            st.status_code = result ? ResponseStatusCode_RESPONSE_STATUS_SUCCESS : ResponseStatusCode_RESPONSE_STATUS_FAILURE;
            std::strncpy(st.text, response_status_code_to_string(st.status_code), sizeof(st.text) - 1);
            break;
        }

        case Request_applet_list_tag: {
            os::debug("Received applet list command\n");
            resp.which_payload = Response_applet_list_response_tag;
            resp.payload.applet_list_response.status_code = ResponseStatusCode_RESPONSE_STATUS_SUCCESS;

            const auto& applets = AppletRegistry::load().get_applets();
            uint32_t count = AppletRegistry::load().get_count();
            for (pb_size_t i = 0; i < count && i < 16; ++i) {
                Applet* a = applets[i];
                if (a) {
                    std::strncpy(resp.payload.applet_list_response.applet_names[i], a->name(), sizeof(resp.payload.applet_list_response.applet_names[i]) - 1);
                    resp.payload.applet_list_response.applet_names_count++;
                }
            }
            // Text field left empty - host will format the display string
            resp.payload.applet_list_response.text[0] = '\0';
            break;
        }
    }

}
