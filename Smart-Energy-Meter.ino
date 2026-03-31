#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <AsyncTCP.h>
#include <ESPAsyncWebServer.h>
#include <ArduinoJson.h>
#include "EmonLib.h"

// ═══════════════════════════════════════════════════════════════════
//  USER CONFIG  ← EDIT BEFORE FLASH
// ═══════════════════════════════════════════════════════════════════

#include "secrets.h"

// EmonLib calibration — tune with a known load
#define V_CAL       83.3f
#define I_CAL       0.50f
#define PHASE_SHIFT 1.7f

// Alert thresholds — also editable from dashboard Settings
float limitAmps = 10.0f;
float limitRs   = 500.0f;

// AP credentials
const char* AP_SSID = "SmartMeter";
const char* AP_PASS = "meter2026";

// ═══════════════════════════════════════════════════════════════════
//  HARDWARE OBJECTS
// ═══════════════════════════════════════════════════════════════════

LiquidCrystal_I2C lcd(0x27, 16, 2);

EnergyMonitor emon;

AsyncWebServer server(80);
AsyncWebSocket ws("/ws");

#define PIN_VOLTAGE  35   // ZMPT101B OUT → GPIO35 (ADC1_CH7)
#define PIN_CURRENT  34   // SCT-013 OUT  → GPIO34 (ADC1_CH6)

struct Slab { float upTo; float rate; };
const Slab SLABS[] = {
    {  50,  1.95f },   // 0   –  50 units
    { 100,  3.10f },   // 51  – 100 units
    { 200,  4.80f },   // 101 – 200 units
    { 300,  5.10f },   // 201 – 300 units
    { 400,  6.00f },   // 301 – 400 units
    { 500,  7.00f },   // 401 – 500 units
    { 600,  8.00f },   // 501 – 600 units
    { 800,  9.00f },   // 601 – 800 units
    {99999, 10.00f }   // 800+ units
};
const int   NUM_SLABS = 9;
const float ELEC_DUTY = 1.06f;   // 6% electricity duty
const float FIXED_RS  = 45.0f;   // fixed charge + meter rent ₹/month

float calcCost(float kwh) {
    if (kwh <= 0) return 0;
    float u = kwh, cost = 0, prev = 0;
    for (int s = 0; s < NUM_SLABS && u > 0; s++) {
        float take = min(u, SLABS[s].upTo - prev);
        cost += take * SLABS[s].rate;
        u    -= take;
        prev  = SLABS[s].upTo;
    }
    return cost * ELEC_DUTY + FIXED_RS;
}

float marginalRate(float kwh) {
    for (int s = 0; s < NUM_SLABS; s++)
        if (kwh <= SLABS[s].upTo) return SLABS[s].rate * ELEC_DUTY;
    return SLABS[NUM_SLABS-1].rate * ELEC_DUTY;
}

int slabIdx(float kwh) {
    for (int s = 0; s < NUM_SLABS; s++)
        if (kwh <= SLABS[s].upTo) return s;
    return NUM_SLABS - 1;
}

float unitsToNext(float kwh) {
    int s = slabIdx(kwh);
    return (s < NUM_SLABS-1) ? SLABS[s].upTo - kwh : 0;
}

float Vrms          = 0;
float Irms          = 0;
float Watts         = 0;
float totalKwh      = 0;
float totalCost     = 0;
float costPerHour   = 0;
float effectiveRate = 0;
float projMonthKwh  = 0;
float projMonthCost = 0;

unsigned long bootMs      = 0;
unsigned long lastEmonMs  = 0;
unsigned long lastEmonLen = 0;

#define HIST 60
float histPow[HIST]  = {0};
float histCost[HIST] = {0};
uint8_t histHead = 0;
unsigned long lastHistMs = 0;

bool alertedAmps = false;
bool alertedCost = false;
bool bootTgDone  = false;

uint8_t  lcdPage  = 0;
unsigned long lastLcdMs = 0;
#define LCD_PAGE_MS 4000

void lcdPrint(uint8_t row, const char* s) {
    char buf[17];
    snprintf(buf, sizeof(buf), "%-16s", s);
    lcd.setCursor(0, row);
    lcd.print(buf);
}

void updateLCD() {
    if (millis() - lastLcdMs < LCD_PAGE_MS) return;
    lastLcdMs = millis();
    lcdPage   = (lcdPage + 1) % 7;

    char r0[17], r1[17];
    int  si = slabIdx(totalKwh);

    switch (lcdPage) {
        case 0: // Voltage + Current
            snprintf(r0, 17, "V: %6.1f V     ", Vrms);
            snprintf(r1, 17, "I: %6.3f A     ", Irms);
            break;

        case 1: // Power
            if (Watts >= 1000)
                snprintf(r0, 17, "P: %5.2f kW    ", Watts / 1000.0f);
            else
                snprintf(r0, 17, "P: %6.1f W     ", Watts);
            snprintf(r1, 17, "Apparent Power  ");
            break;

        case 2: // Energy + Cost
            snprintf(r0, 17, "E: %6.4f kWh  ", totalKwh);
            snprintf(r1, 17, "Rs: %8.2f     ", totalCost);
            break;

        case 3: // Slab info
            snprintf(r0, 17, "Slab%d @Rs%.2f/u", si + 1, SLABS[si].rate);
            if (si < NUM_SLABS - 1)
                snprintf(r1, 17, "Nxt:%.1fu @Rs%.2f", unitsToNext(totalKwh), SLABS[si + 1].rate);
            else
                snprintf(r1, 17, "  MAX SLAB HIT  ");
            break;

        case 4: // Effective rate + cost/hr
            snprintf(r0, 17, "Eff Rs%.3f/kWh", effectiveRate);
            snprintf(r1, 17, "Rs/hr: %.4f   ", costPerHour);
            break;

        case 5: // Monthly projection
            if (projMonthCost > 0) {
                snprintf(r0, 17, "Proj:%.1fkWh/mo", projMonthKwh);
                snprintf(r1, 17, "Bill:Rs%.0f/mo  ", projMonthCost);
            } else {
                snprintf(r0, 17, "Projecting...   ");
                snprintf(r1, 17, "Need >60s data  ");
            }
            break;

        case 6: // Limits + uptime
        {
            unsigned long u = (millis() - bootMs) / 1000UL;
            snprintf(r0, 17, "Lim:%.1fA Rs%.0f  ", limitAmps, limitRs);
            snprintf(r1, 17, "Up%02lu:%02lu:%02lu TG:%s",
                u / 3600, (u % 3600) / 60, u % 60,
                WiFi.status() == WL_CONNECTED ? "OK" : "--");
            break;
        }
    }
    lcdPrint(0, r0);
    lcdPrint(1, r1);
}

void updateAnalytics() {
    totalCost     = calcCost(totalKwh);
    effectiveRate = (totalKwh > 0.001f) ? (totalCost / totalKwh) : SLABS[0].rate * ELEC_DUTY;
    costPerHour   = (Watts / 1000.0f) * marginalRate(totalKwh);

    unsigned long sec = (millis() - bootMs) / 1000UL;
    if (sec > 60) {
        float avgW    = (totalKwh * 1000.0f) / ((float)sec / 3600.0f);
        projMonthKwh  = (avgW / 1000.0f) * 24.0f * 30.0f;
        projMonthCost = calcCost(projMonthKwh);
    }
}

bool tgSend(const String& text, bool withKeyboard = false) {
    if (WiFi.status() != WL_CONNECTED) return false;
    WiFiClientSecure client;
    client.setInsecure();
    HTTPClient http;
    http.begin(client, "https://api.telegram.org/bot" + String(TG_TOKEN) + "/sendMessage");
    http.addHeader("Content-Type", "application/json");

    DynamicJsonDocument doc(1024);
    doc["chat_id"]    = TG_CHAT_ID;
    doc["text"]       = text;
    doc["parse_mode"] = "Markdown";

    if (withKeyboard) {
        JsonObject markup = doc.createNestedObject("reply_markup");
        JsonArray  rows   = markup.createNestedArray("inline_keyboard");
        JsonArray  row1   = rows.createNestedArray();
        JsonArray  row2   = rows.createNestedArray();
        JsonObject b1 = row1.createNestedObject();
        b1["text"] = "📊 Live Reading"; b1["callback_data"] = "/reading";
        JsonObject b2 = row1.createNestedObject();
        b2["text"] = "⚡ Slab Info";    b2["callback_data"] = "/slab";
        JsonObject b3 = row2.createNestedObject();
        b3["text"] = "📈 Analytics";   b3["callback_data"] = "/analytics";
        JsonObject b4 = row2.createNestedObject();
        b4["text"] = "🔄 Reset Meter"; b4["callback_data"] = "/reset";
    }

    String body;
    serializeJson(doc, body);
    int code = http.POST(body);
    http.end();
    return (code == 200);
}

void tgAnswerCallback(const String& cbId) {
    if (WiFi.status() != WL_CONNECTED) return;
    WiFiClientSecure c; c.setInsecure();
    HTTPClient h;
    h.begin(c, "https://api.telegram.org/bot" + String(TG_TOKEN) + "/answerCallbackQuery");
    h.addHeader("Content-Type", "application/json");
    h.POST("{\"callback_query_id\":\"" + cbId + "\"}");
    h.end();
}

String buildStatus() {
    int si = slabIdx(totalKwh);
    unsigned long u = (millis() - bootMs) / 1000UL;
    String m = "*Smart Energy Meter — TSSPDCL*\n";
    m += "━━━━━━━━━━━━━━━━━━━━\n";
    m += "⚡ *Voltage:* " + String(Vrms, 1) + " V\n";
    m += "🔌 *Current:* " + String(Irms, 3) + " A\n";
    m += "💡 *Power:* " + String(Watts, 1) + " W\n";
    m += "━━━━━━━━━━━━━━━━━━━━\n";
    m += "📦 *Energy:* " + String(totalKwh, 5) + " kWh\n";
    m += "💰 *Cost:* ₹" + String(totalCost, 2) + "\n";
    m += "━━━━━━━━━━━━━━━━━━━━\n";
    m += "📊 *Slab:* " + String(si + 1) + " @ ₹" + String(SLABS[si].rate, 2) + "/unit\n";
    if (si < NUM_SLABS - 1)
        m += "➡️ *Next slab in:* " + String(unitsToNext(totalKwh), 2) + " units\n";
    m += "💹 *Eff\\. rate:* ₹" + String(effectiveRate, 3) + "/kWh\n";
    m += "🕐 *Cost/hr:* ₹" + String(costPerHour, 4) + "\n";
    m += "⏱ *Uptime:* " + String(u / 3600) + "h " + String((u % 3600) / 60) + "m\n";
    m += "🌐 Dashboard: 192\\.168\\.4\\.1";
    return m;
}

String buildSlab() {
    int si = slabIdx(totalKwh);
    String m = "*TSSPDCL Progressive Slab Status*\n";
    m += "━━━━━━━━━━━━━━━━━━━━\n";
    m += "📦 Usage: " + String(totalKwh, 5) + " kWh\n\n";
    for (int i = 0; i < NUM_SLABS - 1; i++) {
        String mark = (i == si) ? "▶ " : "  ";
        m += mark + "Slab " + String(i + 1) + " (0–" +
             String((int)SLABS[i].upTo) + "u): ₹" + String(SLABS[i].rate, 2) + "/u";
        if (i == si) m += " ← *you are here*";
        m += "\n";
    }
    m += "\n━━━━━━━━━━━━━━━━━━━━\n";
    if (si < NUM_SLABS - 1)
        m += "➡️ Next slab in *" + String(unitsToNext(totalKwh), 2) + " units*\n";
    m += "💰 Cost so far: ₹" + String(totalCost, 2);
    return m;
}

String buildAnalytics() {
    String m = "*Analytics & Projections*\n";
    m += "━━━━━━━━━━━━━━━━━━━━\n";
    m += "💡 Effective rate: ₹" + String(effectiveRate, 3) + "/kWh\n";
    m += "🕐 Cost/hr now: ₹" + String(costPerHour, 4) + "\n";
    m += "━━━━━━━━━━━━━━━━━━━━\n";
    if (projMonthCost > 0) {
        m += "📅 *Monthly Projection:*\n";
        m += "   kWh: " + String(projMonthKwh, 1) + " units\n";
        m += "   Bill: ₹" + String(projMonthCost, 0) + " \\(incl\\. duty\\+fixed\\)\n";
    } else {
        m += "📅 Projection: need more data\n";
    }
    m += "━━━━━━━━━━━━━━━━━━━━\n";
    m += "⚠️ Alert limits:\n";
    m += "   Current: " + String(limitAmps, 1) + " A\n";
    m += "   Cost: ₹" + String(limitRs, 0);
    return m;
}

long lastUpdateId   = 0;
unsigned long lastTgPollMs = 0;
#define TG_POLL_MS 3000

void handleCommand(const String& cmd) {
    if (cmd == "/start" || cmd == "/help") {
        String m = "👋 *Smart Energy Meter Online*\n";
        m += "TSSPDCL Domestic Monitor\n\n";
        m += "Commands:\n";
        m += "/reading — live sensor data\n";
        m += "/slab — TSSPDCL slab status\n";
        m += "/analytics — projections\n";
        m += "/reset — zero energy counter\n";
        m += "\n🌐 Dashboard: 192\\.168\\.4\\.1\n";
        m += "📶 WiFi: SmartMeterTSSPDCL / meter2024";
        tgSend(m, true);
    }
    else if (cmd == "/reading" || cmd == "/status") {
        tgSend(buildStatus(), true);
    }
    else if (cmd == "/slab") {
        tgSend(buildSlab(), true);
    }
    else if (cmd == "/analytics") {
        tgSend(buildAnalytics(), true);
    }
    else if (cmd == "/reset") {
        totalKwh = totalCost = costPerHour = projMonthKwh = projMonthCost = 0;
        alertedAmps = alertedCost = false;
        memset(histPow,  0, sizeof(histPow));
        memset(histCost, 0, sizeof(histCost));
        tgSend("✅ *Energy meter reset!*\nAll counters zeroed.", true);
    }
}

void pollTelegram() {
    if (millis() - lastTgPollMs < TG_POLL_MS) return;
    if (WiFi.status() != WL_CONNECTED) { lastTgPollMs = millis(); return; }
    lastTgPollMs = millis();

    WiFiClientSecure client;
    client.setInsecure();
    HTTPClient http;
    String url = "https://api.telegram.org/bot";
    url += TG_TOKEN;
    url += "/getUpdates?timeout=0&offset=";
    url += String(lastUpdateId + 1);
    http.begin(client, url);
    http.setTimeout(4000);
    int code = http.GET();
    if (code != 200) { http.end(); return; }

    DynamicJsonDocument doc(4096);
    DeserializationError err = deserializeJson(doc, http.getStream());
    http.end();
    if (err || !doc["ok"].as<bool>()) return;

    for (JsonObject upd : doc["result"].as<JsonArray>()) {
        long uid = upd["update_id"].as<long>();
        if (uid > lastUpdateId) lastUpdateId = uid;

        if (upd.containsKey("message")) {
            String chatId = upd["message"]["chat"]["id"].as<String>();
            if (chatId != TG_CHAT_ID) continue;
            String text = upd["message"]["text"] | "";
            int at = text.indexOf('@');
            if (at > 0) text = text.substring(0, at);
            text.toLowerCase();
            handleCommand(text);
        }

        if (upd.containsKey("callback_query")) {
            String chatId = upd["callback_query"]["message"]["chat"]["id"].as<String>();
            String cbId   = upd["callback_query"]["id"].as<String>();
            String data   = upd["callback_query"]["data"] | "";
            tgAnswerCallback(cbId);
            if (chatId != TG_CHAT_ID) continue;
            handleCommand(data);
        }
    }
}

void broadcastWs() {
    if (ws.count() == 0) return;
    int si = slabIdx(totalKwh);

    DynamicJsonDocument doc(2048);
    doc["t"]    = "d";
    doc["v"]    = String(Vrms, 1);
    doc["i"]    = String(Irms, 3);
    doc["p"]    = String(Watts, 1);
    doc["kwh"]  = String(totalKwh, 5);
    doc["cost"] = String(totalCost, 2);
    doc["er"]   = String(effectiveRate, 3);
    doc["cph"]  = String(costPerHour, 4);
    doc["pmkw"] = String(projMonthKwh, 2);
    doc["pmc"]  = String(projMonthCost, 2);
    doc["si"]   = si;
    doc["sr"]   = String(SLABS[si].rate, 2);
    doc["sn"]   = si < NUM_SLABS-1 ? String(unitsToNext(totalKwh), 2) : "0";
    doc["ns"]   = si < NUM_SLABS-1 ? String(SLABS[si+1].rate, 2) : "MAX";
    doc["up"]   = (unsigned long)((millis() - bootMs) / 1000UL);
    doc["cli"]  = (int)ws.count();
    doc["tg"]   = WiFi.status() == WL_CONNECTED ? "ONLINE" : "OFFLINE";
    doc["sip"]  = WiFi.localIP().toString();

    String al = "";
    if (Irms > limitAmps && limitAmps > 0)
        al = "HIGH CURRENT: " + String(Irms, 2) + "A (limit " + String(limitAmps, 1) + "A)";
    else if (totalCost >= limitRs && limitRs > 0)
        al = "COST LIMIT: Rs." + String(totalCost, 2) + " (limit Rs." + String(limitRs, 0) + ")";
    if (al.length()) doc["al"] = al;

    JsonArray ph = doc.createNestedArray("ph");
    JsonArray ch = doc.createNestedArray("ch");
    for (int i = 0; i < HIST; i++) {
        int idx = (histHead + i) % HIST;
        ph.add(histPow[idx]);
        ch.add(histCost[idx]);
    }

    String out;
    serializeJson(doc, out);
    ws.textAll(out);
}

void onWsEvent(AsyncWebSocket* s, AsyncWebSocketClient* c,
               AwsEventType type, void* arg, uint8_t* data, size_t len) {
    if (type != WS_EVT_DATA) return;
    AwsFrameInfo* info = (AwsFrameInfo*)arg;
    if (info->opcode != WS_TEXT) return;
    data[len] = '\0';

    StaticJsonDocument<256> doc;
    if (deserializeJson(doc, (char*)data)) return;
    const char* cmd = doc["cmd"] | "";

    if (!strcmp(cmd, "getcfg")) {
        StaticJsonDocument<128> r;
        r["t"]  = "cfg";
        r["la"] = limitAmps;
        r["lc"] = limitRs;
        String out; serializeJson(r, out);
        c->text(out);
    }
    else if (!strcmp(cmd, "setcfg")) {
        if (doc.containsKey("la")) limitAmps = doc["la"].as<float>();
        if (doc.containsKey("lc")) limitRs   = doc["lc"].as<float>();
        alertedAmps = alertedCost = false;
    }
    else if (!strcmp(cmd, "reset")) {
        totalKwh = totalCost = costPerHour = projMonthKwh = projMonthCost = 0;
        alertedAmps = alertedCost = false;
        memset(histPow,  0, sizeof(histPow));
        memset(histCost, 0, sizeof(histCost));
    }
}

<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width,initial-scale=1,maximum-scale=1">
<title>Smart Energy Meter</title>
<link href="https://fonts.googleapis.com/css2?family=Orbitron:wght@400;700;900&family=Share+Tech+Mono&family=Rajdhani:wght@500;600;700&display=swap" rel="stylesheet">
<style>
:root{
  --bg:#05080f;--s1:#080d18;--s2:#0b1220;--card:#0d1525;
  --b1:#132035;--b2:#1a2d45;--b3:#1e3a55;
  --tx:#b8d4f0;--mu:#3d5a7a;--dim:#2a4060;
  --cy:#00d4ff;--cy2:#00a8cc;--cyd:#00d4ff18;
  --gn:#00ff87;--gnd:#00ff8718;
  --ye:#ffc107;--or:#ff8c42;--re:#ff2d55;--red:#ff2d5518;--pu:#c084fc;
  --f-orb:'Orbitron',monospace;
  --f-mono:'Share Tech Mono',monospace;
  --f-ui:'Rajdhani',sans-serif;
}
*{box-sizing:border-box;margin:0;padding:0}
body{
  font-family:var(--f-ui);background:var(--bg);color:var(--tx);
  min-height:100vh;overflow-x:hidden;
  background-image:radial-gradient(ellipse 80% 40% at 50% 0%,#00d4ff08 0%,transparent 70%);
}
body::before{
  content:'';position:fixed;inset:0;pointer-events:none;z-index:9999;
  background:repeating-linear-gradient(0deg,transparent,transparent 3px,rgba(0,0,0,.06) 3px,rgba(0,0,0,.06) 4px);
}
body::after{
  content:'';position:fixed;inset:0;pointer-events:none;z-index:0;
  background-image:linear-gradient(var(--b1) 1px,transparent 1px),linear-gradient(90deg,var(--b1) 1px,transparent 1px);
  background-size:40px 40px;opacity:.35;
}
.z1{position:relative;z-index:1}

/* HEADER */
header{
  position:sticky;top:0;z-index:100;background:rgba(5,8,15,.92);
  border-bottom:1px solid var(--b2);backdrop-filter:blur(12px);
  padding:0 14px;display:flex;align-items:center;justify-content:space-between;height:50px;
}
.logo-wrap{display:flex;align-items:center;gap:9px}
.logo-bolt{
  width:32px;height:32px;border-radius:6px;
  background:linear-gradient(135deg,#00cfff22,#00cfff44);
  border:1px solid var(--cy2);display:flex;align-items:center;justify-content:center;font-size:16px;
}
.logo-name{font-family:var(--f-orb);font-size:.68rem;font-weight:700;letter-spacing:.1em;color:var(--cy);line-height:1.1}
.logo-sub{font-size:.48rem;color:var(--mu);font-family:var(--f-mono);letter-spacing:.08em}
.hdr-right{display:flex;align-items:center;gap:7px}
.live-pill{
  display:flex;align-items:center;gap:5px;background:var(--gnd);
  border:1px solid #00ff8740;border-radius:20px;padding:3px 9px;
  font-family:var(--f-mono);font-size:.58rem;color:var(--gn);
}
.live-dot{width:6px;height:6px;border-radius:50%;background:var(--re);transition:background .4s;flex-shrink:0}
.live-dot.on{background:var(--gn);box-shadow:0 0 8px var(--gn);animation:lp 1.8s ease-in-out infinite}
@keyframes lp{0%,100%{opacity:1}50%{opacity:.3}}
.tg-pill{
  display:flex;align-items:center;gap:4px;background:#229ed918;
  border:1px solid #229ed940;border-radius:20px;padding:3px 9px;
  font-family:var(--f-mono);font-size:.58rem;color:#229ed9;
}
.hdr-btn{
  background:transparent;border:1px solid var(--b2);color:var(--mu);
  padding:4px 10px;border-radius:5px;cursor:pointer;
  font-family:var(--f-ui);font-weight:600;font-size:.68rem;letter-spacing:.06em;
  transition:all .2s;text-transform:uppercase;
}
.hdr-btn:hover{border-color:var(--cy);color:var(--cy);background:var(--cyd)}

/* ALERT */
#alertBanner{
  display:none;margin:10px 12px 0;padding:9px 13px;border-radius:7px;
  background:var(--red);border:1px solid #ff2d5555;
  font-family:var(--f-mono);font-size:.7rem;color:var(--re);
  animation:ap 1.5s ease-in-out infinite;
}
@keyframes ap{0%,100%{opacity:1}50%{opacity:.6}}

/* HERO */
.hero{
  margin:11px 12px 0;padding:16px 14px 13px;background:var(--card);
  border:1px solid var(--b2);border-radius:10px;
  display:flex;align-items:center;justify-content:space-between;
  position:relative;overflow:hidden;
}
.hero::before{
  content:'';position:absolute;inset:0;
  background:radial-gradient(ellipse 60% 80% at 50% -10%,#00d4ff08,transparent 70%);
  pointer-events:none;
}
.hero-left{flex:1;text-align:center}
.hero-lbl{font-size:.53rem;text-transform:uppercase;letter-spacing:.18em;color:var(--mu);margin-bottom:3px;font-weight:600}
.hero-watts{
  font-family:var(--f-orb);font-weight:900;
  font-size:clamp(2rem,8vw,3.2rem);letter-spacing:.04em;line-height:1;
  transition:color .6s,text-shadow .6s;
}
.hero-unit{font-family:var(--f-mono);font-size:.85rem;color:var(--mu);margin-left:3px}
.hero-sub{
  display:flex;justify-content:center;gap:14px;margin-top:9px;
  font-family:var(--f-mono);font-size:.65rem;color:var(--mu);
}
.hero-sub span{color:var(--tx)}
.arc-ring{flex-shrink:0;width:76px;height:76px;margin-left:10px}
.arc-ring svg{width:100%;height:100%}

/* TILES */
.tiles{display:grid;grid-template-columns:repeat(4,1fr);gap:6px;margin:8px 12px 0}
@media(max-width:400px){.tiles{grid-template-columns:repeat(2,1fr)}}
.tile{
  background:var(--card);border:1px solid var(--b2);
  border-radius:8px;padding:10px 9px;position:relative;overflow:hidden;
}
.tile::before{
  content:'';position:absolute;top:0;left:0;right:0;height:2px;
  background:linear-gradient(90deg,transparent,var(--ac,var(--cy)),transparent);opacity:.7;
}
.tile-lbl{font-size:.5rem;text-transform:uppercase;letter-spacing:.12em;color:var(--mu);font-weight:600;margin-bottom:5px}
.tile-val{font-family:var(--f-mono);font-size:1.2rem;color:var(--ac,var(--cy));line-height:1;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.tile-unit{font-size:.58rem;color:var(--mu);margin-left:2px}
.tile-sub{font-size:.52rem;color:var(--dim);margin-top:4px;font-family:var(--f-mono)}

/* SLAB */
.slab-wrap{margin:9px 12px 0;background:var(--card);border:1px solid var(--b2);border-radius:10px;padding:12px 13px}
.slab-hdr{display:flex;justify-content:space-between;align-items:center;margin-bottom:9px}
.slab-ttl{font-size:.56rem;text-transform:uppercase;letter-spacing:.12em;color:var(--mu);font-weight:600}
.slab-badge{font-family:var(--f-mono);font-size:.68rem;background:var(--cy)18;border:1px solid var(--cy)44;color:var(--cy);padding:2px 8px;border-radius:4px}
.slab-bars{display:flex;gap:3px;height:26px;align-items:flex-end;margin-bottom:4px}
.sbar{flex:1;border-radius:3px 3px 0 0;position:relative;min-width:0}
.sbar-fill{border-radius:3px 3px 0 0;width:100%;transition:height .6s ease,background .4s}
.sbar-rate{position:absolute;bottom:-17px;left:50%;transform:translateX(-50%);font-family:var(--f-mono);font-size:.43rem;color:var(--mu);white-space:nowrap}
.slab-axis{display:flex;justify-content:space-between;padding:2px 0;margin-top:19px}
.slab-axis span{font-family:var(--f-mono);font-size:.46rem;color:var(--dim)}
.slab-prog{height:4px;background:var(--b2);border-radius:2px;margin-top:8px;overflow:hidden}
.slab-prog-fill{height:100%;border-radius:2px;background:linear-gradient(90deg,var(--cy2),var(--cy));transition:width .8s ease;box-shadow:0 0 6px var(--cy)}
.slab-info{display:flex;gap:10px;margin-top:7px;flex-wrap:wrap;font-size:.56rem;font-family:var(--f-mono)}
.si{color:var(--mu)}.si span{color:var(--tx)}

/* ANALYTICS */
.analytics{display:grid;grid-template-columns:repeat(4,1fr);gap:6px;margin:9px 12px 0}
@media(max-width:380px){.analytics{grid-template-columns:repeat(2,1fr)}}
.atile{background:var(--s1);border:1px solid var(--b1);border-radius:7px;padding:9px;text-align:center}
.atile-lbl{font-size:.48rem;text-transform:uppercase;letter-spacing:.1em;color:var(--mu);margin-bottom:4px}
.atile-val{font-family:var(--f-mono);font-size:.88rem;color:var(--tx);line-height:1}
.atile-unit{font-size:.52rem;color:var(--mu);display:block;margin-top:2px}

/* CHARTS */
.charts{margin:9px 12px 0}
.chart-card{background:var(--card);border:1px solid var(--b2);border-radius:10px;padding:11px;margin-bottom:9px}
.chart-hdr{display:flex;justify-content:space-between;align-items:center;margin-bottom:7px}
.chart-ttl{font-size:.54rem;text-transform:uppercase;letter-spacing:.12em;color:var(--mu);font-weight:600}
.chart-live{font-family:var(--f-mono);font-size:.76rem}
canvas{display:block;width:100%!important}

/* FOOTER */
.footer{
  display:flex;justify-content:space-between;flex-wrap:wrap;gap:5px;
  padding:7px 13px;border-top:1px solid var(--b1);
  font-family:var(--f-mono);font-size:.55rem;color:var(--mu);
}

/* MODAL */
.overlay{display:none;position:fixed;inset:0;background:rgba(0,0,0,.85);z-index:200;align-items:center;justify-content:center;backdrop-filter:blur(4px)}
.overlay.show{display:flex}
.modal{background:var(--s2);border:1px solid var(--b2);border-radius:12px;padding:20px;width:92%;max-width:350px;position:relative}
.modal::before{content:'';position:absolute;top:0;left:20px;right:20px;height:1px;background:linear-gradient(90deg,transparent,var(--cy)55,transparent)}
.modal-ttl{font-family:var(--f-orb);font-size:.78rem;font-weight:700;letter-spacing:.1em;color:var(--cy);margin-bottom:16px}
.fsec{font-size:.52rem;text-transform:uppercase;letter-spacing:.12em;color:var(--mu);padding-bottom:4px;margin:12px 0 7px;border-bottom:1px solid var(--b1)}
.frow{margin-bottom:9px}
.frow label{display:block;font-size:.58rem;letter-spacing:.07em;color:var(--mu);margin-bottom:4px;text-transform:uppercase}
.frow input{width:100%;background:var(--bg);border:1px solid var(--b2);border-radius:5px;padding:7px 9px;color:var(--tx);font-family:var(--f-mono);font-size:.82rem;transition:border-color .2s}
.frow input:focus{outline:none;border-color:var(--cy)}
.modal-btns{display:flex;gap:7px;margin-top:14px}
.btn-p{flex:1;background:var(--cy);color:#000;border:none;padding:9px;border-radius:6px;cursor:pointer;font-family:var(--f-ui);font-weight:700;font-size:.78rem;letter-spacing:.06em}
.btn-s{flex:1;background:transparent;color:var(--mu);border:1px solid var(--b2);padding:9px;border-radius:6px;cursor:pointer;font-family:var(--f-ui);font-size:.78rem}
.btn-d{width:100%;margin-top:7px;background:var(--red);color:var(--re);border:1px solid #ff2d5544;padding:8px;border-radius:6px;cursor:pointer;font-family:var(--f-ui);font-weight:600;font-size:.76rem}
.btn-d:hover{background:#ff2d5530}
</style>
</head>
<body>

<header>
  <div class="logo-wrap">
    <div class="logo-bolt">⚡</div>
    <div>
      <div class="logo-name">Smart Energy Meter</div>
      <div class="logo-sub">TSSPDCL · ESP32 · TELEGRAM</div>
    </div>
  </div>
  <div class="hdr-right">
    <div class="tg-pill">✈ <span id="tgStat">—</span></div>
    <div class="live-pill"><div class="live-dot" id="liveDot"></div><span id="liveTxt">WAIT</span></div>
    <button class="hdr-btn" onclick="openCfg()">⚙ CFG</button>
  </div>
</header>

<div class="z1">
<div id="alertBanner"></div>

<div class="hero" style="margin-top:11px">
  <div class="hero-left">
    <div class="hero-lbl">⚡ Apparent Power</div>
    <div class="hero-watts" id="hPow">—<span class="hero-unit">W</span></div>
    <div class="hero-sub">
      <div>₹/hr <span id="hCPH">—</span></div>
      <div>TG <span id="hTg">—</span></div>
      <div>STA <span id="hSIP">—</span></div>
    </div>
  </div>
  <div class="arc-ring">
    <svg viewBox="0 0 80 80">
      <circle cx="40" cy="40" r="32" fill="none" stroke="#132035" stroke-width="6"/>
      <circle id="arcFill" cx="40" cy="40" r="32" fill="none" stroke="#00d4ff" stroke-width="6"
        stroke-dasharray="0 201" stroke-dashoffset="50" stroke-linecap="round"
        style="transition:stroke-dasharray .8s ease,stroke .6s;transform:rotate(-90deg);transform-origin:40px 40px"/>
      <text x="40" y="44" text-anchor="middle" font-family="Share Tech Mono" font-size="10" fill="#b8d4f0" id="arcPct">—%</text>
    </svg>
  </div>
</div>

<div class="tiles" style="margin-top:7px">
  <div class="tile" style="--ac:var(--cy)">
    <div class="tile-lbl">Voltage</div>
    <div class="tile-val" id="tV">—<span class="tile-unit">V</span></div>
    <div class="tile-sub">AC RMS</div>
  </div>
  <div class="tile" style="--ac:var(--or)">
    <div class="tile-lbl">Current</div>
    <div class="tile-val" id="tI">—<span class="tile-unit">A</span></div>
    <div class="tile-sub">AC RMS</div>
  </div>
  <div class="tile" style="--ac:var(--pu)">
    <div class="tile-lbl">Energy</div>
    <div class="tile-val" id="tE">—<span class="tile-unit">kWh</span></div>
    <div class="tile-sub">SESSION</div>
  </div>
  <div class="tile" style="--ac:var(--ye)">
    <div class="tile-lbl">Total Cost</div>
    <div class="tile-val" id="tC">—</div>
    <div class="tile-sub" id="tCsub">₹ TSSPDCL</div>
  </div>
</div>

<div class="slab-wrap">
  <div class="slab-hdr">
    <div class="slab-ttl">⬛ TSSPDCL PROGRESSIVE SLAB METER</div>
    <div class="slab-badge" id="slabBadge">Slab 1 · ₹1.95/unit</div>
  </div>
  <div class="slab-bars" id="slabBars"></div>
  <div class="slab-axis" id="slabAxis"></div>
  <div class="slab-prog"><div class="slab-prog-fill" id="slabProg" style="width:0%"></div></div>
  <div class="slab-info">
    <div class="si">Usage: <span id="siKwh">—</span> kWh</div>
    <div class="si">Rate: <span id="siRate">—</span> ₹/u</div>
    <div class="si">Next in: <span id="siNext">—</span></div>
    <div class="si">Eff: <span id="siEff">—</span> ₹/kWh</div>
  </div>
</div>

<div class="analytics">
  <div class="atile">
    <div class="atile-lbl">Cost/Hour</div>
    <div class="atile-val" id="aCph">—</div>
    <span class="atile-unit">₹ NOW</span>
  </div>
  <div class="atile">
    <div class="atile-lbl">Eff. Rate</div>
    <div class="atile-val" id="aEff">—</div>
    <span class="atile-unit">₹/kWh AVG</span>
  </div>
  <div class="atile">
    <div class="atile-lbl">Proj. kWh</div>
    <div class="atile-val" id="aPkwh">—</div>
    <span class="atile-unit">MONTHLY EST</span>
  </div>
  <div class="atile">
    <div class="atile-lbl">Proj. Bill</div>
    <div class="atile-val" id="aPcost" style="color:var(--ye)">—</div>
    <span class="atile-unit">₹ MONTHLY</span>
  </div>
</div>

<div class="charts">
  <div class="chart-card">
    <div class="chart-hdr">
      <div class="chart-ttl">⚡ POWER — LAST 60 SECONDS</div>
      <div class="chart-live" style="color:var(--gn)" id="cpLbl">—</div>
    </div>
    <canvas id="cPow" height="110"></canvas>
  </div>
  <div class="chart-card">
    <div class="chart-hdr">
      <div class="chart-ttl">₹ COST ACCUMULATION — LAST 60s</div>
      <div class="chart-live" style="color:var(--ye)" id="ccLbl">—</div>
    </div>
    <canvas id="cCost" height="88"></canvas>
  </div>
  <div class="chart-card">
    <div class="chart-hdr">
      <div class="chart-ttl">📊 TSSPDCL USAGE vs MARGINAL RATE</div>
      <div class="chart-live" style="color:var(--or)" id="scLbl">—</div>
    </div>
    <canvas id="cSlab" height="118"></canvas>
    <div style="font-size:.52rem;color:var(--dim);margin-top:4px;font-family:var(--f-mono)">
      Step chart: marginal ₹/unit at each consumption level · ◆ = your current position
    </div>
  </div>
</div>

<div class="footer">
  <span id="fUp">UPTIME: —</span>
  <span id="fCli">— CLIENTS</span>
  <span id="fSIP2">STA: —</span>
  <span>AP: SmartMeterTSSPDCL</span>
</div>
</div>

<!-- Settings Modal -->
<div class="overlay" id="overlay">
  <div class="modal">
    <div class="modal-ttl">⚙ Configuration</div>
    <div class="fsec">Telegram Alert Thresholds</div>
    <div class="frow">
      <label>Current Limit (A)</label>
      <input type="number" id="f_la" step="0.5" min="0" placeholder="10.0">
    </div>
    <div class="frow">
      <label>Cost Limit (₹)</label>
      <input type="number" id="f_lc" step="10" min="0" placeholder="500">
    </div>
    <div class="fsec">Info</div>
    <div style="font-size:.6rem;color:var(--mu);font-family:var(--f-mono);line-height:1.7">
      Calibration: V_CAL=83.3 · I_CAL=0.50<br>
      EmonLib · calcVI(20, 2000)<br>
      Telegram polling every 3s
    </div>
    <div class="modal-btns">
      <button class="btn-s" onclick="closeCfg()">Cancel</button>
      <button class="btn-p" onclick="saveCfg()">SAVE</button>
    </div>
    <button class="btn-d" onclick="resetMeter()">⟳ RESET ENERGY METER</button>
  </div>
</div>

<script>
// Slab definitions (mirror of C++)
const SLABS=[
  {upTo:50,rate:1.95},{upTo:100,rate:3.10},{upTo:200,rate:4.80},
  {upTo:300,rate:5.10},{upTo:400,rate:6.00},{upTo:500,rate:7.00},
  {upTo:600,rate:8.00},{upTo:800,rate:9.00},{upTo:1000,rate:10.00}
];
const COLORS=['#00d4ff','#00b4d8','#0096c7','#0077b6','#023e8a','#03045e','#48cae4','#90e0ef','#ade8f4'];

// Build slab bars once on load
function buildSlabBars(){
  const bars=document.getElementById('slabBars');
  const axis=document.getElementById('slabAxis');
  bars.innerHTML=''; axis.innerHTML='';
  SLABS.forEach((s,i)=>{
    const h=Math.round((s.rate/10)*26);
    const d=document.createElement('div'); d.className='sbar'; d.id='sbar'+i; d.style.height='26px';
    const f=document.createElement('div'); f.className='sbar-fill'; f.id='sbarF'+i;
    f.style.cssText=`height:${h}px;background:${COLORS[i]}22;border:1px solid ${COLORS[i]}44;border-bottom:none`;
    const r=document.createElement('div'); r.className='sbar-rate';
    r.textContent='₹'+s.rate.toFixed(2);
    d.appendChild(f); d.appendChild(r); bars.appendChild(d);
    const sp=document.createElement('span');
    sp.textContent=s.upTo<=800?s.upTo+'u':'1k+';
    axis.appendChild(sp);
  });
}
buildSlabBars();

// TSSPDCL step chart (usage vs marginal rate)
function drawSlabChart(curKwh){
  const cv=document.getElementById('cSlab'); if(!cv) return;
  const dpr=devicePixelRatio||1, W=cv.getBoundingClientRect().width||300, H=118;
  cv.width=W*dpr; cv.height=H*dpr;
  const ctx=cv.getContext('2d'); ctx.scale(dpr,dpr);
  const pad={t:8,b:26,l:46,r:10}, cw=W-pad.l-pad.r, ch=H-pad.t-pad.b;
  const maxY=10*1.06*1.2;
  ctx.strokeStyle='#132035'; ctx.lineWidth=1;
  for(let g=0;g<=4;g++){
    const y=pad.t+ch*(1-g/4);
    ctx.beginPath(); ctx.moveTo(pad.l,y); ctx.lineTo(pad.l+cw,y); ctx.stroke();
    ctx.fillStyle='#3d5a7a'; ctx.font='9px Share Tech Mono,monospace';
    ctx.textAlign='right';
    ctx.fillText((maxY*g/4).toFixed(1),pad.l-4,y+3);
  }
  let prevX=0,prevY=pad.t+ch;
  SLABS.forEach((s,i)=>{
    const upTo=Math.min(s.upTo,1000);
    const x0=pad.l+(prevX/1000)*cw, x1=pad.l+(upTo/1000)*cw;
    const y=pad.t+ch*(1-(s.rate*1.06/maxY));
    ctx.fillStyle=COLORS[i]+'28'; ctx.fillRect(x0,y,x1-x0,pad.t+ch-y);
    ctx.strokeStyle=COLORS[i]+'88'; ctx.lineWidth=1.5;
    ctx.beginPath(); ctx.moveTo(x0,prevY); ctx.lineTo(x0,y); ctx.lineTo(x1,y); ctx.stroke();
    prevX=upTo; prevY=y;
    if(x1-x0>22){
      ctx.fillStyle=COLORS[i]+'cc'; ctx.font='8px Share Tech Mono,monospace';
      ctx.textAlign='center'; ctx.fillText('₹'+s.rate,(x0+x1)/2,y+10);
    }
  });
  ctx.fillStyle='#3d5a7a'; ctx.font='9px Share Tech Mono,monospace'; ctx.textAlign='center';
  [0,200,400,600,800,1000].forEach(u=>{
    ctx.fillText(u+'u',pad.l+(u/1000)*cw,H-4);
  });
  if(curKwh>0){
    const cx2=pad.l+(Math.min(curKwh,1000)/1000)*cw;
    let r=1.95*1.06;
    for(let s=0;s<SLABS.length;s++){if(curKwh<=SLABS[s].upTo){r=SLABS[s].rate*1.06;break;}}
    const cy2=pad.t+ch*(1-(r/maxY));
    ctx.strokeStyle='#ffffff44'; ctx.lineWidth=1; ctx.setLineDash([3,3]);
    ctx.beginPath(); ctx.moveTo(cx2,pad.t+ch); ctx.lineTo(cx2,cy2); ctx.stroke(); ctx.setLineDash([]);
    ctx.shadowColor='#00d4ff'; ctx.shadowBlur=12; ctx.fillStyle='#00d4ff';
    ctx.beginPath(); ctx.moveTo(cx2,cy2-5); ctx.lineTo(cx2+4,cy2);
    ctx.lineTo(cx2,cy2+5); ctx.lineTo(cx2-4,cy2); ctx.closePath(); ctx.fill();
    ctx.shadowBlur=0;
  }
}

// Generic line + area chart
function drawLine(id,data,color,fill,H){
  const cv=document.getElementById(id); if(!cv) return;
  const dpr=devicePixelRatio||1, W=cv.getBoundingClientRect().width||300;
  cv.width=W*dpr; cv.height=H*dpr;
  const ctx=cv.getContext('2d'); ctx.scale(dpr,dpr);
  const pad={t:5,b:20,l:44,r:7}, cw=W-pad.l-pad.r, ch=H-pad.t-pad.b;
  const vals=data.map(Number), max=Math.max(...vals,0.001);
  ctx.strokeStyle='#132035'; ctx.lineWidth=1;
  for(let g=0;g<=3;g++){
    const y=pad.t+ch*(1-g/3);
    ctx.beginPath(); ctx.moveTo(pad.l,y); ctx.lineTo(pad.l+cw,y); ctx.stroke();
    ctx.fillStyle='#3d5a7a'; ctx.font='9px Share Tech Mono,monospace'; ctx.textAlign='right';
    const v=max*g/3;
    ctx.fillText(v>=1000?(v/1000).toFixed(1)+'k':v.toFixed(1),pad.l-4,y+3);
  }
  if(vals.length<2) return;
  const g=ctx.createLinearGradient(0,pad.t,0,pad.t+ch);
  g.addColorStop(0,fill); g.addColorStop(1,'transparent');
  ctx.beginPath();
  vals.forEach((v,i)=>{const x=pad.l+(i/(vals.length-1))*cw,y=pad.t+ch*(1-v/max);i===0?ctx.moveTo(x,y):ctx.lineTo(x,y);});
  ctx.lineTo(pad.l+cw,pad.t+ch); ctx.lineTo(pad.l,pad.t+ch);
  ctx.closePath(); ctx.fillStyle=g; ctx.fill();
  ctx.beginPath(); ctx.strokeStyle=color; ctx.lineWidth=1.8; ctx.lineJoin='round';
  vals.forEach((v,i)=>{const x=pad.l+(i/(vals.length-1))*cw,y=pad.t+ch*(1-v/max);i===0?ctx.moveTo(x,y):ctx.lineTo(x,y);});
  ctx.stroke();
  ctx.fillStyle='#3d5a7a'; ctx.font='9px Share Tech Mono,monospace'; ctx.textAlign='center';
  ['60s','45s','30s','15s','NOW'].forEach((l,i)=>{ctx.fillText(l,pad.l+(i/4)*cw,H-4);});
}

// WebSocket
let ws,reconn;
let pHist=new Array(60).fill(0);
let cHist=new Array(60).fill(0);
let lastKwh=0;

function connect(){
  ws=new WebSocket('ws://'+location.host+'/ws');
  ws.onopen=()=>{setLive(true);ws.send(JSON.stringify({cmd:'getcfg'}))};
  ws.onclose=()=>{setLive(false);clearTimeout(reconn);reconn=setTimeout(connect,2000)};
  ws.onmessage=e=>{const d=JSON.parse(e.data);if(d.t==='d')onData(d);else if(d.t==='cfg')onCfg(d)};
}

function setLive(on){
  document.getElementById('liveDot').className='live-dot'+(on?' on':'');
  document.getElementById('liveTxt').textContent=on?'LIVE':'OFFLINE';
}

function onData(d){
  const pw=parseFloat(d.p),kwh=parseFloat(d.kwh),cost=parseFloat(d.cost),si=parseInt(d.si);

  // Hero
  const hEl=document.getElementById('hPow');
  hEl.innerHTML=pw>=1000
    ?((pw/1000).toFixed(2)+'<span style="font-size:1.1rem;color:var(--mu)">kW</span>')
    :(pw.toFixed(0)+'<span style="font-size:1.1rem;color:var(--mu)">W</span>');
  const ratio=Math.min(pw/3000,1);
  const col=ratio<0.3?'var(--gn)':ratio<0.6?'var(--ye)':ratio<0.85?'var(--or)':'var(--re)';
  hEl.style.color=col; hEl.style.textShadow='0 0 30px '+col+'70';
  const circ=2*Math.PI*32;
  document.getElementById('arcFill').setAttribute('stroke-dasharray',(ratio*circ).toFixed(1)+' '+circ.toFixed(1));
  document.getElementById('arcFill').setAttribute('stroke',col);
  document.getElementById('arcPct').textContent=Math.round(ratio*100)+'%';

  txt('hCPH','₹'+parseFloat(d.cph).toFixed(3));
  txt('hTg',d.tg||'—');
  txt('tgStat',d.tg||'—');
  txt('hSIP',d.sip||'—');

  // Tiles
  txt('tV',parseFloat(d.v).toFixed(1));
  txt('tI',parseFloat(d.i).toFixed(3));
  txt('tE',kwh.toFixed(4));
  txt('tC','₹'+cost.toFixed(2));
  txt('tCsub','SLAB '+(si+1)+' ACTIVE');

  // Slab meter
  txt('slabBadge','Slab '+(si+1)+' · ₹'+d.sr+'/unit');
  txt('siKwh',kwh.toFixed(4));
  txt('siRate','₹'+d.sr);
  txt('siNext',d.sn==='0'?'MAX SLAB':d.sn+' units');
  txt('siEff','₹'+parseFloat(d.er).toFixed(3));

  // Highlight active slab bar
  SLABS.forEach((_,i)=>{
    const f=document.getElementById('sbarF'+i); if(!f) return;
    if(i===si){
      f.style.background=COLORS[i]+'66';
      f.style.border='1px solid '+COLORS[i]+'cc';
      f.style.boxShadow='0 0 8px '+COLORS[i]+'55';
      f.style.borderBottom='none';
    } else {
      f.style.background=COLORS[i]+'18';
      f.style.border='1px solid '+COLORS[i]+'33';
      f.style.boxShadow='none';
    }
  });

  // Progress inside current slab
  const slabStart=si>0?SLABS[si-1].upTo:0;
  const slabEnd=SLABS[si].upTo;
  const pct=Math.min((kwh-slabStart)/(slabEnd-slabStart)*100,100);
  document.getElementById('slabProg').style.width=pct.toFixed(1)+'%';

  // Analytics
  txt('aCph','₹'+parseFloat(d.cph).toFixed(4));
  txt('aEff',parseFloat(d.er).toFixed(3));
  txt('aPkwh',parseFloat(d.pmkw).toFixed(1));
  const pc=parseFloat(d.pmc);
  txt('aPcost',pc>0?'₹'+pc.toFixed(0):'—');

  // Charts
  if(d.ph) pHist=d.ph.map(Number);
  if(d.ch) cHist=d.ch.map(Number);
  drawLine('cPow',pHist,'#00ff87','#00ff8720',110);
  drawLine('cCost',cHist,'#ffc107','#ffc10718',88);
  drawSlabChart(kwh);
  lastKwh=kwh;

  // Labels
  txt('cpLbl',pw.toFixed(1)+' W');
  txt('ccLbl','₹'+cost.toFixed(2));
  txt('scLbl','₹'+d.sr+'/unit · slab '+(si+1));

  // Alert banner
  const ab=document.getElementById('alertBanner');
  if(d.al){ab.textContent='⚠ '+d.al;ab.style.display='block';}
  else{ab.style.display='none';}

  // Footer
  const u=parseInt(d.up);
  txt('fUp','UPTIME: '+String(Math.floor(u/3600)).padStart(2,'0')+':'+
    String(Math.floor(u%3600/60)).padStart(2,'0')+':'+String(u%60).padStart(2,'0'));
  txt('fCli',d.cli+' CLIENT'+(d.cli!==1?'S':''));
  txt('fSIP2','STA: '+d.sip);
}

function txt(id,v){const e=document.getElementById(id);if(e)e.textContent=v;}

function onCfg(c){
  if(c.la!==undefined) document.getElementById('f_la').value=c.la;
  if(c.lc!==undefined) document.getElementById('f_lc').value=c.lc;
}

// Settings
function openCfg(){
  document.getElementById('overlay').classList.add('show');
  if(ws&&ws.readyState===1) ws.send(JSON.stringify({cmd:'getcfg'}));
}
function closeCfg(){ document.getElementById('overlay').classList.remove('show'); }
function saveCfg(){
  if(ws&&ws.readyState===1)
    ws.send(JSON.stringify({
      cmd:'setcfg',
      la:parseFloat(document.getElementById('f_la').value)||10,
      lc:parseFloat(document.getElementById('f_lc').value)||500
    }));
  closeCfg();
}
function resetMeter(){
  if(!confirm('Reset energy & cost to zero?')) return;
  if(ws&&ws.readyState===1) ws.send(JSON.stringify({cmd:'reset'}));
  closeCfg();
}

window.addEventListener('resize',()=>{
  drawLine('cPow',pHist,'#00ff87','#00ff8720',110);
  drawLine('cCost',cHist,'#ffc107','#ffc10718',88);
  drawSlabChart(lastKwh);
});

drawSlabChart(0);
connect();
</script>
</body>
</html>

void setup() {
    Serial.begin(115200);
    Serial.println("\n[BOOT] Smart Energy Meter v3.1");

    Wire.begin(21, 22);   // SDA=21, SCL=22
    lcd.init();
    lcd.backlight();
    lcd.clear();
    lcd.setCursor(3, 0); lcd.print("Smart Meter");
    lcd.setCursor(4, 1); lcd.print("v3.1 I2C");
    delay(1200);

    analogReadResolution(12);
    analogSetAttenuation(ADC_11db);
    emon.voltage(PIN_VOLTAGE, V_CAL, PHASE_SHIFT);
    emon.current(PIN_CURRENT, I_CAL);

    WiFi.mode(WIFI_AP_STA);

    lcd.clear();
    lcdPrint(0, "Connecting WiFi ");
    lcdPrint(1, HOME_SSID);
    WiFi.begin(HOME_SSID, HOME_PASS);
    unsigned long wt = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - wt < 12000) {
        delay(400); Serial.print(".");
    }
    Serial.println();

    if (WiFi.status() == WL_CONNECTED) {
        Serial.println("[WiFi] STA: " + WiFi.localIP().toString());
        lcd.clear();
        lcdPrint(0, "WiFi OK Telegram");
        lcdPrint(1, WiFi.localIP().toString().c_str());
    } else {
        Serial.println("[WiFi] STA failed — Telegram offline");
        lcd.clear();
        lcdPrint(0, "No internet!    ");
        lcdPrint(1, "TG offline      ");
    }
    delay(1500);

    WiFi.softAP(AP_SSID, AP_PASS);
    Serial.println("[WiFi] AP: 192.168.4.1");
    lcd.clear();
    lcdPrint(0, "AP:SmartMeter   ");
    lcdPrint(1, "192.168.4.1     ");
    delay(1200);

    ws.onEvent(onWsEvent);
    server.addHandler(&ws);

    server.on("/", HTTP_GET, [](AsyncWebServerRequest* r) {
        r->send_P(200, "text/html", INDEX_HTML);
    });
    server.on("/data", HTTP_GET, [](AsyncWebServerRequest* r) {
        DynamicJsonDocument doc(256);
        doc["v"]    = Vrms;
        doc["i"]    = Irms;
        doc["p"]    = Watts;
        doc["kwh"]  = totalKwh;
        doc["cost"] = totalCost;
        String out; serializeJson(doc, out);
        r->send(200, "application/json", out);
    });
    server.onNotFound([](AsyncWebServerRequest* r) { r->redirect("/"); });
    server.begin();
    Serial.println("[HTTP] Server started");

    bootMs     = millis();
    lastLcdMs  = millis();
    lastHistMs = millis();
    lastEmonMs = millis();

    lcd.clear();
    lcdPrint(0, "V:---  I:---   ");
    lcdPrint(1, "P:---  Rs:---  ");

    Serial.println("[READY] Dashboard: http://192.168.4.1");
}

void loop() {
    unsigned long now = millis();

    if (now - lastEmonMs >= 5000UL) {
        unsigned long t0 = millis();
        emon.calcVI(20, 2000);
        lastEmonLen = millis() - t0;
        lastEmonMs  = millis();

        Vrms  = emon.Vrms;
        Irms  = emon.Irms;
        Watts = emon.apparentPower;

        if (Vrms  < 5.0f)  Vrms  = 0.0f;
        if (Irms  < 0.05f) Irms  = 0.0f;
        if (Watts < 1.0f)  Watts = 0.0f;

        float dt_h  = (float)lastEmonLen / 3600000.0f;
        totalKwh   += (Watts / 1000.0f) * dt_h;

        updateAnalytics();
        updateLCD();
        broadcastWs();
        ws.cleanupClients();

        Serial.printf("[%.1fs] V=%.1fV I=%.3fA P=%.1fW kWh=%.5f Rs=%.2f Slab%d TG=%s\n",
            (float)(now - bootMs) / 1000.0f,
            Vrms, Irms, Watts, totalKwh, totalCost,
            slabIdx(totalKwh) + 1,
            WiFi.status() == WL_CONNECTED ? "OK" : "--");
    }

    if (millis() - lastHistMs >= 1000UL) {
        lastHistMs = millis();
        histPow[histHead]  = Watts;
        histCost[histHead] = totalCost;
        histHead = (histHead + 1) % HIST;
    }

    if (!bootTgDone && (millis() - bootMs >= 30000UL)) {
        String m = "🚀 *Smart Energy Meter ONLINE*\n";
        m += "━━━━━━━━━━━━━━━━━━━━\n";
        m += "⚡ Vrms: " + String(Vrms, 1) + " V\n";
        m += "🔌 Irms: " + String(Irms, 3) + " A\n";
        m += "💡 Power: " + String(Watts, 1) + " W\n";
        m += "━━━━━━━━━━━━━━━━━━━━\n";
        m += "📊 Billing: TSSPDCL Progressive Slabs\n";
        m += "🌐 Dashboard: 192\\.168\\.4\\.1\n";
        m += "📶 WiFi: SmartMeterTSSPDCL / meter2024\n\n";
        m += "Use buttons for quick access:";
        tgSend(m, true);
        bootTgDone = true;
        Serial.println("[TG] Boot alert sent");
    }

    if (limitAmps > 0) {
        if (Irms > limitAmps && !alertedAmps) {
            String m = "🚨 *ALERT: HIGH CURRENT*\n";
            m += "━━━━━━━━━━━━━━━━━━━━\n";
            m += "🔌 Current: *" + String(Irms, 2) + " A*\n";
            m += "⚠️ Limit: " + String(limitAmps, 1) + " A\n";
            m += "💡 Power: " + String(Watts, 1) + " W\n";
            m += "📊 Slab: " + String(slabIdx(totalKwh) + 1) + "\n";
            m += "━━━━━━━━━━━━━━━━━━━━\n";
            m += "⚡ Check load immediately\\!";
            tgSend(m, true);
            alertedAmps = true;
            Serial.println("[TG] High current alert sent");
        } else if (Irms <= limitAmps * 0.85f) {
            alertedAmps = false;
        }
    }

    if (limitRs > 0 && !alertedCost && totalCost >= limitRs) {
        String m = "💰 *ALERT: COST LIMIT REACHED*\n";
        m += "━━━━━━━━━━━━━━━━━━━━\n";
        m += "💸 Total Cost: *₹" + String(totalCost, 2) + "*\n";
        m += "🎯 Your Limit: ₹" + String(limitRs, 0) + "\n";
        m += "📦 Energy: " + String(totalKwh, 4) + " kWh\n";
        m += "📊 Slab: " + String(slabIdx(totalKwh) + 1) +
             " @ ₹" + String(SLABS[slabIdx(totalKwh)].rate, 2) + "/unit\n";
        if (projMonthCost > 0)
            m += "📅 Proj\\. bill: ₹" + String(projMonthCost, 0) + "/month\n";
        m += "━━━━━━━━━━━━━━━━━━━━\n";
        m += "Reset counter on dashboard if needed\\.";
        tgSend(m, true);
        alertedCost = true;
        Serial.println("[TG] Cost limit alert sent");
    }

    pollTelegram();
    delay(10);
}
