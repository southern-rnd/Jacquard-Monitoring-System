#include <WiFi.h>
#include <WebServer.h>
#include <LittleFS.h>
#include "mqtt_client.h"
#include "esp_crt_bundle.h"
#include <PZEM004Tv30.h>

// ── WiFi (Station) ────────────────────────────────────────────────────────────
const char* ssid     = "Abrar";
const char* password = "@@@@@@@@";

// ── WiFi (Access Point) ───────────────────────────────────────────────────────
const char* ap_ssid     = "PZEM-Monitor";
const char* ap_password = "pzem1234";

// ── MQTT broker (WSS) ─────────────────────────────────────────────────────────
const char* mqtt_uri      = "wss://mosquitto.siot.solutions:443/mqtt";
const char* mqtt_username = "nodered";
const char* mqtt_password = "I8bQQE68DukHk8XWzjIerlPM";
const char* publish_topic = "sensor/pzem";

// ── PZEM ──────────────────────────────────────────────────────────────────────
#define PZEM_RX_PIN 13
#define PZEM_TX_PIN 12
PZEM004Tv30 pzem(Serial2, PZEM_RX_PIN, PZEM_TX_PIN);

// ── CSV file path in LittleFS ─────────────────────────────────────────────────
#define CSV_PATH      "/pzem_log.csv"
#define CSV_MAX_BYTES 400000   // ~400 KB safety cap → wipe & restart when hit

// ── Web server ────────────────────────────────────────────────────────────────
WebServer server(80);

// ── Latest readings ───────────────────────────────────────────────────────────
struct PzemData {
    float voltage = 0, current = 0, power = 0;
    float energy  = 0, frequency = 0, pf   = 0;
    unsigned long ts = 0;
    bool valid = false;
} latest;

// ── State ─────────────────────────────────────────────────────────────────────
static esp_mqtt_client_handle_t mqtt_client = nullptr;
static volatile bool mqttConnected = false;
static unsigned long recordCount   = 0;   // rows written this session

// ═════════════════════════════════════════════════════════════════════════════
//  LittleFS helpers
// ═════════════════════════════════════════════════════════════════════════════

void initFS() {
    if (!LittleFS.begin(true)) {   // true = format on first use
        Serial.println("❌ LittleFS mount failed");
        return;
    }
    Serial.println("✅ LittleFS mounted");

    // Write CSV header if file is new/empty
    if (!LittleFS.exists(CSV_PATH)) {
        File f = LittleFS.open(CSV_PATH, "w");
        if (f) {
            f.println("uptime_ms,voltage_V,current_A,power_W,energy_kWh,frequency_Hz,pf");
            f.close();
            Serial.println("📄 CSV created with header");
        }
    } else {
        Serial.printf("📄 Existing CSV found (%u bytes)\n",
                      (unsigned)LittleFS.open(CSV_PATH, "r").size());
    }
}

void appendCSV(const PzemData& d) {
    // Cap check — rotate file when too large
    {
        File f = LittleFS.open(CSV_PATH, "r");
        if (f && f.size() >= CSV_MAX_BYTES) {
            f.close();
            LittleFS.remove(CSV_PATH);
            File nf = LittleFS.open(CSV_PATH, "w");
            if (nf) {
                nf.println("uptime_ms,voltage_V,current_A,power_W,energy_kWh,frequency_Hz,pf");
                nf.close();
            }
            Serial.println("⚠️  CSV cap reached — file rotated");
        } else if (f) {
            f.close();
        }
    }

    File f = LittleFS.open(CSV_PATH, "a");
    if (!f) { Serial.println("❌ CSV open for append failed"); return; }

    char row[120];
    snprintf(row, sizeof(row), "%lu,%.1f,%.3f,%.1f,%.3f,%.1f,%.2f",
             d.ts, d.voltage, d.current, d.power, d.energy, d.frequency, d.pf);
    f.println(row);
    f.close();
    recordCount++;
    Serial.printf("💾 CSV row #%lu saved\n", recordCount);
}

// ═════════════════════════════════════════════════════════════════════════════
//  HTML dashboard
// ═════════════════════════════════════════════════════════════════════════════
const char* html_page = R"rawhtml(
<!DOCTYPE html><html lang="en"><head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>PZEM Monitor</title>
<style>
  @import url('https://fonts.googleapis.com/css2?family=Share+Tech+Mono&family=Barlow:wght@300;600&display=swap');
  :root{
    --bg:#0d0f14;--panel:#151920;--border:#1e2530;
    --accent:#00e5a0;--warn:#f0a500;--text:#c8d0dc;--dim:#4a5568;--danger:#e05a5a;
  }
  *{box-sizing:border-box;margin:0;padding:0}
  body{background:var(--bg);color:var(--text);font-family:'Barlow',sans-serif;min-height:100vh;padding:24px 16px;}
  header{display:flex;align-items:center;gap:14px;margin-bottom:28px;}
  .dot{width:10px;height:10px;border-radius:50%;background:var(--accent);
       box-shadow:0 0 8px var(--accent);animation:blink 1.6s ease-in-out infinite;}
  @keyframes blink{0%,100%{opacity:1}50%{opacity:.3}}
  h1{font-size:1.25rem;font-weight:600;letter-spacing:.08em;text-transform:uppercase;}
  .subtitle{font-size:.75rem;color:var(--dim);font-family:'Share Tech Mono',monospace;margin-top:2px;}
  .grid{display:grid;grid-template-columns:repeat(auto-fill,minmax(160px,1fr));gap:14px;}
  .card{background:var(--panel);border:1px solid var(--border);border-radius:10px;
        padding:18px 16px;position:relative;overflow:hidden;}
  .card::before{content:'';position:absolute;top:0;left:0;width:3px;height:100%;background:var(--accent);}
  .card.warn::before{background:var(--warn);}
  .label{font-size:.68rem;text-transform:uppercase;letter-spacing:.1em;
         color:var(--dim);font-family:'Share Tech Mono',monospace;margin-bottom:10px;}
  .value{font-size:2rem;font-family:'Share Tech Mono',monospace;color:var(--accent);line-height:1;}
  .card.warn .value{color:var(--warn);}
  .unit{font-size:.75rem;color:var(--dim);margin-top:4px;font-family:'Share Tech Mono',monospace;}

  /* ── Storage bar ──────────────────────────────────────────────── */
  .storage{margin-top:22px;background:var(--panel);border:1px solid var(--border);
           border-radius:10px;padding:16px;}
  .storage-header{display:flex;justify-content:space-between;align-items:center;
                  font-family:'Share Tech Mono',monospace;font-size:.75rem;margin-bottom:10px;}
  .bar-track{height:8px;background:var(--border);border-radius:4px;overflow:hidden;}
  .bar-fill{height:100%;background:var(--accent);border-radius:4px;
            transition:width .6s ease;width:0%;}
  .bar-fill.hi{background:var(--warn);}
  .bar-fill.full{background:var(--danger);}
  .storage-meta{display:flex;gap:20px;margin-top:8px;font-family:'Share Tech Mono',monospace;
                font-size:.7rem;color:var(--dim);flex-wrap:wrap;}

  /* ── Action buttons ───────────────────────────────────────────── */
  .actions{display:flex;gap:12px;margin-top:18px;flex-wrap:wrap;}
  .btn{padding:10px 20px;border-radius:7px;border:none;cursor:pointer;
       font-family:'Share Tech Mono',monospace;font-size:.8rem;font-weight:600;
       letter-spacing:.05em;text-decoration:none;display:inline-flex;
       align-items:center;gap:6px;transition:opacity .2s;}
  .btn:hover{opacity:.8;}
  .btn-dl{background:var(--accent);color:#0d0f14;}
  .btn-clr{background:transparent;color:var(--danger);border:1px solid var(--danger);}

  /* ── Footer ───────────────────────────────────────────────────── */
  .footer{margin-top:20px;font-size:.72rem;color:var(--dim);
          font-family:'Share Tech Mono',monospace;display:flex;gap:20px;flex-wrap:wrap;}
  .status-ok{color:var(--accent);}
  .status-err{color:var(--danger);}

  /* ── Toast ────────────────────────────────────────────────────── */
  #toast{position:fixed;bottom:24px;left:50%;transform:translateX(-50%);
         background:#1e2530;color:var(--text);padding:10px 20px;border-radius:8px;
         font-family:'Share Tech Mono',monospace;font-size:.8rem;
         opacity:0;transition:opacity .3s;pointer-events:none;}
  #toast.show{opacity:1;}
</style>
</head><body>

<header>
  <div class="dot"></div>
  <div>
    <h1>PZEM-004T Live Monitor</h1>
    <div class="subtitle">ESP32-S3 &nbsp;|&nbsp; refreshes every 5 s &nbsp;|&nbsp; CSV logging active</div>
  </div>
</header>

<!-- Sensor cards -->
<div class="grid">
  <div class="card"><div class="label">Voltage</div><div class="value" id="v">—</div><div class="unit">V</div></div>
  <div class="card"><div class="label">Current</div><div class="value" id="i">—</div><div class="unit">A</div></div>
  <div class="card warn"><div class="label">Active Power</div><div class="value" id="p">—</div><div class="unit">W</div></div>
  <div class="card"><div class="label">Energy</div><div class="value" id="e">—</div><div class="unit">kWh</div></div>
  <div class="card"><div class="label">Frequency</div><div class="value" id="f">—</div><div class="unit">Hz</div></div>
  <div class="card"><div class="label">Power Factor</div><div class="value" id="pf">—</div><div class="unit">&nbsp;</div></div>
</div>

<!-- Storage panel -->
<div class="storage">
  <div class="storage-header">
    <span>💾 FLASH STORAGE</span>
    <span id="pct">—%</span>
  </div>
  <div class="bar-track"><div class="bar-fill" id="bar"></div></div>
  <div class="storage-meta">
    <span>Used: <span id="used">—</span></span>
    <span>Free: <span id="free">—</span></span>
    <span>Total: <span id="total">—</span></span>
    <span>Rows: <span id="rows">—</span></span>
  </div>
</div>

<!-- Action buttons -->
<div class="actions">
  <a class="btn btn-dl" href="/download" download="pzem_log.csv">⬇ Download CSV</a>
  <button class="btn btn-clr" onclick="clearCSV()">🗑 Clear CSV</button>
</div>

<div class="footer">
  <span>MQTT: <span id="mqtt">—</span></span>
  <span>Last update: <span id="ts">—</span></span>
</div>

<div id="toast"></div>

<script>
function fmt(b){
  if(b<1024)return b+'B';
  if(b<1048576)return (b/1024).toFixed(1)+'KB';
  return (b/1048576).toFixed(2)+'MB';
}
function toast(msg){
  const t=document.getElementById('toast');
  t.textContent=msg; t.classList.add('show');
  setTimeout(()=>t.classList.remove('show'),2800);
}
async function refresh(){
  try{
    const r=await fetch('/data');
    const d=await r.json();
    document.getElementById('v').textContent  = d.voltage.toFixed(1);
    document.getElementById('i').textContent  = d.current.toFixed(3);
    document.getElementById('p').textContent  = d.power.toFixed(1);
    document.getElementById('e').textContent  = d.energy.toFixed(3);
    document.getElementById('f').textContent  = d.frequency.toFixed(1);
    document.getElementById('pf').textContent = d.pf.toFixed(2);
    const mqtt=document.getElementById('mqtt');
    mqtt.textContent=d.mqtt?'Connected':'Disconnected';
    mqtt.className=d.mqtt?'status-ok':'status-err';
    document.getElementById('ts').textContent=new Date().toLocaleTimeString();

    // Storage bar
    const pct=d.fs_total>0?Math.round(d.fs_used/d.fs_total*100):0;
    document.getElementById('pct').textContent=pct+'%';
    document.getElementById('used').textContent=fmt(d.fs_used);
    document.getElementById('free').textContent=fmt(d.fs_free);
    document.getElementById('total').textContent=fmt(d.fs_total);
    document.getElementById('rows').textContent=d.csv_rows;
    const bar=document.getElementById('bar');
    bar.style.width=pct+'%';
    bar.className='bar-fill'+(pct>=90?' full':pct>=70?' hi':'');
  }catch(e){
    document.getElementById('ts').textContent='fetch error';
  }
}
async function clearCSV(){
  if(!confirm('Delete all logged CSV data?')) return;
  const r=await fetch('/clear',{method:'POST'});
  const t=await r.text();
  toast(t);
  refresh();
}
refresh();
setInterval(refresh,5000);
</script>
</body></html>
)rawhtml";

// ═════════════════════════════════════════════════════════════════════════════
//  Web routes
// ═════════════════════════════════════════════════════════════════════════════

void handleRoot() {
    server.send(200, "text/html", html_page);
}

void handleData() {
    // Filesystem stats
    size_t total = LittleFS.totalBytes();
    size_t used  = LittleFS.usedBytes();
    size_t free_ = total - used;

    // CSV row count (cheap: use recordCount session counter)
    char json[400];
    if (latest.valid) {
        snprintf(json, sizeof(json),
            "{\"voltage\":%.1f,\"current\":%.3f,\"power\":%.1f,"
            "\"energy\":%.3f,\"frequency\":%.1f,\"pf\":%.2f,"
            "\"ts\":%lu,\"mqtt\":%s,"
            "\"fs_total\":%u,\"fs_used\":%u,\"fs_free\":%u,\"csv_rows\":%lu}",
            latest.voltage, latest.current, latest.power,
            latest.energy, latest.frequency, latest.pf,
            latest.ts, mqttConnected ? "true" : "false",
            (unsigned)total, (unsigned)used, (unsigned)free_, recordCount);
    } else {
        snprintf(json, sizeof(json),
            "{\"voltage\":0,\"current\":0,\"power\":0,"
            "\"energy\":0,\"frequency\":0,\"pf\":0,\"ts\":0,\"mqtt\":false,"
            "\"fs_total\":%u,\"fs_used\":%u,\"fs_free\":%u,\"csv_rows\":%lu}",
            (unsigned)total, (unsigned)used, (unsigned)free_, recordCount);
    }
    server.sendHeader("Access-Control-Allow-Origin", "*");
    server.send(200, "application/json", json);
}

// Stream CSV file straight from flash to browser
void handleDownload() {
    File f = LittleFS.open(CSV_PATH, "r");
    if (!f) {
        server.send(404, "text/plain", "CSV not found");
        return;
    }
    server.sendHeader("Content-Disposition", "attachment; filename=\"pzem_log.csv\"");
    server.sendHeader("Content-Length", String(f.size()));
    server.streamFile(f, "text/csv");
    f.close();
    Serial.println("📥 CSV downloaded via browser");
}

// Delete CSV and recreate with header
void handleClear() {
    LittleFS.remove(CSV_PATH);
    File f = LittleFS.open(CSV_PATH, "w");
    if (f) {
        f.println("uptime_ms,voltage_V,current_A,power_W,energy_kWh,frequency_Hz,pf");
        f.close();
    }
    recordCount = 0;
    Serial.println("🗑  CSV cleared via browser");
    server.send(200, "text/plain", "CSV cleared ✓");
}

// ═════════════════════════════════════════════════════════════════════════════
//  MQTT
// ═════════════════════════════════════════════════════════════════════════════
static void mqtt_event_handler(void*, esp_event_base_t,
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
                Serial.printf("   ESP-TLS  : 0x%x\n", event->error_handle->esp_tls_last_esp_err);
                Serial.printf("   MbedTLS  : 0x%x\n", event->error_handle->esp_tls_stack_err);
                Serial.printf("   Cert     : 0x%x\n", event->error_handle->esp_tls_cert_verify_flags);
            }
            break;
        default: break;
    }
}

void connectToMqtt() {
    Serial.println("Connecting to MQTT broker over WSS…");
    esp_mqtt_client_config_t cfg = {};
    cfg.broker.address.uri                    = mqtt_uri;
    cfg.broker.verification.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.credentials.username                  = mqtt_username;
    cfg.credentials.authentication.password   = mqtt_password;
    cfg.session.keepalive                     = 60;

    mqtt_client = esp_mqtt_client_init(&cfg);
    esp_mqtt_client_register_event(mqtt_client, MQTT_EVENT_ANY, mqtt_event_handler, nullptr);
    esp_mqtt_client_start(mqtt_client);
}

// ═════════════════════════════════════════════════════════════════════════════
//  Read PZEM → save CSV → publish MQTT
// ═════════════════════════════════════════════════════════════════════════════
void readAndPublish() {
    float v  = pzem.voltage();
    float i  = pzem.current();
    float p  = pzem.power();
    float e  = pzem.energy();
    float fr = pzem.frequency();
    float pf = pzem.pf();

    if (isnan(v)||isnan(i)||isnan(p)||isnan(e)||isnan(fr)||isnan(pf)) {
        Serial.println("⚠️  PZEM read error — check wiring / address");
        latest.valid = false;
        return;
    }

    // Update shared latest struct
    latest.voltage = v;  latest.current = i;
    latest.power   = p;  latest.energy  = e;
    latest.frequency = fr; latest.pf    = pf;
    latest.ts    = millis();
    latest.valid = true;

    Serial.printf("V:%.1fV  I:%.3fA  P:%.1fW  E:%.3fkWh  F:%.1fHz  PF:%.2f\n",
                  v, i, p, e, fr, pf);

    // ── Save to CSV ───────────────────────────────────────────────────────────
    appendCSV(latest);

    // ── Publish MQTT ──────────────────────────────────────────────────────────
    if (!mqttConnected) {
        Serial.println("   (MQTT not connected — skipping publish)");
        return;
    }

    char payload[200];
    snprintf(payload, sizeof(payload),
        "{\"voltage\":%.1f,\"current\":%.3f,\"power\":%.1f,"
        "\"energy\":%.3f,\"frequency\":%.1f,\"pf\":%.2f,\"ts\":%lu}",
        v, i, p, e, fr, pf, millis());

    int msg_id = esp_mqtt_client_publish(mqtt_client, publish_topic, payload, 0, 1, 0);
    if (msg_id >= 0)
        Serial.printf("📤 Published (msg_id=%d): %s\n", msg_id, payload);
    else
        Serial.println("⚠️  Publish failed");
}

// ═════════════════════════════════════════════════════════════════════════════
//  Setup
// ═════════════════════════════════════════════════════════════════════════════
void setup() {
    Serial.begin(115200);
    Serial2.begin(9600);
    Serial.println("\nESP32-S3 PZEM-004T + MQTT + AP + CSV starting…");

    // ── LittleFS ──────────────────────────────────────────────────────────────
    initFS();

    // ── WiFi AP + STA ─────────────────────────────────────────────────────────
    WiFi.mode(WIFI_AP_STA);
    WiFi.softAP(ap_ssid, ap_password);
    Serial.printf("AP started  →  SSID: %s  |  IP: %s\n",
                  ap_ssid, WiFi.softAPIP().toString().c_str());

    WiFi.begin(ssid, password);
    Serial.print("Connecting to WiFi");
    unsigned long t0 = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - t0 < 15000) {
        delay(500); Serial.print(".");
    }
    if (WiFi.status() == WL_CONNECTED) {
        Serial.printf("\nWiFi connected  →  STA IP: %s\n",
                      WiFi.localIP().toString().c_str());
        connectToMqtt();
    } else {
        Serial.println("\n⚠️  STA WiFi failed — AP-only mode (no MQTT)");
    }

    // ── Web routes ────────────────────────────────────────────────────────────
    server.on("/",         HTTP_GET,  handleRoot);
    server.on("/data",     HTTP_GET,  handleData);
    server.on("/download", HTTP_GET,  handleDownload);
    server.on("/clear",    HTTP_POST, handleClear);
    server.begin();
    Serial.printf("Web server up  →  http://%s\n",
                  WiFi.softAPIP().toString().c_str());
}

// ═════════════════════════════════════════════════════════════════════════════
//  Loop
// ═════════════════════════════════════════════════════════════════════════════
void loop() {
    server.handleClient();

    static unsigned long lastRead = 0;
    const unsigned long interval  = 5000;

    if (millis() - lastRead >= interval) {
        readAndPublish();
        lastRead = millis();
    }
}
