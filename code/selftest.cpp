#include "selftest.h"
#include "config_manager.h"
#include "MCP3208.h"
#include <ArduinoJson.h>
#include <WiFi.h>
#include <SD.h>
#include <esp_ota_ops.h>
#include <esp_mac.h>

extern const char* DEVICE_VERSION;
extern const char* DEVICE_MODEL;
extern const char* DEVICE_ID;
extern const char* lastResetReason;
extern bool apModeActive;
extern bool wifiConnected;
extern MCP3208 adc;
extern float pressureIn, pressureOut, ambientTemp, waterTemp, flow;
extern float currentL1, currentL2, currentL3;
extern volatile uint32_t flowPulsesTotal;
extern volatile uint32_t flowGlitchCount;

#ifndef AQS_BUILD_NUMBER
#define AQS_BUILD_NUMBER 0
#endif

// What each MCP3208 channel is wired to (see code.ino and ACS712_handler.h)
static const char* const ADC_CHANNELS[8] = {
    "ambient_temp", "pressure_out", "pressure_in", "water_temp",
    "current_l1", "current_l2", "current_l3", "unused"
};
static const float ADC_VREF = 5.0f;
static const int ADC_SAMPLES = 4;

static const char* sdTypeName(uint8_t t) {
    switch (t) {
        case CARD_MMC:  return "MMC";
        case CARD_SD:   return "SDSC";
        case CARD_SDHC: return "SDHC/SDXC";
        case CARD_NONE: return "none";
        default:        return "unknown";
    }
}

static String readSmallFile(const char* path) {
    File f = SD.open(path, FILE_READ);
    if (!f) return String();
    String s = f.readString();
    f.close();
    s.trim();
    return s;
}

static void buildSelfTest(JsonDocument& doc) {
    JsonObject fw = doc.createNestedObject("firmware");
    fw["version"]      = DEVICE_VERSION;
    fw["build"]        = AQS_BUILD_NUMBER;
    fw["model"]        = DEVICE_MODEL;
    fw["id"]           = DEVICE_ID;
    fw["device_type"]  = config.device_type;
    const esp_partition_t* running = esp_ota_get_running_partition();
    fw["partition"]    = running ? running->label : "?";
    fw["sdk"]          = ESP.getSdkVersion();

    JsonObject chip = doc.createNestedObject("chip");
    chip["model"]          = ESP.getChipModel();
    chip["revision"]       = ESP.getChipRevision();
    chip["cores"]          = ESP.getChipCores();
    chip["cpu_mhz"]        = ESP.getCpuFreqMHz();
    chip["flash_mb"]       = ESP.getFlashChipSize() / (1024 * 1024);
    // From the eFuses: WiFi.macAddress() is wrong in AP mode (station never started)
    uint8_t m[6];
    esp_read_mac(m, ESP_MAC_WIFI_STA);
    char mac[18];
    snprintf(mac, sizeof(mac), "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
    chip["mac"]            = mac;
    chip["uptime_s"]       = millis() / 1000;
    chip["reset_reason"]   = lastResetReason;
    chip["free_heap"]      = ESP.getFreeHeap();
    chip["min_free_heap"]  = ESP.getMinFreeHeap();

    JsonObject net = doc.createNestedObject("network");
    net["mode"] = apModeActive ? "ap" : "station";
    if (apModeActive) {
        net["ap_ssid"]    = WiFi.softAPSSID();
        net["ap_ip"]      = WiFi.softAPIP().toString();
        net["ap_mac"]     = WiFi.softAPmacAddress();
        net["ap_clients"] = WiFi.softAPgetStationNum();
    }
    net["wifi_configured"] = config.wifi_ssid.length() > 0;
    if (config.wifi_ssid.length()) net["wifi_ssid"] = config.wifi_ssid;
    net["wifi_connected"] = wifiConnected;
    if (wifiConnected) {
        net["ip"]   = WiFi.localIP().toString();
        net["rssi"] = WiFi.RSSI();
    }

    // Card size comes from the card itself and is quick to read; free space
    // would need a scan of the whole FAT, which can take seconds on a big card
    JsonObject sd = doc.createNestedObject("sd");
    uint8_t type = SD.cardType();
    bool mounted = type != CARD_NONE;
    sd["mounted"] = mounted;
    sd["type"]    = sdTypeName(type);
    if (mounted) {
        sd["size_mb"]     = (uint32_t)(SD.cardSize() / (1024 * 1024));
        sd["index_html"]  = SD.exists("/index.html");
        sd["config_json"] = SD.exists("/config.json");
        String ui = readSmallFile("/ui_version.txt");
        if (ui.length()) sd["ui_version"] = ui;
        else             sd["ui_version"] = nullptr;
    }

    // A few readings per channel. An MCP3208 that doesn't answer reads the
    // same rail on every channel (all 0 or all 4095); a working one with
    // nothing wired reads whatever the floating inputs settle at.
    JsonObject a = doc.createNestedObject("adc");
    JsonArray ch = a.createNestedArray("channels");
    uint16_t lo = 4095, hi = 0;
    for (int c = 0; c < 8; c++) {
        uint32_t sum = 0;
        for (int i = 0; i < ADC_SAMPLES; i++) {
            uint16_t v = adc.analogRead(c);
            if (v < lo) lo = v;
            if (v > hi) hi = v;
            sum += v;
        }
        uint16_t raw = sum / ADC_SAMPLES;
        JsonObject o = ch.createNestedObject();
        o["ch"]   = c;
        o["name"] = ADC_CHANNELS[c];
        o["raw"]  = raw;
        o["v"]    = roundf(raw * ADC_VREF / 4095.0f * 1000.0f) / 1000.0f;
    }
    a["status"] = hi == 0 ? "no_response_low" : lo == 4095 ? "no_response_high" : "responding";

    // What the control loop last made of them (null: no reading)
    JsonObject s = doc.createNestedObject("sensors");
    s["pressure_in"]  = pressureIn;
    s["pressure_out"] = pressureOut;
    s["water_temp"]   = waterTemp;
    s["ambient_temp"] = ambientTemp;
    s["current_l1"]   = currentL1;
    s["current_l2"]   = currentL2;
    s["current_l3"]   = currentL3;
    s["flow_lpm"]     = flow;
    s["flow_pulses"]  = flowPulsesTotal;
    s["flow_glitches"] = flowGlitchCount;
}

// The page: one self-contained document, no files from the SD card. It reads
// /api/selftest every 2 s. English or Portuguese, from the browser's language.
static const char SELFTEST_HTML[] PROGMEM = R"rawliteral(<!DOCTYPE html>
<html><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>AquaSensys self-test</title>
<style>
:root{--bg:#14232b;--card:#1d313b;--row:#253c47;--fg:#e6f0f3;--mute:#9fb3bb;--ok:#2fd18b;--warn:#f0b43c;--bad:#ff6b6b;--acc:#2ee6d6}
*{box-sizing:border-box}body{margin:0;background:var(--bg);color:var(--fg);font:15px/1.45 system-ui,-apple-system,Segoe UI,Roboto,sans-serif}
main{max-width:860px;margin:0 auto;padding:16px}h1{font-size:22px;margin:4px 0 2px}.sub{color:var(--mute);margin-bottom:14px}
.banner{padding:12px 14px;border-radius:10px;margin-bottom:14px;background:#4a3a14;border:1px solid var(--warn)}
.banner.bad{background:#4a1d1d;border-color:var(--bad)}.banner.hide{display:none}
.grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(260px,1fr));gap:12px}
.card{background:var(--card);border-radius:12px;padding:12px 14px}.card h2{font-size:15px;margin:0 0 8px;color:var(--acc)}
.r{display:flex;justify-content:space-between;gap:10px;padding:5px 0;border-bottom:1px solid var(--row)}.r:last-child{border:0}
.r span:first-child{color:var(--mute)}.r span:last-child{font-family:ui-monospace,Consolas,monospace;text-align:right;word-break:break-all}
.ok{color:var(--ok)}.warn{color:var(--warn)}.bad{color:var(--bad)}
table{width:100%;border-collapse:collapse;font-size:14px}td,th{padding:4px 6px;text-align:left;border-bottom:1px solid var(--row)}
th{color:var(--mute);font-weight:500}.n{text-align:right}td.n{font-family:ui-monospace,Consolas,monospace}
.wide{grid-column:1/-1}a{color:var(--acc)}.links a{margin-right:16px}
button{background:var(--acc);color:#062b28;border:0;border-radius:8px;padding:8px 14px;font-weight:600;cursor:pointer}
button:disabled{opacity:.5}#zipmsg{margin-top:8px}
</style></head><body><main>
<h1>AquaSensys</h1><div class="sub" id="sub">…</div>
<div class="banner hide" id="banner"></div>
<div class="card wide" id="zipcard" style="display:none;margin-bottom:12px"><h2 data-t="installUi"></h2>
<p data-t="installUiHelp" style="margin:0 0 8px"></p>
<input type="file" id="zip" accept=".zip"> <button id="zipbtn" disabled data-t="install"></button><div id="zipmsg"></div></div>
<div class="grid">
<div class="card"><h2 data-t="firmware"></h2><div id="fw"></div></div>
<div class="card"><h2 data-t="chip"></h2><div id="chip"></div></div>
<div class="card"><h2 data-t="network"></h2><div id="net"></div></div>
<div class="card"><h2 data-t="sd"></h2><div id="sd"></div></div>
<div class="card wide"><h2 data-t="adc"></h2><div id="adcst" style="margin-bottom:6px"></div>
<table><thead><tr><th>Ch</th><th data-t="input"></th><th class="n">Raw</th><th class="n">V</th><th class="n" data-t="reading"></th></tr></thead><tbody id="adc"></tbody></table></div>
<div class="card"><h2 data-t="flow"></h2><div id="flow"></div></div>
<div class="card links"><h2 data-t="tools"></h2><a href="/update" data-t="fwUpdate"></a><a href="/upload" data-t="files"></a><a href="/update.log">update.log</a><a href="/api/selftest">JSON</a></div>
</div>
<div class="sub" id="err" style="margin-top:12px"></div>
</main><script>
const T={en:{firmware:"Firmware",chip:"Chip",network:"Network",sd:"microSD card",adc:"ADC (MCP3208)",flow:"Flow sensor",tools:"Tools",
version:"Version",build:"Build",model:"Model",type:"Device type",partition:"Running slot",mac:"MAC address",cpu:"CPU",flash:"Flash",uptime:"Uptime",
reset:"Reset reason",heap:"Free memory",minheap:"Lowest free memory",mode:"Mode",apSsid:"Access point",apIp:"IP",clients:"Connected clients",
wifi:"WiFi network",connected:"Connected",ip:"IP",rssi:"Signal",detected:"Detected",cardType:"Type",size:"Size",index:"Web interface (index.html)",
config:"config.json",ui:"Web UI version",input:"Input",reading:"Reading",pulses:"Pulses since start",lpm:"Flow",glitches:"Rejected pulses",
yes:"yes",no:"no",none:"none",responding:"Responding",noResp:"Not responding: every channel reads ",fwUpdate:"Firmware update",files:"SD files",
noSd:"No microSD card detected. The web interface and the settings (config.json) live on the card: insert a FAT32 card and restart the unit.",
noIndex:"The microSD card has no web interface. Install sd-assets.zip from the release below, or copy its files to the card.",
apMode:"No WiFi configured: the unit runs its own access point.",
installUi:"Install the web interface",installUiHelp:"Choose sd-assets.zip from the firmware's release on GitHub. The unit extracts it to the card.",
install:"Install",installing:"Installing…",installed:"Installed %d files. Reloading…",failed:"Failed: ",offline:"Unit not answering",
ambient_temp:"Ambient temperature",pressure_out:"Outlet pressure",pressure_in:"Inlet pressure",water_temp:"Water temperature",
current_l1:"Current L1",current_l2:"Current L2",current_l3:"Current L3",unused:"Unused"},
pt:{firmware:"Firmware",chip:"Chip",network:"Rede",sd:"Cartão microSD",adc:"ADC (MCP3208)",flow:"Sensor de caudal",tools:"Ferramentas",
version:"Versão",build:"Build",model:"Modelo",type:"Tipo de equipamento",partition:"Slot em uso",mac:"Endereço MAC",cpu:"CPU",flash:"Flash",uptime:"Tempo ligado",
reset:"Razão do reinício",heap:"Memória livre",minheap:"Memória livre mínima",mode:"Modo",apSsid:"Ponto de acesso",apIp:"IP",clients:"Clientes ligados",
wifi:"Rede WiFi",connected:"Ligado",ip:"IP",rssi:"Sinal",detected:"Detetado",cardType:"Tipo",size:"Tamanho",index:"Interface web (index.html)",
config:"config.json",ui:"Versão da interface",input:"Entrada",reading:"Leitura",pulses:"Impulsos desde o arranque",lpm:"Caudal",glitches:"Impulsos rejeitados",
yes:"sim",no:"não",none:"nenhuma",responding:"A responder",noResp:"Sem resposta: todos os canais leem ",fwUpdate:"Atualizar firmware",files:"Ficheiros do SD",
noSd:"Não foi detetado nenhum cartão microSD. A interface web e as definições (config.json) estão no cartão: insere um cartão FAT32 e reinicia a unidade.",
noIndex:"O cartão microSD não tem a interface web. Instala o sd-assets.zip da release, abaixo, ou copia os ficheiros para o cartão.",
apMode:"Sem WiFi configurado: a unidade está no seu próprio ponto de acesso.",
installUi:"Instalar a interface web",installUiHelp:"Escolhe o sd-assets.zip da release do firmware no GitHub. A unidade extrai-o para o cartão.",
install:"Instalar",installing:"A instalar…",installed:"%d ficheiros instalados. A recarregar…",failed:"Falhou: ",offline:"A unidade não responde",
ambient_temp:"Temperatura ambiente",pressure_out:"Pressão de saída",pressure_in:"Pressão de entrada",water_temp:"Temperatura da água",
current_l1:"Corrente L1",current_l2:"Corrente L2",current_l3:"Corrente L3",unused:"Livre"}};
const L=T[(navigator.language||"en").toLowerCase().startsWith("pt")?"pt":"en"];
document.querySelectorAll("[data-t]").forEach(e=>e.textContent=L[e.dataset.t]);
const $=id=>document.getElementById(id);
const esc=s=>String(s).replace(/[&<>"]/g,c=>({"&":"&amp;","<":"&lt;",">":"&gt;",'"':"&quot;"}[c]));
const yn=(b,good=true)=>`<b class="${b===good?"ok":"bad"}">${b?L.yes:L.no}</b>`;
const rows=a=>a.filter(x=>x).map(([k,v])=>`<div class="r"><span>${L[k]||k}</span><span>${v}</span></div>`).join("");
const dur=s=>{const d=Math.floor(s/86400),h=Math.floor(s%86400/3600),m=Math.floor(s%3600/60);return (d?d+"d ":"")+h+"h "+m+"m "+(s%60)+"s"};
const kb=b=>(b/1024).toFixed(1)+" KB";
const num=(v,u,d=2)=>v===null||v===undefined?"—":Number(v).toFixed(d)+" "+u;
const READ={pressure_in:["pressure_in","bar"],pressure_out:["pressure_out","bar"],water_temp:["water_temp","°C",1],ambient_temp:["ambient_temp","°C",1],
current_l1:["current_l1","A"],current_l2:["current_l2","A"],current_l3:["current_l3","A"]};
let zipShown=false;
function render(d){
 const f=d.firmware,c=d.chip,n=d.network,s=d.sd,a=d.adc,x=d.sensors;
 $("sub").textContent=`${f.model} · v${f.version} · ${c.mac}`;
 $("fw").innerHTML=rows([["version",esc(f.version)],["build",f.build||"—"],["model",esc(f.model)],["type",esc(f.device_type)],["partition",esc(f.partition)],["SDK",esc(f.sdk)]]);
 $("chip").innerHTML=rows([["mac",esc(c.mac)],["model",`${esc(c.model)} rev ${c.revision}`],["cpu",`${c.cores} × ${c.cpu_mhz} MHz`],["flash",c.flash_mb+" MB"],
  ["uptime",dur(c.uptime_s)],["reset",esc(c.reset_reason)],["heap",kb(c.free_heap)],["minheap",kb(c.min_free_heap)]]);
 $("net").innerHTML=rows([["mode",n.mode==="ap"?L.apSsid:"WiFi"],n.mode==="ap"&&["apSsid",esc(n.ap_ssid)],n.mode==="ap"&&["apIp",esc(n.ap_ip)],
  n.mode==="ap"&&["clients",n.ap_clients],["wifi",n.wifi_configured?esc(n.wifi_ssid):`<span class="warn">${L.none}</span>`],
  n.wifi_configured&&["connected",yn(n.wifi_connected)],n.wifi_connected&&["ip",esc(n.ip)],n.wifi_connected&&["rssi",n.rssi+" dBm"]]);
 $("sd").innerHTML=rows([["detected",yn(s.mounted)],s.mounted&&["cardType",esc(s.type)],s.mounted&&["size",(s.size_mb/1024).toFixed(1)+" GB"],
  s.mounted&&["index",yn(s.index_html)],s.mounted&&["config",yn(s.config_json)],s.mounted&&["ui",s.ui_version?esc(s.ui_version):"—"]]);
 $("adcst").innerHTML=a.status==="responding"?`<b class="ok">${L.responding}</b>`:`<b class="bad">${L.noResp}${a.status==="no_response_low"?0:4095}</b>`;
 $("adc").innerHTML=a.channels.map(ch=>{const r=READ[ch.name];return `<tr><td>${ch.ch}</td><td>${L[ch.name]||ch.name}</td><td class="n">${ch.raw}</td><td class="n">${ch.v.toFixed(3)}</td><td class="n">${r?num(x[r[0]],r[1],r[2]):""}</td></tr>`}).join("");
 $("flow").innerHTML=rows([["pulses",x.flow_pulses],["lpm",num(x.flow_lpm,"L/min",1)],["glitches",x.flow_glitches]]);
 const b=$("banner");let msg="",bad=false;
 if(!s.mounted){msg=L.noSd;bad=true}else if(!s.index_html){msg=L.noIndex}else if(n.mode==="ap"){msg=L.apMode}
 b.className="banner"+(msg?"":" hide")+(bad?" bad":"");b.textContent=msg;
 const z=s.mounted&&!s.index_html;if(z!==zipShown){$("zipcard").style.display=z?"block":"none";zipShown=z}
 $("err").textContent="";
}
async function tick(){try{const r=await fetch("/api/selftest",{cache:"no-store"});render(await r.json())}catch(e){$("err").innerHTML=`<span class="bad">${L.offline}</span>`}}
tick();setInterval(tick,2000);
$("zip").onchange=()=>$("zipbtn").disabled=!$("zip").files.length;
$("zipbtn").onclick=async()=>{const file=$("zip").files[0];if(!file)return;$("zipbtn").disabled=true;$("zipmsg").textContent=L.installing;
 const fd=new FormData();fd.append("file",file,file.name);
 try{const r=await fetch("/upload_zip",{method:"POST",body:fd});const j=await r.json();if(!j.success)throw new Error(j.error||r.status);
  $("zipmsg").innerHTML=`<span class="ok">${L.installed.replace("%d",(j.files||[]).length)}</span>`;setTimeout(()=>location.href="/",2500)}
 catch(e){$("zipmsg").innerHTML=`<span class="bad">${L.failed}${esc(e.message)}</span>`;$("zipbtn").disabled=false}};
</script></body></html>)rawliteral";

void sendSelfTestPage(AsyncWebServerRequest* request) {
    AsyncWebServerResponse* response = request->beginResponse_P(200, "text/html",
                                                                (const uint8_t*)SELFTEST_HTML,
                                                                strlen_P(SELFTEST_HTML));
    response->addHeader("Cache-Control", "no-store");
    request->send(response);
}

void setupSelfTestRoutes(AsyncWebServer& server) {
    server.on("/selftest", HTTP_GET, [](AsyncWebServerRequest* request) {
        sendSelfTestPage(request);
    });
    server.on("/api/selftest", HTTP_GET, [](AsyncWebServerRequest* request) {
        DynamicJsonDocument doc(3072);
        buildSelfTest(doc);
        String json;
        serializeJson(doc, json);
        AsyncWebServerResponse* response = request->beginResponse(200, "application/json", json);
        response->addHeader("Cache-Control", "no-store");
        request->send(response);
    });
}
