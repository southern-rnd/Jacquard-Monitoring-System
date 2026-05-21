#include <WiFi.h>
#include "mqtt_client.h"
#include "esp_crt_bundle.h"
#include <PZEM004Tv30.h>

// ── WiFi ──────────────────────────────────────────────────────────────────────
const char* ssid     = "Nijhu";
const char* password = "Naima0183";

// ── MQTT broker (WSS) ─────────────────────────────────────────────────────────
const char* mqtt_uri      = "wss://mosquitto.siot.solutions:443/mqtt";
const char* mqtt_username = "nodered";
const char* mqtt_password = "I8bQQE68DukHk8XWzjIerlPM";
const char* publish_topic = "sensor/pzem";

// ── PZEM ──────────────────────────────────────────────────────────────────────
#define PZEM_RX_PIN 13
#define PZEM_TX_PIN 12
PZEM004Tv30 pzem(Serial2, PZEM_RX_PIN, PZEM_TX_PIN);

// ── State ─────────────────────────────────────────────────────────────────────
static esp_mqtt_client_handle_t mqtt_client = nullptr;
static volatile bool mqttConnected = false;

// ── MQTT event handler ────────────────────────────────────────────────────────
static void mqtt_event_handler(void* /*args*/, esp_event_base_t /*base*/,
                                int32_t event_id, void* event_data)
{
    auto* event = static_cast<esp_mqtt_event_handle_t>(event_data);

    switch (static_cast<esp_mqtt_event_id_t>(event_id)) {

        case MQTT_EVENT_CONNECTED:
            Serial.println("✅ Connected to MQTT broker");
            mqttConnected = true;
            break;

        case MQTT_EVENT_DISCONNECTED:
            Serial.println("❌ Disconnected from MQTT broker");
            mqttConnected = false;
            break;

        case MQTT_EVENT_ERROR:
            Serial.println("⚠️  MQTT error");
            if (event->error_handle->error_type == MQTT_ERROR_TYPE_TCP_TRANSPORT) {
                Serial.printf("   ESP-TLS error : 0x%x\n",
                              event->error_handle->esp_tls_last_esp_err);
                Serial.printf("   MbedTLS stack : 0x%x\n",
                              event->error_handle->esp_tls_stack_err);
                Serial.printf("   Cert verify   : 0x%x\n",
                              event->error_handle->esp_tls_cert_verify_flags);
            }
            break;

        default:
            break;
    }
}

// ── Connect to MQTT ───────────────────────────────────────────────────────────
void connectToMqtt()
{
    Serial.println("Connecting to MQTT broker over WSS…");

    esp_mqtt_client_config_t cfg = {};
    cfg.broker.address.uri                            = mqtt_uri;
    cfg.broker.verification.crt_bundle_attach         = esp_crt_bundle_attach;
    cfg.credentials.username                          = mqtt_username;
    cfg.credentials.authentication.password           = mqtt_password;
    cfg.session.keepalive                             = 60;

    mqtt_client = esp_mqtt_client_init(&cfg);
    esp_mqtt_client_register_event(mqtt_client, MQTT_EVENT_ANY,
                                   mqtt_event_handler, nullptr);
    esp_mqtt_client_start(mqtt_client);
}

// ── Read PZEM and publish ─────────────────────────────────────────────────────
void readAndPublish()
{
    float voltage   = pzem.voltage();
    float current   = pzem.current();
    float power     = pzem.power();
    float energy    = pzem.energy();
    float frequency = pzem.frequency();
    float pf        = pzem.pf();

    // Always print to Serial for local debugging
    if (isnan(voltage) || isnan(current) || isnan(power) ||
        isnan(energy)  || isnan(frequency) || isnan(pf))
    {
        Serial.println("⚠️  PZEM read error — check wiring / address");
        return;   // don't publish bad data
    }

    Serial.printf("V: %.1fV  I: %.3fA  P: %.1fW  E: %.3fkWh  F: %.1fHz  PF: %.2f\n",
                  voltage, current, power, energy, frequency, pf);

    if (!mqttConnected) {
        Serial.println("   (MQTT not connected — skipping publish)");
        return;
    }

    // Build compact JSON payload
    char payload[200];
    snprintf(payload, sizeof(payload),
        "{\"voltage\":%.1f,\"current\":%.3f,\"power\":%.1f,"
        "\"energy\":%.3f,\"frequency\":%.1f,\"pf\":%.2f,\"ts\":%lu}",
        voltage, current, power, energy, frequency, pf, millis());

    int msg_id = esp_mqtt_client_publish(
        mqtt_client, publish_topic, payload,
        0,   // len=0 → strlen
        1,   // QoS 1
        0    // retain = false
    );

    if (msg_id >= 0)
        Serial.printf("📤 Published (msg_id=%d): %s\n", msg_id, payload);
    else
        Serial.println("⚠️  Publish failed");
}

// ── Setup ─────────────────────────────────────────────────────────────────────
void setup()
{
    Serial.begin(115200);
    Serial2.begin(9600);
    Serial.println("ESP32-S3 PZEM-004T + MQTT starting…");

    // Connect WiFi
    WiFi.begin(ssid, password);
    Serial.print("Connecting to WiFi");
    while (WiFi.status() != WL_CONNECTED) {
        delay(500);
        Serial.print(".");
    }
    Serial.printf("\nWiFi connected — IP: %s\n",
                  WiFi.localIP().toString().c_str());

    connectToMqtt();
}

// ── Loop ──────────────────────────────────────────────────────────────────────
void loop()
{
    static unsigned long lastRead = 0;
    const unsigned long interval  = 5000;   // publish every 5 seconds

    if (millis() - lastRead >= interval) {
        readAndPublish();
        lastRead = millis();
    }
}