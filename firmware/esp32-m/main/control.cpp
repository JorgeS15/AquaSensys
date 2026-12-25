#include "control.hpp"

#include <atomic>
#include <cmath>
#include "armed_memory.hpp"
#include "board.hpp"
#include "c3_updater.hpp"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "nvs.h"
#include "storage.hpp"

static const char *TAG = "control";
static constexpr uint32_t kSensorsStaleMs = 3000;

static QueueHandle_t commands;
static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
static ControlState shared;
static std::atomic<bool> config_changed{true}, held{false};
static std::atomic<uint32_t> alive_edges{0};
static bool may_resume;

static uint32_t now_ms() { return (uint32_t)(esp_timer_get_time() / 1000); }

static void IRAM_ATTR alive_isr(void *) { alive_edges.fetch_add(1, std::memory_order_relaxed); }

// ---- Remembering that the pump was armed (auto_resume only) ----------------
static bool armed_read()
{
    nvs_handle_t h;
    uint8_t v = 0;
    if (nvs_open("aquasensys", NVS_READONLY, &h) != ESP_OK) return false;
    nvs_get_u8(h, "armed", &v);
    nvs_close(h);
    return v == 1;
}
static void armed_write(bool on)
{
    nvs_handle_t h;
    if (nvs_open("aquasensys", NVS_READWRITE, &h) != ESP_OK) return;
    if (nvs_set_u8(h, "armed", on) == ESP_OK) nvs_commit(h);
    nvs_close(h);
}

static void uart_begin()
{
    uart_config_t u = {};
    u.baud_rate = AQS_LINK_BAUD;
    u.data_bits = UART_DATA_8_BITS;
    u.parity = UART_PARITY_DISABLE;
    u.stop_bits = UART_STOP_BITS_1;
    u.flow_ctrl = UART_HW_FLOWCTRL_DISABLE;
    u.source_clk = UART_SCLK_DEFAULT;
    ESP_ERROR_CHECK(uart_driver_install(C3_UART, 1024, 1024, 0, nullptr, 0));
    ESP_ERROR_CHECK(uart_param_config(C3_UART, &u));
    ESP_ERROR_CHECK(uart_set_pin(C3_UART, PIN_C3_TX, PIN_C3_RX, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));

    gpio_config_t in = {};
    in.pin_bit_mask = 1ULL << PIN_C3_ALIVE;
    in.mode = GPIO_MODE_INPUT;
    in.intr_type = GPIO_INTR_ANYEDGE;
    ESP_ERROR_CHECK(gpio_config(&in));
    ESP_ERROR_CHECK(gpio_install_isr_service(ESP_INTR_FLAG_IRAM));
    ESP_ERROR_CHECK(gpio_isr_handler_add(PIN_C3_ALIVE, alive_isr, nullptr));
}

static void apply_config(PumpSystem &sys, bool &auto_resume)
{
    const Config c = config_get();
    PumpSettings s;
    // Without its settings a unit can't know it drives a motor, nor which one
    s.controller = config_usable() && config_is_controller(c);
    s.min_pressure = c.min_pressure;
    s.max_pressure = c.max_pressure;
    s.high_fault = config_pressure_fault_high(c);
    s.check_sensor_supply = c.check_sensor_supply;
    sys.pump.configure(s);
    sys.link.set_params([c](uint8_t board) { return config_motor_params(c, board); });
    auto_resume = c.auto_resume;
}

static void run_command(PumpSystem &sys, Command c)
{
    PumpController &p = sys.pump;
    switch (c) {
    case Command::MainOn:       p.set_main(true); break;
    case Command::MainOff:      p.set_main(false); break;
    case Command::MainToggle:   p.set_main(!p.main()); break;
    case Command::ManualOn:     if (!p.manual()) p.set_manual(true); break;
    case Command::ManualOff:    if (p.manual()) p.set_manual(false); break;
    case Command::ManualToggle: p.set_manual(!p.manual()); break;
    case Command::MotorOn:      p.set_manual_motor(true); break;
    case Command::MotorOff:     p.set_manual_motor(false); break;
    case Command::MotorToggle:  p.toggle_manual_motor(); break;
    }
}

static void task(void *)
{
    PumpSystem sys(C3Link::Hooks{
        [](const uint8_t *d, size_t n) { uart_write_bytes(C3_UART, d, n); },
        [](bool on) { gpio_set_level(PIN_C3_ENABLE, on); },
        [] { return esp_random(); } });

    bool auto_resume = false, armed_saved = armed_read();
    bool resume_wanted = may_resume && armed_saved;
    ArmedMemory memory(armed_saved);
    uint32_t edges = 0, seen_reading = 0, last_second = 0, motor_seconds = 0;
    int update_tries = 0;
    C3Update update = c3_image().valid ? C3Update::None : C3Update::NoImage;
    const char *update_error = "";

    esp_task_wdt_add(nullptr);
    TickType_t wake = xTaskGetTickCount();
    for (;;) {
        vTaskDelayUntil(&wake, pdMS_TO_TICKS(5));
        esp_task_wdt_reset();
        const uint32_t now = now_ms();

        const bool was_controller = sys.pump.is_controller();
        if (config_changed.exchange(false)) apply_config(sys, auto_resume);
        if (was_controller && !sys.pump.is_controller()) sys.link.stop_now();

        const uint32_t e = alive_edges.load(std::memory_order_relaxed);
        if (e != edges) {
            edges = e;
            sys.link.alive_edge(now);
        }
        uint8_t buf[128];
        for (int n; (n = uart_read_bytes(C3_UART, buf, sizeof buf, 0)) > 0;)
            for (int i = 0; i < n; i++) sys.link.receive(buf[i], now);

        Command cmd;
        while (xQueueReceive(commands, &cmd, 0)) {
            if (!held) run_command(sys, cmd);
            resume_wanted = false;      // someone is in charge now
        }
        if (held && sys.pump.main()) sys.pump.set_main(false);

        const Readings r = sensors_get();
        SensorReadings s;
        const bool stale = now - r.at_ms > kSensorsStaleMs;
        s.fresh = r.count != seen_reading || stale;
        seen_reading = r.count;
        s.pressure = stale ? NAN : r.pressure_in;
        s.flow = stale || !r.flow_valid ? NAN : r.flow;
        s.sensor_supply_ok = r.supply_ok;
        // Before the tick that may start the motor: the flash is only written with it off
        const auto quiet = [&] {
            const C3Link::Phase p = sys.link.phase();
            return !sys.link.motor_on() && p != C3Link::Phase::Enabling && p != C3Link::Phase::Starting;
        };
        if (!resume_wanted && !held) {        // held: an intended restart, which it comes back from too
            const bool armed = memory.update(sys.pump, sys.link.c3_faults(), now) && auto_resume;
            if (armed != armed_saved && quiet()) armed_write(armed_saved = armed);
        }

        const PumpFault before = sys.pump.fault();
        sys.tick(s, now);

        const C3Link::Phase phase = sys.link.phase();
        const bool motor = sys.link.motor_on();
        if (sys.pump.latched() && sys.pump.fault() != before)
            ESP_LOGE(TAG, "pump stopped: %s (C3 faults 0x%04x, link %s)", pump_fault_name(sys.pump.fault()),
                     sys.link.c3_faults(), control_link_fault_name(sys.link.fault()));

        // A C3 with another firmware, or none at all: update it. Only with the
        // main switch off, and at most twice per start.
        const bool wrong = sys.link.responding() && !c3_image().matches(sys.link.info());
        const bool silent = !sys.link.responding() && now > 8000;
        if (sys.pump.is_controller() && c3_image().valid && update_tries < 2 && !sys.pump.main() && !held &&
            quiet() && now > 3000 && (wrong || silent)) {
            update_tries++;
            update = C3Update::Running;
            portENTER_CRITICAL(&lock);
            shared.update = update;
            portEXIT_CRITICAL(&lock);
            sys.link.suspend(true);
            ESP_LOGW(TAG, "updating the C3 firmware (%s)", wrong ? "another version" : "no answer");
            const char *err = c3_update([] { esp_task_wdt_reset(); }, alive_edges);
            sys.link.suspend(false);
            // A C3 that is not there at all is not a failed update
            if (err == c3_no_answer && silent && edges == 0) { update = C3Update::None; update_tries = 2; }
            else { update = err ? C3Update::Failed : C3Update::Done; update_error = err ? err : ""; }
            ESP_LOGW(TAG, "C3 update: %s", err ? err : "done");
            wake = xTaskGetTickCount();
            continue;
        }

        // Back on after a power cut, if the owner asked for that and nothing is wrong
        if (resume_wanted) {
            if (!auto_resume || now > 60000 || sys.link.phase() == C3Link::Phase::Blocked) {
                resume_wanted = false;
            } else if (now > 10000 && sys.link.can_start() && !wrong && !held && !sys.pump.error()) {
                resume_wanted = false;
                ESP_LOGW(TAG, "resuming after a power cut (auto_resume)");
                sys.pump.set_main(true);
            }
        }

        if (now - last_second >= 1000) {
            last_second = now;
            if (motor) motor_seconds++;
        }

        ControlState st;
        st.controller = sys.pump.is_controller();
        st.motor = motor;
        st.main = sys.pump.main();
        st.manual = sys.pump.manual();
        st.error = sys.pump.error();
        st.latched = sys.pump.latched();
        st.fault = sys.pump.fault();
        st.c3_online = sys.link.online();
        st.c3_responding = sys.link.responding();
        st.phase = phase;
        st.link_fault = sys.link.fault();
        st.c3_faults = sys.link.c3_faults();
        st.info = sys.link.info();
        st.status = sys.link.status();
        st.telemetry_ok = sys.link.telemetry_fresh(now);
        if (st.telemetry_ok) st.telemetry = sys.link.telemetry();
        st.bad_frames = sys.link.bad_frames();
        st.links_lost = sys.link.links_lost();
        st.update = update;
        st.update_error = update_error;
        st.motor_seconds = motor_seconds;
        portENTER_CRITICAL(&lock);
        shared = st;
        portEXIT_CRITICAL(&lock);
    }
}

void control_begin(bool clean_start)
{
    may_resume = clean_start;
    commands = xQueueCreate(8, sizeof(Command));
    uart_begin();
    xTaskCreatePinnedToCore(task, "control", 6144, nullptr, 15, nullptr, 1);
}

void control_command(Command c) { xQueueSend(commands, &c, pdMS_TO_TICKS(100)); }
void control_config_changed() { config_changed = true; }

bool control_hold(bool on)
{
    held = on;
    if (!on) return true;
    // A normal stop takes under 200 ms
    for (int i = 0; i < 40; i++) {
        vTaskDelay(pdMS_TO_TICKS(50));
        const ControlState s = control_state();
        if (!s.main && !s.motor && s.update != C3Update::Running && gpio_get_level(PIN_C3_ENABLE) == 0) return true;
    }
    return false;
}

ControlState control_state()
{
    portENTER_CRITICAL(&lock);
    ControlState s = shared;
    portEXIT_CRITICAL(&lock);
    return s;
}

const char *control_update_name(C3Update u)
{
    switch (u) {
    case C3Update::None:    return "none";
    case C3Update::NoImage: return "no_image";
    case C3Update::Running: return "running";
    case C3Update::Done:    return "done";
    case C3Update::Failed:  return "failed";
    }
    return "";
}

const char *control_phase_name(const ControlState &s)
{
    if (!s.c3_online && s.phase != C3Link::Phase::Blocked) return s.c3_responding ? "connecting" : "offline";
    switch (s.status.state) {
    case AQS_STATE_IDLE:         return "idle";
    case AQS_STATE_PRECHECK:     return "checking";
    case AQS_STATE_RAMP:         return "ramp";
    case AQS_STATE_FULL:         return "full";
    case AQS_STATE_BYPASS_CLOSE: return "bypass_closing";
    case AQS_STATE_RUN:          return "running";
    case AQS_STATE_BYPASS_OPEN:  return "bypass_opening";
    case AQS_STATE_VERIFY_OFF:   return "stopping";
    case AQS_STATE_FAULT:        return "fault";
    }
    return "unknown";
}

const char *control_link_fault_name(C3Link::Fault f)
{
    switch (f) {
    case C3Link::Fault::None:            return "none";
    case C3Link::Fault::LinkLost:        return "link_lost";
    case C3Link::Fault::StartFailed:     return "start_failed";
    case C3Link::Fault::StoppedByItself: return "stopped_by_itself";
    case C3Link::Fault::StopTimeout:     return "stop_timeout";
    case C3Link::Fault::BadParams:       return "bad_params";
    case C3Link::Fault::WrongBoard:      return "wrong_board";
    }
    return "unknown";
}
