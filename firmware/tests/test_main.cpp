#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include "aqs_link.h"
#include "armed_memory.hpp"
#include "plant.hpp"
#include "pump_system.hpp"
extern "C" {
#include "board.h"
#include "firing.h"
#include "power_meas.h"
}

static int failures;
static const char *current;
#define CHECK(c) do { if (!(c)) { printf("  FAILED %s: %s (line %d)\n", current, #c, __LINE__); failures++; } } while (0)

// ---- A Monitor Board, reduced to what drives the pump --------------------------
struct Bench {
    std::unique_ptr<PumpSystem> sys;
    PumpSettings settings;
    float pressure = 2.0f, flow = 10.0f;
    bool supply_ok = true;
    uint32_t now = 1000;
    uint32_t rnd = 77;
    double budget = 0;
    std::deque<uint8_t> tx;
    int starts = 0;
    bool was_on = false;

    explicit Bench(const aqs_params_t *custom = nullptr, const Plant &p = Plant{})
    {
        plant_reset(p);
        boot(custom);
    }
    void boot(const aqs_params_t *custom = nullptr)
    {
        sys = std::make_unique<PumpSystem>(C3Link::Hooks{
            [this](const uint8_t *d, size_t n) { tx.insert(tx.end(), d, d + n); },
            [](bool on) { plant.enable_master = on; },
            [this] { return rnd = rnd * 1103515245u + 12345u; } });
        settings.controller = true;
        sys->pump.configure(settings);
        if (custom) sys->link.set_params([p = *custom](uint8_t) { return p; });
        plant.enable_master = false;
    }
    void ms(int n)
    {
        while (n--) {
            for (int k = 0; k < 20; k++) plant.step_50us();
            now++;
            // 115200 baud is 11.5 bytes a millisecond, each way
            for (budget += 11.5; budget >= 1; budget--) {
                if (!tx.empty()) {
                    if (!plant.cable_cut) plant.to_c3.push_back(tx.front());
                    tx.pop_front();
                }
                if (!plant.to_esp.empty()) {
                    sys->link.receive(plant.to_esp.front(), now);
                    plant.to_esp.pop_front();
                }
            }
            if (plant.alive_changed) {
                plant.alive_changed = false;
                if (!plant.cable_cut) sys->link.alive_edge(now);
            }
            if (now % 5 == 0) {
                SensorReadings r;
                r.fresh = now % 100 == 0;
                r.pressure = pressure;
                r.flow = plant.speed > 0.5 ? flow : 0;
                r.sensor_supply_ok = supply_ok;
                sys->tick(r, now);
            }
            const bool on = sys->link.motor_on();
            if (on && !was_on) starts++;
            was_on = on;
        }
    }
    int state() { return sys->link.status().state; }
    bool turning() { return plant.i[0] != 0 || plant.i[1] != 0 || plant.i[2] != 0; }
    bool all_off() { return !turning() && !plant.gates && !plant.relay_closed && !plant.enable_master; }
    void run_up()       // until the relays carry it, in automatic mode
    {
        ms(1500);
        sys->pump.set_main(true);
        ms(4500);
    }
};

// ---- Protocol -------------------------------------------------------------------
static void test_crc_and_frames()
{
    CHECK(aqs_crc16((const uint8_t *)"123456789", 9) == 0x29B1);
    uint8_t f[AQS_LINK_MAX_FRAME], pay[AQS_LINK_MAX_PAYLOAD + 1] = { 1, 2, 3, 4 };
    const size_t n = aqs_frame_encode(f, AQS_MSG_START, 0x1234, 0xCAFEBABE, pay, 4);
    CHECK(n == 17);
    aqs_parser_t p{};
    aqs_frame_t out{};
    int got = 0;
    // Rubbish first, including half a sync, then the frame
    const uint8_t junk[] = { 0xA5, 0xA5, 0x00, 0xFF, 0xA5 };
    for (uint8_t b : junk) got += aqs_parser_feed(&p, b, &out);
    for (size_t k = 0; k < n; k++) got += aqs_parser_feed(&p, f[k], &out);
    CHECK(got == 1 && out.type == AQS_MSG_START && out.seq == 0x1234 && out.session == 0xCAFEBABE);
    CHECK(out.length == 4 && !memcmp(out.payload, pay, 4));
    // Any single flipped bit must be refused
    for (size_t bit = 0; bit < n * 8; bit++) {
        uint8_t g[AQS_LINK_MAX_FRAME];
        memcpy(g, f, n);
        g[bit / 8] ^= 1 << (bit % 8);
        aqs_parser_t q{};
        int bad = 0;
        for (size_t k = 0; k < n; k++) bad += aqs_parser_feed(&q, g[k], &out);
        CHECK(bad == 0);
    }
    CHECK(aqs_frame_encode(f, 1, 1, 1, pay, AQS_LINK_MAX_PAYLOAD + 1) == 0);
}

static void test_messages_roundtrip()
{
    uint8_t b[AQS_LINK_MAX_PAYLOAD];
    aqs_params_t p, q;
    aqs_params_default(&p, AQS_BOARD_C3);
    CHECK(aqs_params_valid(&p, AQS_BOARD_C3));
    p.phase_shift_cdeg = -250;
    CHECK(aqs_params_pack(&p, b) == AQS_PARAMS_SIZE);
    memset(&q, 0xEE, sizeof q);
    CHECK(aqs_params_unpack(&q, b, AQS_PARAMS_SIZE));
    CHECK(q.phase_shift_cdeg == -250 && q.sensor_mV_per_A_x100 == p.sensor_mV_per_A_x100 &&
          q.motor_current_cA == p.motor_current_cA && q.voltage_max_V == p.voltage_max_V);
    CHECK(!aqs_params_unpack(&q, b, AQS_PARAMS_SIZE - 1));
    p.motor_current_cA = 800;
    CHECK(!aqs_params_valid(&p, AQS_BOARD_C3));
    aqs_telemetry_t t{}, u{};
    t.current_cA[2] = 321; t.vdda_mV = 3301; t.uptime_s = 123456; t.overload_pct = 7;
    t.board_temp_dC = -57;
    CHECK(aqs_telemetry_pack(&t, b) == AQS_TELEMETRY_SIZE);
    CHECK(aqs_telemetry_unpack(&u, b, AQS_TELEMETRY_SIZE));
    CHECK(u.current_cA[2] == 321 && u.vdda_mV == 3301 && u.uptime_s == 123456 && u.overload_pct == 7 &&
          u.board_temp_dC == -57);
}

// ---- Measurement ------------------------------------------------------------------
static void measure(bool reversed, double hz, double volt)
{
    static power_meas_t pm;
    aqs_params_t p;
    aqs_params_default(&p, AQS_BOARD_C3);
    pm_init(&pm, 3, 1655);
    double worst = 0;
    for (int n = 0; n < 40000; n++) {
        const double w = 2 * M_PI * hz * n / 20000.0 + 2.0;
        uint16_t raw[PM_CHANNELS];
        for (int k = 0; k < 3; k++) {
            const double a = w + (reversed ? 1 : -1) * k * 2 * M_PI / 3;
            const double noise = rand() % 7 - 3;
            raw[2 * k] = (uint16_t)lround(2060 + volt * M_SQRT2 * sin(a) * 3.348e-3 / 3.3 * 4096 + noise);
            raw[2 * k + 1] = (uint16_t)lround(2030 + 1.5 * M_SQRT2 * sin(a - 0.6) * 0.066 / 3.3 * 4096 + noise);
        }
        raw[PM_VREF] = 1504;
        raw[PM_TEMP] = 2048;
        pm_sample(&pm, raw);
        pm_process(&pm, &p);
        if (n > 20000) {
            double err = fmod((pm.theta / 4294967296.0 - w / (2 * M_PI)) * 360, 360);
            if (err > 180) err -= 360;
            if (err < -180) err += 360;
            if (fabs(err) > worst) worst = fabs(err);
        }
    }
    const pm_result_t &r = pm.result;
    CHECK(r.locked);
    CHECK(r.reversed == reversed);
    CHECK(worst < 2.0);
    CHECK(fabs(r.frequency_cHz - hz * 100) < 10);
    for (int k = 0; k < 3; k++) {
        CHECK(fabs(r.voltage_dV[k] - volt * 10) < volt * 0.2);
        CHECK(abs(r.current_cA[k] - 150) <= 3);
    }
}
static void test_measurement()
{
    measure(false, 50, 230);
    measure(true, 50, 230);
    measure(false, 60, 230);
    measure(false, 49.5, 200);
}

static void test_firing_overlap()
{
    // At every angle of the ramp there must be moments with two gates on, or
    // no current can start in a motor without neutral
    for (int rev = 0; rev < 2; rev++)
        for (int deg = 26; deg <= 140; deg++) {
            int two = 0;
            for (int a = 0; a < 360; a++)
                two += __builtin_popcount(firing_gates(GATES_PHASE, 3, PM_DEG(a), PM_DEG(deg), rev)) >= 2;
            CHECK(two >= 40);
        }
    CHECK(firing_gates(GATES_OFF, 3, 0, 0, false) == 0);
    CHECK(firing_gates(GATES_FULL, 3, 123, 0, false) == 7);
}

// ---- The whole system ---------------------------------------------------------------
static void test_normal_cycle()
{
    Bench b;
    b.ms(1500);
    CHECK(b.sys->link.online());
    CHECK(b.sys->link.can_start());
    CHECK(b.starts == 0 && b.all_off());        // pressure is low, but the main switch is off
    b.sys->pump.set_main(true);
    b.ms(4500);
    CHECK(b.state() == AQS_STATE_RUN);
    CHECK(plant.relay_closed && plant.gates == 0);
    CHECK(plant.speed > 0.95);
    CHECK(!b.sys->pump.error());
    printf("    peak RMS %.1f A for a 1.5 A motor, state %d, faults 0x%x\n", plant.max_rms_a, b.state(),
           b.sys->link.c3_faults());
    CHECK(fabs(b.sys->link.telemetry().current_cA[0] / 100.0 - plant.rms[0]) < 0.1);
    b.pressure = 3.0f;                          // between the limits: keeps running
    b.ms(1000);
    CHECK(b.state() == AQS_STATE_RUN);
    b.pressure = 3.6f;
    b.ms(1000);
    CHECK(b.all_off() && b.state() == AQS_STATE_IDLE);
    CHECK(!plant.arc);                          // relays opened with the triacs carrying
    CHECK(!b.sys->pump.error() && b.sys->pump.main());
    b.pressure = 2.4f;                          // and starts again by itself: normal operation
    b.ms(8500);
    CHECK(b.state() == AQS_STATE_RUN && b.starts == 2);
}

static void test_reversed_supply_and_60hz()
{
    {   Bench b;
        plant.reversed = true;
        plant.hz = 60;
        b.run_up();
        CHECK(b.state() == AQS_STATE_RUN);
        CHECK(b.sys->link.status().flags & AQS_FLAG_REVERSED); }
    aqs_params_t p;
    aqs_params_default(&p, AQS_BOARD_C3);
    p.phase_order = 1;                          // installer fixed the order: refuse the other
    Bench c(&p);
    plant.reversed = true;
    c.run_up();
    CHECK(c.starts == 0 && c.all_off());
}

// Runs up, breaks something, and expects the pump off, latched, and still off
// much later even though the pressure is low and the cause has gone
using Act = std::function<void(Bench &)>;
static void expect_trip(const char *what, const Act &brk, const Act &mend, uint16_t c3_fault, int within_ms)
{
    Bench b;
    b.run_up();
    CHECK(b.state() == AQS_STATE_RUN);
    brk(b);
    b.ms(within_ms);
    const bool off = b.all_off() && !b.sys->pump.main() && b.sys->pump.latched();
    const bool code = !c3_fault || (b.sys->link.c3_faults() & c3_fault);
    printf("    %s: C3 state %d, faults 0x%x, pump %s\n", what, b.state(),
           b.sys->link.c3_faults(), pump_fault_name(b.sys->pump.fault()));
    CHECK(off);
    CHECK(code);
    mend(b);
    const int starts = b.starts;
    b.ms(20000);
    CHECK(b.starts == starts && b.all_off());
    b.sys->pump.set_main(true);                 // only the main switch brings it back
    b.ms(9000);
    if (b.state() != AQS_STATE_RUN)
        printf("    %s: did not come back, C3 state %d, pump %s\n", what, b.state(),
               pump_fault_name(b.sys->pump.fault()));
    CHECK(b.state() == AQS_STATE_RUN);
}

static void test_faults_while_running()
{
    const Act mains_back = [](Bench &) { for (double &v : plant.volts) v = 230; };
    expect_trip("phase loss", [](Bench &) { plant.volts[1] = 0; }, mains_back, AQS_FAULT_PHASE_LOSS, 600);
    expect_trip("broken motor wire", [](Bench &) { plant.open_phase = 2; }, [](Bench &) { plant.open_phase = -1; },
                AQS_FAULT_BYPASS, 600);
    expect_trip("low voltage", [](Bench &) { for (double &v : plant.volts) v = 180; }, mains_back,
                AQS_FAULT_VOLTAGE, 1500);
    expect_trip("jam", [](Bench &) { plant.jammed = true; }, [](Bench &) { plant.jammed = false; },
                AQS_FAULT_LOCKED_ROTOR, 1000);
}

static void test_faults_seen_by_the_esp32()
{
    const Act wet = [](Bench &b) { b.flow = 10; };
    const Act pressure_back = [](Bench &b) { b.pressure = 2; };
    expect_trip("serial cable", [](Bench &) { plant.cable_cut = true; }, [](Bench &) { plant.cable_cut = false; }, 0, 700);
    expect_trip("dry run", [](Bench &b) { b.flow = 0; }, wet, 0, 11000);
    expect_trip("flow sensor broken", [](Bench &b) { b.flow = NAN; }, wet, 0, 11000);
    expect_trip("pressure sensor", [](Bench &b) { b.pressure = NAN; }, pressure_back, 0, 600);
    expect_trip("overpressure", [](Bench &b) { b.pressure = 5.5; }, pressure_back, 0, 600);
    expect_trip("burst pipe", [](Bench &b) { b.pressure = 0.4f; }, pressure_back, 0, 600);
    expect_trip("sensor supply", [](Bench &b) { b.supply_ok = false; }, [](Bench &b) { b.supply_ok = true; }, 0, 600);
}

// Short dips are ridden through, whatever the PLL makes of them
static void test_dips_while_running()
{
    const struct { int ms; bool all; bool rides; } dips[] = {
        { 10, false, true }, { 10, true, true }, { 100, false, true }, { 150, true, true }, { 300, true, false },
    };
    for (const auto &d : dips) {
        Bench b;
        b.run_up();
        CHECK(b.state() == AQS_STATE_RUN);
        for (int k = 0; k < 3; k++) if (d.all || k == 1) plant.volts[k] = 0;
        b.ms(d.ms);
        for (double &v : plant.volts) v = 230;
        b.ms(1500);
        printf("    %d ms, %s: C3 state %d, faults 0x%x\n", d.ms, d.all ? "all phases" : "one phase",
               b.state(), b.sys->link.c3_faults());
        CHECK(d.rides ? b.state() == AQS_STATE_RUN && b.starts == 1 : b.all_off() && b.sys->pump.latched());
        CHECK(!plant.arc);
    }
}

// A fault with the relays carrying the current hands it to the triacs first;
// one that puts the control in doubt does not wait
static void test_trips_without_arc()
{
    {   Bench b;
        b.run_up();
        plant.jammed = true;
        b.ms(1500);
        CHECK(b.all_off() && b.sys->pump.latched() && !plant.arc);
        CHECK(b.sys->link.c3_faults() == AQS_FAULT_LOCKED_ROTOR); }
    {   Bench b;
        b.run_up();
        plant.enable_master = false;
        b.ms(1);
        CHECK(!plant.gates && !plant.relay_cmd); }
}

// One dead path alone carries no current and used to go unnoticed
static void test_one_welded_path()
{
    for (int k = 0; k < 3; k++) for (int reversed = 0; reversed < 2; reversed++) {
        Bench b;
        plant.reversed = reversed;
        plant.welded_relay = k;
        b.run_up();
        CHECK((b.sys->link.c3_faults() & AQS_FAULT_CURRENT_OFF) && b.sys->pump.latched());
        CHECK(plant.speed < 0.05 && !plant.enable_master);
    }
}

static void test_triac_heat()
{
    aqs_params_t p;
    aqs_params_default(&p, AQS_BOARD_C3);
    p.motor_current_cA = 500;
    p.ramp_limit_cA = 1250;
    p.ramp_max_ms = 15000;          // so that only the heat can stop it
    p.overload_class_s = 20;
    p.sensor_mV_per_A_x100 = 4400;
    p.sensor_range_cA = 3000;
    Bench b(&p);
    plant.rated_a = 5;
    plant.jammed = true;
    b.ms(1500);
    b.sys->pump.set_main(true);
    int on = 0;
    for (; on < 12000 && !b.sys->pump.latched(); on += 10) b.ms(10);
    printf("    jammed 5 A motor: tripped after %.1f s, faults 0x%x, peak RMS %.1f A\n", on / 1000.0,
           b.sys->link.c3_faults(), plant.max_rms_a);
    CHECK(b.sys->link.c3_faults() == AQS_FAULT_OVERLOAD && on < 6000);
    plant.jammed = false;           // still too hot to try again
    b.sys->pump.set_main(true);
    b.ms(20000);
    CHECK(b.starts == 1 && !b.sys->pump.latched());
}

// What the flash would say about the main switch while the unit is still alive
static void test_power_cut_is_remembered()
{
    const auto watch = [](Bench &b, ArmedMemory &m, int ms) {
        bool armed = false;
        for (int i = 0; i < ms; i += 5) {
            b.ms(5);
            armed = m.update(b.sys->pump, b.sys->link.c3_faults(), b.now);
        }
        return armed;
    };
    {   // all phases go: remembered while the 5 V last, forgotten if they never fail
        Bench b;
        ArmedMemory m(false);
        b.run_up();
        CHECK(watch(b, m, 5));
        for (double &v : plant.volts) v = 0;
        CHECK(watch(b, m, 1500));
        CHECK(b.all_off() && b.sys->pump.latched());
        CHECK(!(b.sys->link.c3_faults() & AQS_FAULT_BYPASS));
        CHECK(!watch(b, m, 5000)); }
    {   // during the ramp as well
        Bench b;
        ArmedMemory m(false);
        b.ms(1500);
        b.sys->pump.set_main(true);
        CHECK(watch(b, m, 900) && b.state() == AQS_STATE_RAMP);
        for (double &v : plant.volts) v = 0;
        CHECK(watch(b, m, 1500) && b.all_off()); }
    {   // a real fault is remembered at once
        Bench b;
        ArmedMemory m(false);
        b.run_up();
        CHECK(watch(b, m, 5));
        plant.jammed = true;
        CHECK(!watch(b, m, 1000) && b.sys->pump.latched()); }
    {   // and so is the owner switching it off
        Bench b;
        ArmedMemory m(false);
        b.run_up();
        CHECK(watch(b, m, 5));
        b.sys->pump.set_main(false);
        CHECK(!watch(b, m, 5)); }
}

static void test_faults_at_start()
{
    {   Bench b;
        plant.jammed = true;
        b.run_up();
        b.ms(1500);                     // ramp_max_ms is 5 s
        CHECK(b.all_off() && b.sys->pump.latched());
        CHECK(b.sys->link.c3_faults() & (AQS_FAULT_RAMP_TIMEOUT | AQS_FAULT_LOCKED_ROTOR | AQS_FAULT_OVERLOAD)); }
    {   Bench b;
        plant.motor_connected = false;
        b.run_up();
        CHECK(b.all_off() && (b.sys->link.c3_faults() & AQS_FAULT_NO_MOTOR)); }
    {   Bench b;                        // the relay of one phase does not close
        plant.stuck_open_relay = 1;
        b.run_up();
        CHECK(b.all_off() && (b.sys->link.c3_faults() & AQS_FAULT_BYPASS)); }
    {   Bench b;                        // one phase missing before the start
        plant.volts[0] = 0;
        b.run_up();
        CHECK(b.starts == 0 && b.all_off()); }
}

static void test_esp_restart()
{
    Bench b;
    b.run_up();
    CHECK(b.state() == AQS_STATE_RUN);
    b.boot();                           // the ESP32 resets: ENABLE falls with it
    b.was_on = false;
    b.starts = 0;
    b.ms(20000);
    CHECK(b.starts == 0 && b.all_off());
    CHECK(b.sys->link.responding());
    b.sys->pump.set_main(true);
    b.ms(9000);
    CHECK(b.state() == AQS_STATE_RUN);
}

static void test_c3_dies()
{
    Bench b;
    b.run_up();
    plant.c3_dead = true;
    b.ms(400);
    CHECK(!plant.enable_master && b.sys->pump.fault() == PumpFault::MotorLink);
    b.ms(3000);
    CHECK(b.all_off());
}

static void test_enable_glitch()
{
    Bench b;
    b.run_up();
    plant.enable_master = false;        // 100 us, far below any polling
    plant.step_50us();
    plant.step_50us();
    plant.enable_master = true;
    b.ms(300);
    CHECK(b.all_off() && (b.sys->link.c3_faults() & AQS_FAULT_ENABLE_LOST));
}

static void test_noise_on_the_line()
{
    // The odd damaged frame is lost, the pump is not
    Bench b;
    b.run_up();
    for (int k = 0; k < 20000; k++) {
        if (!plant.to_esp.empty() && rand() % 35 == 0) plant.to_esp.front() ^= 0x10;
        if (!b.tx.empty() && rand() % 35 == 0) b.tx.front() ^= 0x04;
        b.ms(1);
    }
    CHECK(b.state() == AQS_STATE_RUN && b.starts == 1);
    CHECK(b.sys->link.bad_frames() > 0);
}

static void test_stop_during_ramp()
{
    Bench b;
    b.ms(1500);
    b.sys->pump.set_main(true);
    b.ms(700);
    CHECK(b.state() == AQS_STATE_RAMP);
    b.sys->pump.set_main(false);
    b.ms(400);
    CHECK(b.all_off() && !b.sys->pump.error());
}

static void test_manual_mode()
{
    Bench b;
    b.pressure = 0.2f;                  // empty pipes: automatic mode can't start
    b.ms(1500);
    b.sys->pump.set_main(true);
    b.ms(500);
    CHECK(b.sys->pump.latched() && b.sys->pump.fault() == PumpFault::PressureLow && b.all_off());
    b.sys->pump.set_main(true);
    b.sys->pump.set_manual(true);
    b.sys->pump.set_manual_motor(true);
    b.flow = 0;
    b.ms(20000);
    CHECK(b.state() == AQS_STATE_RUN);  // priming: neither pressure nor flow stop it
    b.pressure = 6;                     // but overpressure does
    b.ms(600);
    CHECK(b.all_off() && b.sys->pump.fault() == PumpFault::PressureHigh);
}

static void test_leaving_manual_stops()
{
    Bench b;
    b.pressure = 3.0f;
    b.ms(1500);
    b.sys->pump.set_main(true);
    b.sys->pump.toggle_manual_motor();
    b.ms(4500);
    CHECK(b.state() == AQS_STATE_RUN && b.sys->pump.manual());
    b.sys->pump.set_manual(false);
    b.ms(1000);
    CHECK(b.all_off());                 // 3.0 bar does not ask for water in automatic mode
}

static void test_monitor_never_drives()
{
    Bench b;
    b.settings.controller = false;
    b.sys->pump.configure(b.settings);
    b.ms(1500);
    b.sys->pump.set_main(true);
    b.sys->pump.toggle_manual_motor();
    b.ms(3000);
    CHECK(b.starts == 0 && b.all_off());
}

static void test_bad_parameters()
{
    aqs_params_t p;
    aqs_params_default(&p, AQS_BOARD_C3);
    p.motor_current_cA = 900;
    Bench b(&p);
    b.run_up();
    CHECK(b.starts == 0 && b.all_off() && b.sys->link.fault() == C3Link::Fault::BadParams);
}

static void test_five_amp_motor()
{
    aqs_params_t p;
    aqs_params_default(&p, AQS_BOARD_C3);
    p.motor_current_cA = 500;
    p.ramp_limit_cA = 1250;
    Bench b(&p);
    plant.rated_a = 5;
    b.run_up();
    printf("    5 A motor on the 20 A sensor: peak %.0f A, state %d, faults 0x%x\n",
           plant.max_peak_a, b.state(), b.sys->link.c3_faults());
    CHECK(b.state() == AQS_STATE_RUN && plant.max_rms_a < 1.2 * 12.5);
}

static void test_board_temperature()
{
    Bench b;
    b.ms(1500);
    for (double c : { -15.0, 0.0, 25.0, 48.0, 85.0, 115.0 }) {
        plant.board_c = c;
        b.ms(500);
        CHECK(b.sys->link.telemetry_fresh(b.now));
        CHECK(fabs(b.sys->link.telemetry().board_temp_dC / 10.0 - c) < 0.8);
    }
    plant.ntc_open = true;                      // reported as unknown, and nothing trips
    b.ms(500);
    CHECK(b.sys->link.telemetry().board_temp_dC == AQS_TEMP_NONE);
    CHECK(b.sys->link.c3_faults() == 0);
}

// ---- One firmware, two boards -----------------------------------------------------
static Plant c1_plant(double rated = 10)
{
    Plant p;
    p.board = 1;
    p.strap_c1 = true;
    p.strap_c3 = false;
    p.rated_a = rated;
    return p;
}
static aqs_params_t c1_params(int rated_a, int limit_a = 0)
{
    aqs_params_t p;
    aqs_params_default(&p, AQS_BOARD_C1);
    p.motor_current_cA = (uint16_t)(rated_a * 100);
    p.ramp_limit_cA = (uint16_t)(limit_a ? limit_a * 100 : rated_a * 250);
    p.min_current_cA = (uint16_t)(rated_a * 15 > 40 ? rated_a * 15 : 40);
    return p;
}

static void test_which_board()
{
    CHECK(board_judge(true, false, 2) == AQS_BOARD_C1);
    CHECK(board_judge(false, true, 0) == AQS_BOARD_C3);
    // Every other answer is no answer: no jumper, a bridge over both, a jumper of the other board
    for (int bits = 0; bits < 4; bits++) for (unsigned floating = 0; floating < 3; floating++) {
        const bool a = bits & 1, b = bits & 2;
        if ((a && !b && floating == 2) || (b && !a && floating == 0)) continue;
        CHECK(board_judge(a, b, floating) == AQS_BOARD_UNKNOWN);
    }
    for (int board : { 1, 3 }) for (int bits = 0; bits < 4; bits++) {
        Plant p = board == 1 ? c1_plant() : Plant{};
        p.strap_c1 = bits & 1;
        p.strap_c3 = bits & 2;
        Bench b(nullptr, p);
        b.ms(1500);
        const bool right = bits == (board == 1 ? 1 : 2);
        CHECK(b.sys->link.board() == (right ? board : AQS_BOARD_UNKNOWN));
        CHECK(b.sys->link.online() == right);
        if (right) continue;
        CHECK(b.sys->link.fault() == C3Link::Fault::WrongBoard);
        for (int k = 0; k < 2; k++) {               // and no amount of insisting starts it
            b.sys->pump.set_main(true);
            b.ms(4000);
        }
        // Not even the enable line and a start of its own
        plant.enable_master = true;
        for (int k = 0; k < 40000; k++) plant.step_50us();
        CHECK(b.starts == 0 && !plant.gates && !plant.relay_cmd && plant.max_rms_a == 0);
    }
    // Neither board takes the other's parameters
    aqs_params_t p1 = c1_params(4), p3;
    aqs_params_default(&p3, AQS_BOARD_C3);
    CHECK(aqs_params_valid(&p1, AQS_BOARD_C1) && !aqs_params_valid(&p1, AQS_BOARD_C3));
    CHECK(aqs_params_valid(&p3, AQS_BOARD_C3) && !aqs_params_valid(&p3, AQS_BOARD_C1));
    CHECK(!aqs_params_valid(&p3, AQS_BOARD_UNKNOWN));
    p1 = c1_params(17);
    CHECK(!aqs_params_valid(&p1, AQS_BOARD_C1));
}

static void test_c1_measurement()
{
    for (double hz : { 49.5, 50.0, 60.0 }) for (double phase0 : { 0.3, 2.5 }) {
        Plant p = c1_plant();
        p.hz = hz;
        p.phase0 = phase0;
        p.rated_a = 10;
        const aqs_params_t par = c1_params(10);
        Bench b(&par, p);
        b.run_up();
        CHECK(b.state() == AQS_STATE_RUN);
        const aqs_telemetry_t &t = b.sys->link.telemetry();
        CHECK(fabs(t.frequency_cHz - hz * 100) < 10);
        CHECK(fabs(t.voltage_dV[0] - 2300) < 46);
        CHECK(fabs(t.current_cA[0] / 100.0 - plant.rms[0]) < 0.3);
        CHECK(!t.voltage_dV[1] && !t.voltage_dV[2] && !t.current_cA[1] && !t.current_cA[2]);
        CHECK(!(b.sys->link.status().flags & AQS_FLAG_REVERSED));
    }
}

// The gates must follow the mains: the angle that the single-phase PLL gives
static void test_c1_firing_angle()
{
    for (double hz : { 50.0, 60.0 }) {
        static power_meas_t pm;
        aqs_params_t p = c1_params(10);
        pm_init(&pm, 1, 1655);
        double worst = 0;
        for (int n = 0; n < 40000; n++) {
            const double w = 2 * M_PI * hz * n / 20000.0 + 2.0;
            uint16_t raw[PM_CHANNELS];
            for (uint16_t &r : raw) r = (uint16_t)(rand() % 4096);
            raw[PM_V1] = (uint16_t)lround(2060 + 1352 * sin(w) + rand() % 7 - 3);
            raw[PM_I1] = 2110;
            raw[PM_VREF] = 1504;
            pm_sample(&pm, raw);
            pm_process(&pm, &p);
            if (n > 20000) worst = std::max(worst, fabs(remainder((pm.theta / 4294967296.0 - w / (2 * M_PI)) * 360, 360)));
        }
        printf("    %g Hz: worst angle error %.2f degrees\n", hz, worst);
        CHECK(pm.result.locked && worst < 3.0);     // theta is a sample ahead here: 1 degree of it
    }
    for (int deg = 26; deg <= 140; deg++) for (int a = 0; a < 360; a++) {
        const uint8_t g = firing_gates(GATES_PHASE, 1, PM_DEG(a), PM_DEG(deg), false);
        CHECK(g == (a % 180 >= deg && a % 180 < 170));
    }
    CHECK(firing_gates(GATES_FULL, 1, 123, 0, false) == 1 && firing_gates(GATES_OFF, 1, 123, 0, false) == 0);
}

static void test_c1_cycle()
{
    for (int rated : { 2, 10, 16 }) {
        const aqs_params_t p = c1_params(rated);
        Bench b(&p, c1_plant(rated));
        b.ms(1500);
        CHECK(b.sys->link.board() == AQS_BOARD_C1 && b.sys->link.can_start());
        b.sys->pump.set_main(true);
        b.ms(4500);
        printf("    %d A motor: peak RMS %.1f A, state %d, faults 0x%x, heat %u %%\n", rated, plant.max_rms_a,
               b.state(), b.sys->link.c3_faults(), b.sys->link.telemetry().overload_pct);
        CHECK(b.state() == AQS_STATE_RUN && plant.relay_closed && !plant.gates && plant.speed > 0.9);
        CHECK(plant.max_rms_a < 3.0 * rated);
        b.pressure = 3.6f;
        b.ms(1000);
        CHECK(b.all_off() && b.state() == AQS_STATE_IDLE && !plant.arc && !b.sys->pump.error());
    }
}

static void test_c1_faults()
{
    const aqs_params_t p = c1_params(16);
    const auto trips = [&](const char *what, const Act &brk, uint16_t fault, int ms) {
        Bench b(&p, c1_plant(16));
        b.run_up();
        CHECK(b.state() == AQS_STATE_RUN);
        brk(b);
        b.ms(ms);
        printf("    %s: faults 0x%x\n", what, b.sys->link.c3_faults());
        CHECK(b.all_off() && b.sys->pump.latched() && (b.sys->link.c3_faults() & fault));
        CHECK(!plant.arc);
    };
    // 6 x 16 A is beyond the sensor: still a jam, and still within half a second
    trips("jam", [](Bench &) { plant.jammed = true; }, AQS_FAULT_LOCKED_ROTOR, 600);
    trips("mains gone", [](Bench &) { plant.volts[0] = 0; }, AQS_FAULT_PHASE_LOSS, 600);
    trips("low voltage", [](Bench &) { plant.volts[0] = 180; }, AQS_FAULT_VOLTAGE, 1500);
    trips("relays open", [](Bench &) { plant.stuck_open_relay = 0; plant.relay_closed = false; }, AQS_FAULT_BYPASS, 600);
    trips("enable lost", [](Bench &) { plant.enable_master = false; plant.step_50us(); plant.step_50us(); plant.arc = false; },
          AQS_FAULT_ENABLE_LOST, 600);
    {   Plant q = c1_plant(16);
        q.jammed = true;
        Bench b(&p, q);
        b.run_up();
        b.ms(1500);
        CHECK(b.all_off() && b.sys->pump.latched()); }
    {   Plant q = c1_plant(16);
        q.motor_connected = false;
        Bench b(&p, q);
        b.run_up();
        CHECK(b.all_off() && (b.sys->link.c3_faults() & AQS_FAULT_NO_MOTOR)); }
    {   Plant q = c1_plant(16);             // a welded relay runs the motor by itself: reported at once
        q.welded_relay = 0;
        Bench b(&p, q);
        b.ms(2500);
        CHECK((b.sys->link.c3_faults() & AQS_FAULT_CURRENT_OFF) && !b.sys->link.can_start()); }
    {   const aqs_params_t too_much = c1_params(17);
        Bench b(&too_much, c1_plant(16));
        b.run_up();
        CHECK(b.starts == 0 && b.sys->link.fault() == C3Link::Fault::BadParams); }
}

static void test_c1_triac_heat()
{
    aqs_params_t p = c1_params(16);
    p.ramp_max_ms = 15000;
    p.overload_class_s = 20;
    Plant q = c1_plant(16);
    q.jammed = true;
    Bench b(&p, q);
    b.ms(1500);
    b.sys->pump.set_main(true);
    int on = 0;
    for (; on < 14000 && !b.sys->pump.latched(); on += 10) b.ms(10);
    printf("    jammed 16 A motor: tripped after %.1f s, faults 0x%x, peak RMS %.1f A\n", on / 1000.0,
           b.sys->link.c3_faults(), plant.max_rms_a);
    CHECK(b.sys->link.c3_faults() == AQS_FAULT_OVERLOAD && on < 12000);
}

int main(int argc, char **argv)
{
    const struct { const char *name; void (*fn)(); } all[] = {
#define T(f) { #f, f }
        T(test_crc_and_frames), T(test_messages_roundtrip), T(test_measurement), T(test_firing_overlap),
        T(test_normal_cycle), T(test_reversed_supply_and_60hz), T(test_faults_at_start),
        T(test_faults_while_running), T(test_faults_seen_by_the_esp32), T(test_power_cut_is_remembered), T(test_dips_while_running),
        T(test_trips_without_arc), T(test_one_welded_path), T(test_triac_heat), T(test_esp_restart), T(test_c3_dies),
        T(test_enable_glitch), T(test_noise_on_the_line), T(test_stop_during_ramp), T(test_manual_mode),
        T(test_leaving_manual_stops), T(test_monitor_never_drives), T(test_bad_parameters),
        T(test_five_amp_motor), T(test_board_temperature),
        T(test_which_board), T(test_c1_measurement), T(test_c1_firing_angle), T(test_c1_cycle), T(test_c1_faults),
        T(test_c1_triac_heat),
    };
    // An argument picks tests by name, or "2/4" the second of four parts
    unsigned part = 0, parts = 0, index = 0;
    const bool split = argc > 1 && sscanf(argv[1], "%u/%u", &part, &parts) == 2 && parts;
    for (const auto &t : all) {
        if (split ? index++ % parts != part % parts : argc > 1 && !strstr(t.name, argv[1])) continue;
        const int before = failures;
        current = t.name;
        srand(1);
        printf("%s\n", t.name);
        fflush(stdout);
        t.fn();
        printf("  %s\n", failures == before ? "ok" : "FAILED");
    }
    printf("%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
