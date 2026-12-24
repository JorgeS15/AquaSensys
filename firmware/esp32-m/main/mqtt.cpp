#include "mqtt.hpp"

#include <atomic>
#include <string>
#include "app.hpp"
#include "control.hpp"
#include "esp_log.h"
#include "esp_mac.h"
#include "mqtt_client.h"
#include "storage.hpp"
#include "updates.hpp"

static const char *TAG = "mqtt";
static esp_mqtt_client_handle_t client;
static std::atomic<bool> connected{false};
static std::string id, base, availability;     // base: "homeassistant/<id>/"

static void publish(const std::string &topic, const std::string &payload)
{
    if (connected) esp_mqtt_client_enqueue(client, topic.c_str(), payload.c_str(), (int)payload.size(), 0, 1, true);
}

static void publish(const std::string &topic, const JsonDocument &doc)
{
    std::string s;
    serializeJson(doc, s);
    publish(topic, s);
}

// ---- Discovery ----------------------------------------------------------------
static std::string config_topic(const char *component, const char *object)
{
    return std::string("homeassistant/") + component + "/" + id + "_" + object + "/config";
}

static void remove(const char *component, const char *object) { publish(config_topic(component, object), std::string()); }

static JsonDocument entity(const char *object, const char *name, const char *icon)
{
    JsonDocument d;
    d["name"] = name;
    d["unique_id"] = id + "_" + object;
    if (icon) d["icon"] = icon;
    d["availability_topic"] = availability;
    JsonDocument dev;
    json_device(dev);
    JsonObject o = d["device"].to<JsonObject>();
    o["identifiers"] = id;
    o["name"] = dev["name"];
    o["manufacturer"] = "JorgeS15";
    o["model"] = dev["model"];
    o["sw_version"] = app_version();
    return d;
}

static void sensor(const char *object, const char *name, const char *unit, const char *device_class,
                   const char *icon, const char *key, bool measurement = false)
{
    JsonDocument d = entity(object, name, icon);
    d["state_topic"] = base + "state";
    d["value_template"] = std::string("{{ value_json.") + key + " }}";
    if (unit) d["unit_of_measurement"] = unit;
    if (device_class) d["device_class"] = device_class;
    if (measurement) d["state_class"] = "measurement";
    publish(config_topic("sensor", object), d);
}

static void binary(const char *object, const char *name, const char *icon, const char *key)
{
    JsonDocument d = entity(object, name, icon);
    d["state_topic"] = base + "state";
    d["value_template"] = std::string("{{ value_json.") + key + " }}";
    d["payload_on"] = "ON";
    d["payload_off"] = "OFF";
    d["device_class"] = "problem";
    publish(config_topic("binary_sensor", object), d);
}

static void control_switch(const char *object, const char *name, const char *icon)
{
    JsonDocument d = entity(object, name, icon);
    d["state_topic"] = base + "state";
    d["command_topic"] = base + object + "/set";
    d["value_template"] = std::string("{{ value_json.") + object + " }}";
    d["payload_on"] = d["state_on"] = "ON";
    d["payload_off"] = d["state_off"] = "OFF";
    publish(config_topic("switch", object), d);
}

static void button(const char *object, const char *name, const char *icon, const char *topic)
{
    JsonDocument d = entity(object, name, icon);
    d["command_topic"] = base + topic;
    d["payload_press"] = "PRESS";
    publish(config_topic("button", object), d);
}

static void discovery()
{
    const Config c = config_get();
    const bool dual = c.dual_pressure_sensors, ctl = config_is_controller(c);

    sensor("pressure", dual ? "Pressure In" : "Pressure", "bar", "pressure", "mdi:gauge", "pressure", true);
    if (dual) {
        sensor("pressure_out", "Pressure Out", "bar", "pressure", "mdi:gauge", "pressure_out", true);
        sensor("filter_dp", "Filter Pressure Drop", "bar", "pressure", "mdi:filter", "filter_dp", true);
    } else {
        remove("sensor", "pressure_out");
        remove("sensor", "filter_dp");
    }
    if (dual && c.filter_alarm_enabled) binary("filter_clogged", "Filter Clogged", "mdi:filter-remove", "filter_clogged");
    else remove("binary_sensor", "filter_clogged");
    sensor("temperature", "Temperature", "°C", "temperature", "mdi:thermometer", "temperature", true);
    sensor("flow", "Flow Rate", "L/min", "volume_flow_rate", "mdi:water", "flow", true);
    sensor("uptime", "Uptime", "s", "duration", "mdi:clock-outline", "uptime");
    sensor("heap", "Free Memory", "bytes", nullptr, "mdi:memory", "free_heap");
    sensor("wifi_strength", "WiFi Signal", "dBm", "signal_strength", "mdi:wifi", "wifi_rssi");
    sensor("reset_reason", "Last Reset Reason", nullptr, nullptr, "mdi:restart-alert", "reset_reason");
    sensor("fault", "Fault", nullptr, nullptr, "mdi:alert-circle-outline", "fault");

    // v3 had the error as a switch on a Controller. It is read-only now:
    // turning Main Power on is what clears a fault.
    binary("error", "System Error", "mdi:alert", "error");
    remove("switch", "error");
    if (ctl) {
        control_switch("motor", "Pump Motor", "mdi:pump");
        control_switch("main", "Main Power", "mdi:power");
        control_switch("override", "Manual Override", "mdi:account-wrench");
        sensor("current", "Motor Current", "A", "current", "mdi:current-ac", "current", true);
        sensor("voltage", "Mains Voltage", "V", "voltage", "mdi:sine-wave", "voltage", true);
        sensor("c3_temperature", "Control Board Temperature", "°C", "temperature", "mdi:thermometer", "c3_temperature", true);
    } else {
        for (const char *o : { "motor", "main", "override" }) remove("switch", o);
        for (const char *o : { "current", "voltage", "c3_temperature" }) remove("sensor", o);
    }
    button("reboot", "Reboot Device", "mdi:restart", "reboot/set");
    button("update_check", "Check for Firmware Update", "mdi:update", "update/check");

    JsonDocument d = entity("firmware", "Firmware", nullptr);
    d["device_class"] = "firmware";
    d["state_topic"] = base + "update/state";
    d["command_topic"] = base + "update/install";
    d["payload_install"] = "install";
    publish(config_topic("update", "firmware"), d);
}

// ---- Commands -----------------------------------------------------------------
static void on_message(const std::string &topic, const std::string &msg, bool retained)
{
    // A message the broker kept from who knows when must not start a pump
    if (retained || topic.compare(0, base.size(), base) != 0) return;
    const std::string what = topic.substr(base.size());
    const bool on = msg == "ON";
    if (!on && msg != "OFF" && msg != "PRESS" && msg != "install") return;
    ESP_LOGI(TAG, "%s: %s", what.c_str(), msg.c_str());

    if (what == "reboot/set") { if (msg == "PRESS") app_restart(); }
    else if (what == "update/check") updates_request_check();
    else if (what == "update/install") {
        std::string why;
        if (msg == "install" && !updates_request_install(why)) ESP_LOGW(TAG, "update refused: %s", why.c_str());
    }
    else if (what == "main/set") control_command(on ? Command::MainOn : Command::MainOff);
    else if (what == "override/set") control_command(on ? Command::ManualOn : Command::ManualOff);
    else if (what == "motor/set") control_command(on ? Command::MotorOn : Command::MotorOff);
}

static void on_event(void *, esp_event_base_t, int32_t event, void *data)
{
    auto *e = (esp_mqtt_event_handle_t)data;
    switch ((esp_mqtt_event_id_t)event) {
    case MQTT_EVENT_CONNECTED:
        connected = true;
        ESP_LOGI(TAG, "connected");
        publish(availability, std::string("online"));
        for (const char *t : { "reboot/set", "update/install", "update/check" })
            esp_mqtt_client_subscribe_single(client, (base + t).c_str(), 1);
        if (config_is_controller(config_get()))
            for (const char *t : { "motor/set", "override/set", "main/set" })
                esp_mqtt_client_subscribe_single(client, (base + t).c_str(), 1);
        discovery();
        mqtt_publish_update();
        break;
    case MQTT_EVENT_DISCONNECTED:
        connected = false;
        break;
    case MQTT_EVENT_DATA:
        if (e->data_len == e->total_data_len && e->data_len <= 64 && e->topic_len > 0)
            on_message(std::string(e->topic, e->topic_len), std::string(e->data, e->data_len), e->retain);
        break;
    default:
        break;
    }
}

void mqtt_begin()
{
    const Config c = config_get();
    if (!config_mqtt_ready(c)) return;
    id = config_device_id(c);
    base = "homeassistant/" + id + "/";
    availability = base + "availability";
    // Unique per board: two sessions with one id throw each other out in turn
    uint8_t m[6];
    esp_read_mac(m, ESP_MAC_WIFI_STA);
    char tail[8];
    snprintf(tail, sizeof tail, "-%02x%02x%02x", m[3], m[4], m[5]);
    const std::string client_id = id + tail;

    esp_mqtt_client_config_t cfg = {};      // the client keeps its own copies
    cfg.broker.address.hostname = c.mqtt_server.c_str();
    cfg.broker.address.port = (uint32_t)c.mqtt_port;
    cfg.broker.address.transport = MQTT_TRANSPORT_OVER_TCP;
    cfg.credentials.client_id = client_id.c_str();
    cfg.credentials.username = c.mqtt_user.c_str();
    cfg.credentials.authentication.password = c.mqtt_password.c_str();
    cfg.session.last_will.topic = availability.c_str();
    cfg.session.last_will.msg = "offline";
    cfg.session.last_will.retain = 1;
    cfg.session.keepalive = 15;
    cfg.buffer.size = 1024;
    cfg.outbox.limit = 24 * 1024;
    client = esp_mqtt_client_init(&cfg);
    if (!client) return;
    esp_mqtt_client_register_event(client, MQTT_EVENT_ANY, on_event, nullptr);
    esp_mqtt_client_start(client);
}

bool mqtt_connected() { return connected; }

void mqtt_publish_state()
{
    if (!connected || esp_mqtt_client_get_outbox_size(client) > 12 * 1024) return;
    JsonDocument d;
    json_mqtt(d);
    publish(base + "state", d);
}

void mqtt_publish_update()
{
    if (!connected) return;
    JsonDocument d;
    updates_mqtt(d);
    publish(base + "update/state", d);
}
