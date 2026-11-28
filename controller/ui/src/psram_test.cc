// Boot-time PSRAM test progress (SystemStatus.psram_test, controller/src/memtest.cc).
// Opens by itself while the test runs; closes a few seconds after it passed.
#include "ui/format.hpp"
#include "ui/screens.hpp"
#include "widgets.hpp"
#include <cstring>

namespace ui {

namespace {

constexpr uint32_t kCloseAfterPassMs = 4000;

// Bar geometry
constexpr int kBarX = 6;
constexpr int kBarY = 62;
constexpr int kBarW = kWidth - 2 * kBarX;
constexpr int kBarH = 12;

// Share of the whole test per phase, in the order memtest.cc runs them: bandwidth
// (4 passes over the memory), then 3 iterations x 3 patterns x (write + read).
// Must match bytes_total in MemTest::run_tests(): size * (4 + 3 * 3 * 2).
constexpr int kUnits = 4 + 3 * 3 * 2;

bool running(PsramTestPhase p) noexcept {
    return p != PsramTestPhase_PSRAM_TEST_IDLE && p != PsramTestPhase_PSRAM_TEST_PASSED &&
           p != PsramTestPhase_PSRAM_TEST_FAILED;
}

const char* phase_name(PsramTestPhase p) noexcept {
    switch (p) {
        case PsramTestPhase_PSRAM_TEST_TRAINING: return "Training";
        case PsramTestPhase_PSRAM_TEST_BANDWIDTH: return "Bandwidth";
        case PsramTestPhase_PSRAM_TEST_RANDOM: return "Random";
        case PsramTestPhase_PSRAM_TEST_WALKING_ONES: return "Walking 1s";
        case PsramTestPhase_PSRAM_TEST_WALKING_ZEROS: return "Walking 0s";
        case PsramTestPhase_PSRAM_TEST_PASSED: return "Passed";
        case PsramTestPhase_PSRAM_TEST_FAILED: return "Failed";
        default: return "";
    }
}

// "25.9 MB/s" from KB/s
void format_rate(char* buf, size_t n, uint32_t kbps) noexcept {
    format_value(buf, n, static_cast<float>(kbps) / 1024.0f, 1, " MB/s");
}

// "1:05" from milliseconds
void format_mmss(char* buf, size_t n, uint32_t ms) noexcept {
    format_duration(buf, n, (ms + 500) / 1000);
}

class PsramTestScreen final : public Screen {
public:
    void on_enter(Ui& ui) noexcept override {
        finished_ms_ = 0;
        saw_running_ = false;
        ui.poll_soon();
    }

    bool keep_awake() const noexcept override { return true; }
    bool full_screen() const noexcept override { return true; }

    bool on_event(Ui& ui, const Event& e) noexcept override {
        const bool idle = !have(ui) || !running(ui.status().psram_test.phase);
        // ▶ starts the test again once none is running (it overwrites the PSRAM)
        if (idle && e.is(EventType::Press, Key::Right)) {
            rerun(ui);
            return true;
        }
        // ◀ hides the screen (a running test goes on); when idle • closes it too
        if (e.is(EventType::Press, Key::Left) || (idle && e.select_click())) {
            ui.pop();
        }
        return true;
    }

    void tick(Ui& ui) noexcept override {
        if (!have(ui)) {
            return;
        }
        const PsramTestPhase phase = ui.status().psram_test.phase;
        if (running(phase)) {
            saw_running_ = true;
            finished_ms_ = 0;
        } else if (finished_ms_ == 0) {
            finished_ms_ = ui.now();
        }
        // Close by itself only after a pass it watched (not when opened from the menu)
        if (saw_running_ && phase == PsramTestPhase_PSRAM_TEST_PASSED && finished_ms_ != 0 &&
            ui.now() - finished_ms_ > kCloseAfterPassMs) {
            ui.pop();
        }
    }

    void draw(Ui& ui, Canvas& c, const Rect& body) noexcept override {
        (void)body;
        c.text(Rect{0, 2, kWidth, 20}, "PSRAM test", kFontBig, gray::kValue, Align::Center);
        c.hline(8, 24, kWidth - 16, gray::kGrid);

        if (!have(ui) || ui.status().psram_test.phase == PsramTestPhase_PSRAM_TEST_IDLE) {
            c.text(Rect{0, 40, kWidth, 10}, "No test run yet", kFontBody, gray::kLabel, Align::Center);
            draw_footer_hint(c, "▶ run test  • close");
            return;
        }
        const PsramTestStatus& t = ui.status().psram_test;
        const uint32_t now = ui.now();

        if (t.phase == PsramTestPhase_PSRAM_TEST_PASSED || t.phase == PsramTestPhase_PSRAM_TEST_FAILED) {
            draw_result(c, t);
            return;
        }

        // Phase line: "Random  2/3  read"
        char line[32];
        std::strcpy(line, phase_name(t.phase));
        if (t.phase >= PsramTestPhase_PSRAM_TEST_RANDOM && t.has_iteration) {
            char tmp[8];
            append(line, sizeof(line), " ");
            format_uint(tmp, sizeof(tmp), t.iteration);
            append(line, sizeof(line), tmp);
            append(line, sizeof(line), "/");
            format_uint(tmp, sizeof(tmp), t.has_iterations ? t.iterations : 3);
            append(line, sizeof(line), tmp);
        }
        if (t.phase != PsramTestPhase_PSRAM_TEST_TRAINING && t.has_reading) {
            append(line, sizeof(line), t.reading ? " read" : " write");
        }
        c.text(Rect{0, 28, kWidth, 10}, line, kFontBody, gray::kText, Align::Center);

        if (t.phase == PsramTestPhase_PSRAM_TEST_TRAINING) {
            c.text(Rect{0, 42, kWidth, 10}, "finding QSPI clock", kFontSmall, gray::kLabel, Align::Center);
            draw_indeterminate_bar(c, now);
        } else {
            char pct[12];
            format_uint(pct, sizeof(pct), t.permille / 10);
            append(pct, sizeof(pct), "%");
            c.text(Rect{0, 40, kWidth, 20}, pct, kFontBig, gray::kValue, Align::Center);
            draw_bar(c, t.permille, now);
        }

        // Stats: rate | ETA, then clock | elapsed
        char a[20];
        char b[20];
        if (t.has_rate_kbps && t.rate_kbps) {
            format_rate(a, sizeof(a), t.rate_kbps);
        } else {
            std::strcpy(a, "-");
        }
        if (t.has_eta_ms && t.eta_ms) {
            std::strcpy(b, "ETA ");
            char tmp[12];
            format_mmss(tmp, sizeof(tmp), t.eta_ms);
            append(b, sizeof(b), tmp);
        } else {
            std::strcpy(b, "ETA -");
        }
        if (t.phase != PsramTestPhase_PSRAM_TEST_TRAINING) {   // no rate or ETA while training
            c.text(Rect{kBarX, 82, kBarW / 2, 10}, a, kFontBody, gray::kText, Align::Left);
            c.text(Rect{kBarX + kBarW / 2, 82, kBarW / 2, 10}, b, kFontBody, gray::kText, Align::Right);
        }

        if (t.has_clock_hz) {
            format_si(a, sizeof(a), static_cast<float>(t.clock_hz), "Hz", 3);
        } else {
            std::strcpy(a, "");
        }
        std::strcpy(b, "");
        if (t.has_elapsed_ms) {
            format_mmss(b, sizeof(b), t.elapsed_ms);
        }
        c.text(Rect{kBarX, 96, kBarW / 2, 8}, a, kFontSmall, gray::kLabel, Align::Left);
        c.text(Rect{kBarX + kBarW / 2, 96, kBarW / 2, 8}, b, kFontSmall, gray::kLabel, Align::Right);

        draw_footer_hint(c, "◀ hide (test goes on)");
    }

private:
    static constexpr int kFooterHeight = 9;
    uint32_t finished_ms_ = 0;
    bool saw_running_ = false;

    static void draw_footer_hint(Canvas& c, const char* hint) noexcept {
        c.hline(0, kHeight - kFooterHeight - 1, kWidth, gray::kGrid);
        c.text(Rect{0, kHeight - kFooterHeight, kWidth, kFooterHeight}, hint, kFontSmall, gray::kDim, Align::Center);
    }

    void rerun(Ui& ui) noexcept {
        Request& r = ui.new_request();
        r.which_command = Request_psram_test_tag;
        if (!ui.execute()) {
            return;   // execute() already showed the error
        }
        finished_ms_ = 0;
        saw_running_ = true;   // the status may still show the old result for one poll
        ui.poll_soon();
        ui.toast("PSRAM test started");
    }

    static bool have(Ui& ui) noexcept { return ui.status_valid() && ui.status().has_psram_test; }

    // Filled part: a dim-to-bright gradient with a bright band sweeping through it.
    static void draw_bar(Canvas& c, uint32_t permille, uint32_t now) noexcept {
        const Rect outer{kBarX, kBarY, kBarW, kBarH};
        c.frame(outer, gray::kLabel);
        const int inner_x = kBarX + 2;
        const int inner_w = kBarW - 4;
        const int fill = static_cast<int>(static_cast<uint32_t>(inner_w) * (permille > 1000 ? 1000 : permille) / 1000);
        const int sweep = fill > 0 ? static_cast<int>((now / 12) % static_cast<uint32_t>(fill + 24)) - 12 : 0;
        for (int i = 0; i < fill; ++i) {
            int g = 5 + (i * 9) / (inner_w > 1 ? inner_w - 1 : 1);   // 5 .. 14 across the bar
            const int d = i - sweep;
            if (d > -6 && d < 6) {
                g += 6 - (d < 0 ? -d : d);   // soft bright band
            }
            c.vline(inner_x + i, kBarY + 2, kBarH - 4, static_cast<Gray>(g > 15 ? 15 : g));
        }
        // Phase boundaries: bandwidth | iteration 1 | 2 | 3
        for (int unit : {4, 4 + 6, 4 + 12}) {
            const int x = inner_x + inner_w * unit / kUnits;
            c.vline(x, kBarY + kBarH + 1, 3, gray::kDim);
        }
    }

    // Training: a block bouncing inside the frame.
    static void draw_indeterminate_bar(Canvas& c, uint32_t now) noexcept {
        c.frame(Rect{kBarX, kBarY, kBarW, kBarH}, gray::kLabel);
        const int inner_w = kBarW - 4;
        constexpr int kBlock = 24;
        const int span = inner_w - kBlock;
        const int t = static_cast<int>((now / 8) % static_cast<uint32_t>(2 * span));
        const int x = kBarX + 2 + (t < span ? t : 2 * span - t);
        for (int i = 0; i < kBlock; ++i) {
            const int d = i < kBlock / 2 ? i : kBlock - 1 - i;
            c.vline(x + i, kBarY + 2, kBarH - 4, static_cast<Gray>(6 + d * 9 / (kBlock / 2)));
        }
    }

    static void draw_result(Canvas& c, const PsramTestStatus& t) noexcept {
        const bool ok = t.phase == PsramTestPhase_PSRAM_TEST_PASSED;
        c.text(Rect{0, 32, kWidth, 20}, ok ? "PASSED" : "FAILED", kFontBig, gray::kValue, Align::Center);
        // Full bar for a pass, a hatched one for a failure
        const Rect outer{kBarX, 56, kBarW, 8};
        c.frame(outer, ok ? gray::kLabel : gray::kValue);
        for (int i = 0; i < kBarW - 4; ++i) {
            const bool on = ok || ((i / 3) % 2 == 0);
            if (on) {
                c.vline(kBarX + 2 + i, 58, 4, ok ? static_cast<Gray>(5 + i * 9 / (kBarW - 5)) : gray::kLabel);
            }
        }
        char a[20];
        char line[32];
        if (t.has_dma_write_kbps) {
            std::strcpy(line, "DMA write ");
            format_rate(a, sizeof(a), t.dma_write_kbps);
            append(line, sizeof(line), a);
            c.text(Rect{0, 72, kWidth, 10}, line, kFontBody, gray::kText, Align::Center);
        }
        if (t.has_dma_read_kbps) {
            std::strcpy(line, "DMA read ");
            format_rate(a, sizeof(a), t.dma_read_kbps);
            append(line, sizeof(line), a);
            c.text(Rect{0, 84, kWidth, 10}, line, kFontBody, gray::kText, Align::Center);
        }
        line[0] = '\0';
        if (t.has_clock_hz) {
            format_si(line, sizeof(line), static_cast<float>(t.clock_hz), "Hz", 3);
        }
        if (t.has_elapsed_ms) {
            append(line, sizeof(line), "  in ");
            format_mmss(a, sizeof(a), t.elapsed_ms);
            append(line, sizeof(line), a);
        }
        c.text(Rect{0, 98, kWidth, 8}, line, kFontSmall, gray::kLabel, Align::Center);
        draw_footer_hint(c, ok ? "▶ run again  • close" : "▶ retry  • close");
    }
};

PsramTestScreen g_psram_test;
bool g_was_running = false;   // open the screen when a run starts (boot or rerun)

} // namespace

Screen& psram_test_screen() noexcept { return g_psram_test; }

void maybe_show_psram_test(Ui& ui) noexcept {
    if (!ui.status_valid() || !ui.status().has_psram_test) {
        return;
    }
    const bool now_running = running(ui.status().psram_test.phase);
    if (now_running && !g_was_running && ui.top() != &g_psram_test) {
        ui.push(g_psram_test);
    }
    g_was_running = now_running;
}

} // namespace ui
