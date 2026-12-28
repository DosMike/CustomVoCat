#include "vocat_web.h"
#include "vocat_audio.h"
#include "vocat_battery.h"
#include "vocat_config.h"
#include "vocat_diag.h"
#include "vocat_display.h"
#include "vocat_hal.h"
#include "vocat_net.h"
#include "vocat_realtime.h"
#include "vocat_time.h"
#include "vocat_upnp.h"

#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mbedtls/base64.h"

static const char *TAG = "vocat_web";

#define MAX_UPLOAD_BYTES (512 * 1024)

static httpd_handle_t s_server = NULL;

/* =========================================================================
 * Helpers
 * ========================================================================= */

static void set_cors_headers(httpd_req_t *req)
{
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "GET, POST, OPTIONS");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Headers", "Content-Type, Authorization, Mcp-Session-Id");
}

static char *recv_body_psram(httpd_req_t *req, size_t max_bytes, size_t *out_len)
{
    size_t len = req->content_len;
    if (len == 0 || len > max_bytes) {
        if (out_len) *out_len = 0;
        return NULL;
    }
    char *buf = heap_caps_malloc(len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) buf = malloc(len + 1);
    if (!buf) return NULL;

    size_t got = 0;
    while (got < len) {
        int r = httpd_req_recv(req, buf + got, len - got);
        if (r <= 0) {
            if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
            free(buf);
            return NULL;
        }
        got += (size_t)r;
    }
    buf[got] = '\0';
    if (out_len) *out_len = got;
    return buf;
}

static esp_err_t send_json(httpd_req_t *req, cJSON *obj, const char *status)
{
    set_cors_headers(req);
    if (status) httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    char *s = cJSON_PrintUnformatted(obj);
    if (!s) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
    }
    esp_err_t ret = httpd_resp_send(req, s, HTTPD_RESP_USE_STRLEN);
    free(s);
    return ret;
}

static void url_decode(char *s)
{
    char *r = s, *w = s;
    while (*r) {
        if (*r == '%' && isxdigit((unsigned char)r[1]) && isxdigit((unsigned char)r[2])) {
            char hex[3] = { r[1], r[2], 0 };
            *w++ = (char)strtol(hex, NULL, 16);
            r += 3;
        } else if (*r == '+') {
            *w++ = ' ';
            r++;
        } else {
            *w++ = *r++;
        }
    }
    *w = '\0';
}

/* =========================================================================
 * ESP-Style Web Configuration Portal (Single-Page Dark HTML/JS)
 * ========================================================================= */

static const char INDEX_HTML[] =
"<!DOCTYPE html><html lang='de'><head><meta charset='utf-8'>"
"<meta name='viewport' content='width=device-width,initial-scale=1'>"
"<title>CustomVoCat — Config & Control</title>"
"<style>"
"*{box-sizing:border-box}body{margin:0;font-family:system-ui,-apple-system,sans-serif;background:#0e121a;color:#e5ebf5}"
".wrap{max-width:860px;margin:0 auto;padding:18px}"
"h1{margin:0 0 4px;font-size:1.5rem;display:flex;align-items:center;gap:10px}"
".badge{font-size:.75rem;padding:3px 9px;border-radius:99px;background:#1d2a40;color:#7ec8ff}"
".grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(320px,1fr));gap:14px;margin-top:14px}"
".card{background:#161c28;border:1px solid #263147;border-radius:12px;padding:16px}"
".card h2{margin:0 0 12px;font-size:1rem;color:#8bb4ff}"
"label{display:block;font-size:.82rem;color:#9eb0cc;margin:8px 0 3px}"
"input,select,textarea{width:100%;padding:8px 10px;border-radius:7px;border:1px solid #2d3a54;background:#0c1018;color:#eef3fc;font-size:.9rem}"
"textarea{min-height:74px;resize:vertical}"
".row{display:flex;gap:8px;align-items:center}"
"button{cursor:pointer;border:0;border-radius:8px;padding:9px 14px;font-weight:600;background:#2f7bf6;color:#fff}"
"button.sec{background:#263248;color:#d6e2f5}button.danger{background:#c23b45}"
".kv{display:flex;justify-content:space-between;padding:5px 0;border-bottom:1px solid #20293a;font-size:.86rem}"
".kv span:first-child{color:#8c9db8}.msg{margin-top:10px;padding:9px 12px;border-radius:8px;background:#1a2b22;color:#7ef0a8;display:none}"
".errbar{margin-top:12px;padding:12px 14px;border-radius:10px;background:#32141a;border:1px solid #d9464f;color:#ffd8db;display:none}"
".loglist{max-height:220px;overflow-y:auto;font-family:ui-monospace,SFMono-Regular,monospace;font-size:.8rem;background:#0b0f17;border:1px solid #222d42;border-radius:8px;padding:8px}"
".logrow{padding:4px 0;border-bottom:1px solid #182032;display:flex;gap:8px;align-items:flex-start}"
".lvl-ERROR{color:#ff7b82;font-weight:700}.lvl-WARN{color:#ffca6b;font-weight:700}.lvl-INFO{color:#78c6ff}"
"code{background:#0b0f17;padding:2px 6px;border-radius:4px;font-size:.82rem;color:#93d5ff}"
"</style></head><body><div class='wrap'>"
"<h1>ESP-VoCat <span class='badge' id='netBadge'>loading...</span></h1>"
"<div style='color:#8c9db8;font-size:.86rem'>WakeWord &bull; OpenAI Realtime &bull; MCP Image &amp; Media &bull; UPnP AV</div>"
"<div id='errBanner' class='errbar'><div class='row' style='justify-content:space-between;align-items:flex-start'>"
"<div><div style='font-weight:700;font-size:.96rem' id='errTitle'></div>"
"<div style='font-size:.86rem;margin-top:3px' id='errMsg'></div>"
"<div style='font-size:.76rem;color:#f0a3aa;margin-top:4px' id='errMeta'></div></div>"
"<button class='danger' style='padding:6px 10px;font-size:.8rem' onclick='clearErr()'>Quittieren</button>"
"</div></div>"
"<div id='msg' class='msg'></div>"
"<div class='grid'>"
"<div class='card'><h2>System Status</h2>"
"<div id='statusBox'>Lade...</div>"
"<div class='row' style='margin-top:12px;flex-wrap:wrap'>"
"<button class='sec' onclick='refreshStatus()'>Refresh</button>"
"<button class='sec' onclick='mcpCall(\"display_clear\",{})'>Clear Screen</button>"
"<button class='sec' onclick='mcpCall(\"media_stop\",{})'>Stop Media</button>"
"<button class='danger' onclick='rebootDev()'>Reboot</button>"
"</div></div>"
"<div class='card'><h2>Wi-Fi &amp; Device</h2>"
"<label>Device Name (mDNS / UPnP)</label><input id='device_name'>"
"<label>Wi-Fi SSID</label><div class='row'><input id='wifi_ssid'><button class='sec' onclick='scanWifi()'>Scan</button></div>"
"<div id='scanList' style='margin-top:6px;font-size:.82rem'></div>"
"<label>Wi-Fi Password</label><input id='wifi_pass' type='password' placeholder='(unchanged if empty)'>"
"<div class='row' style='margin-top:8px'><button class='sec' onclick='testWifi(true)'>WLAN testen &amp; speichern</button>"
"<span id='wifiTestMsg' style='font-size:.82rem;color:#9eb0cc'></span></div>"
"<label>MCP Bearer Token (optional)</label><input id='mcp_token' type='password' placeholder='optional auth token'>"
"</div>"
"<div class='card'><h2>Realtime AI &amp; WakeWord</h2>"
"<div class='row' style='align-items:flex-end'>"
"<div style='flex:1'><label>Provider</label>"
"<select id='ai_provider' onchange='onProviderChange()'>"
"<option value='openai'>OpenAI Realtime (Proxy / Cloud)</option>"
"<option value='gemini'>Google Gemini Live</option>"
"<option value='local'>Lokal (LM Studio / Ollama / llama.cpp)</option>"
"</select></div>"
"<label style='display:flex;align-items:center;gap:6px;margin:0 0 8px 6px;white-space:nowrap;cursor:pointer'>"
"<input id='ai_manual' type='checkbox' style='width:auto' onchange='toggleAiManual()'> Manuell</label></div>"
"<label>Realtime WebSocket URL</label>"
"<input id='realtime_url' placeholder='ws://&lt;HOST&gt;:8765/v1/realtime/proxy' oninput='validateAi()'>"
"<label>API Key</label><input id='openai_api_key' type='password' placeholder='sk-...' oninput='validateAi()'>"
"<div class='row'><div style='flex:1'><label>Model</label>"
"<select id='openai_model_sel' onchange='openai_model.value=this.value;validateAi()'></select>"
"<input id='openai_model' maxlength='63' placeholder='Modellname...' style='display:none' oninput='validateAi()'>"
"</div><div style='flex:1'><label>Voice</label>"
"<select id='openai_voice_sel' onchange='openai_voice.value=this.value;validateAi()'></select>"
"<input id='openai_voice' maxlength='31' placeholder='Stimme...' style='display:none' oninput='validateAi()'>"
"</div></div>"
"<div id='aiWarnBox' style='display:none;margin-top:8px;padding:8px 10px;border-radius:8px;background:#2b2210;border:1px solid #c98a1c;color:#ffe09c;font-size:.82rem;line-height:1.4'></div>"
"<label>System Prompt (<span id='promptLen'>0</span>/1023)</label><textarea id='system_prompt' maxlength='1023' rows='5' oninput='promptLen.textContent=this.value.length'></textarea>"
"<label style='display:flex;align-items:center;gap:8px;margin-top:10px'>"
"<input id='wakeword_enabled' type='checkbox' style='width:auto'> WakeWord aktiv (\"Hey, VoCat!\")</label>"
"</div>"
"<div class='card'><h2>Hardware &amp; Schnelltest</h2>"
"<label>Lautst&auml;rke: <span id='volVal'>75</span>%</label>"
"<input id='volume' type='range' min='0' max='100' oninput='volVal.textContent=this.value'>"
"<label>Helligkeit: <span id='briVal'>85</span>%</label>"
"<input id='brightness' type='range' min='5' max='100' oninput='briVal.textContent=this.value'>"
"<label>Idle-Schlafmodus (nach 1 Min. Inaktivit&auml;t)</label>"
"<select id='idle_sleep_mode'><option value='0'>Uhrzeit bei 50% Helligkeit</option><option value='1'>Display ausschalten (0%)</option><option value='2'>Immer wach</option></select>"
"<label>Alarm-Audio URL (leer = klassischer ansteigender Wecker-Piepton)</label>"
"<input id='alarm_audio_uri' placeholder='optional: http://.../alarm.mp3 oder UPnP-URL'>"
"<hr style='border-color:#232e42;margin:14px 0'>"
"<label>Bild auf Display anzeigen (JPEG/PNG/BMP)</label>"
"<div class='row'><input id='imgFile' type='file' accept='image/*'><button class='sec' onclick='uploadImg()'>Zeigen</button></div>"
"<label>Audio URL abspielen (WAV/MP3)</label>"
"<div class='row'><input id='audioUrl' placeholder='http://.../song.mp3'><button class='sec' onclick='playUrl()'>Play</button></div>"
"</div>"
"<div class='card' style='grid-column:1/-1'><h2>Zeit, Timer &amp; Wecker (max. 3)</h2>"
"<div class='row' style='justify-content:space-between;flex-wrap:wrap;margin-bottom:8px'>"
"<div id='clockBox' style='font-size:1.1rem;font-weight:700;color:#7ef0a8'>Uhrzeit l&auml;dt...</div>"
"<div class='row'>"
"<button class='sec' onclick='adoptBrowserTz()'>Browser-Zeitzone &uuml;bernehmen</button>"
"<button id='stopAlarmBtn' class='danger' style='display:none' onclick='stopAlarm()'>Alarm stoppen</button>"
"</div></div>"
"<div class='row' style='flex-wrap:wrap'>"
"<div style='flex:1;min-width:170px'><label>Zeitzone (IANA)</label><input id='timezone_name' placeholder='Europe/Berlin'></div>"
"<div style='flex:1;min-width:210px'><label>POSIX TZ-Regel (ESP32)</label><input id='timezone_posix' placeholder='CET-1CEST,M3.5.0,M10.5.0/3'></div>"
"</div>"
"<div id='timerList' style='margin:10px 0'></div>"
"<hr style='border-color:#232e42;margin:10px 0'>"
"<div class='row' style='flex-wrap:wrap'>"
"<div style='flex:1;min-width:110px'><label>Countdown (Sek.)</label><input id='t_dur' type='number' min='1' placeholder='z.B. 300'></div>"
"<div style='flex:1;min-width:110px'><label>oder Uhrzeit (HH:MM)</label><input id='t_at' placeholder='07:00'></div>"
"<div style='flex:1;min-width:120px'><label>Label</label><input id='t_lbl' placeholder='Tee / Wecker'></div>"
"<div style='flex:1;min-width:130px'><label>Aktion</label><select id='t_act'>"
"<option value='alarm'>Alarmton</option><option value='wakeup'>AI Wakeup</option><option value='alarm_and_wakeup'>Alarm + Wakeup</option></select></div>"
"<div style='flex:1;min-width:110px'><label>Wiederholung</label><select id='t_rep'>"
"<option value='none'>Einmalig</option><option value='daily'>T&auml;glich</option><option value='weekdays'>Werktags</option></select></div>"
"</div>"
"<div class='row' style='margin-top:8px'>"
"<input id='t_prompt' placeholder='Optionaler AI-Wakeup-Prompt (z.B. Wecke mich mit dem Wetterbericht)'>"
"<button onclick='addTimer()'>Timer anlegen</button>"
"</div>"
"</div>"
"<div class='card' style='grid-column:1/-1'><div class='row' style='justify-content:space-between;margin-bottom:8px'>"
"<h2 style='margin:0'>Diagnose &amp; Betriebsprotokoll (ohne UART/JTAG)</h2>"
"<div class='row'><button class='sec' style='padding:5px 10px;font-size:.8rem' onclick='refreshLogs()'>Aktualisieren</button>"
"<button class='sec' style='padding:5px 10px;font-size:.8rem' onclick='clearLogs()'>Leeren</button></div></div>"
"<div id='logBox' class='loglist'>Lade Protokoll...</div>"
"</div>"
"</div>"
"<div style='margin-top:14px;display:flex;gap:10px;align-items:center'>"
"<button onclick='saveCfg()'>Konfiguration speichern</button>"
"<span style='font-size:.82rem;color:#8c9db8'>MCP Endpoint: <code id='mcpUrl'>/mcp</code> &bull; UPnP: <code>/upnp/description.xml</code></span>"
"</div></div>"
"<script>"
"const TZ_MAP={'Europe/Berlin':'CET-1CEST,M3.5.0,M10.5.0/3','Europe/Vienna':'CET-1CEST,M3.5.0,M10.5.0/3','Europe/Zurich':'CET-1CEST,M3.5.0,M10.5.0/3',"
"'Europe/Paris':'CET-1CEST,M3.5.0,M10.5.0/3','Europe/Amsterdam':'CET-1CEST,M3.5.0,M10.5.0/3','Europe/Rome':'CET-1CEST,M3.5.0,M10.5.0/3',"
"'Europe/Madrid':'CET-1CEST,M3.5.0,M10.5.0/3','Europe/Warsaw':'CET-1CEST,M3.5.0,M10.5.0/3','Europe/London':'GMT0BST,M3.5.0/1,M10.5.0',"
"'Europe/Lisbon':'WET0WEST,M3.5.0/1,M10.5.0','Europe/Athens':'EET-2EEST,M3.5.0/3,M10.5.0/4','Europe/Helsinki':'EET-2EEST,M3.5.0/3,M10.5.0/4',"
"'America/New_York':'EST5EDT,M3.2.0,M11.1.0','America/Chicago':'CST6CDT,M3.2.0,M11.1.0','America/Los_Angeles':'PST8PDT,M3.2.0,M11.1.0',"
"'Asia/Tokyo':'JST-9','Asia/Shanghai':'CST-8','Australia/Sydney':'AEST-10AEDT,M10.1.0,M4.1.0/3','UTC':'UTC0'};"
"function posixFromBrowser(tz){if(TZ_MAP[tz])return TZ_MAP[tz];const m=new Date().getTimezoneOffset();const s=m>=0?'+':'-';const a=Math.abs(m);return `UTC${s}${Math.floor(a/60)}`+(a%60?':'+String(a%60).padStart(2,'0'):'');}"
"function fmtRem(sec){if(sec==null)return '';const h=Math.floor(sec/3600),m=Math.floor((sec%3600)/60),s=sec%60;return h>0?`${h}:${String(m).padStart(2,'0')}:${String(s).padStart(2,'0')}`:`${String(m).padStart(2,'0')}:${String(s).padStart(2,'0')}`;}"
"function toast(t){const m=document.getElementById('msg');m.textContent=t;m.style.display='block';setTimeout(()=>m.style.display='none',4000)}"
"async function refreshStatus(){"
"const s=await (await fetch('/api/status')).json();"
"document.getElementById('netBadge').textContent=(s.qemu?'QEMU ':'')+s.net_state+' · '+s.ip;"
"document.getElementById('mcpUrl').textContent='http://'+s.ip+'/mcp';"
"document.getElementById('statusBox').innerHTML="
"`<div class='kv'><span>IP / Mode</span><span>${s.ip} (${s.qemu?'QEMU OpenETH':'Wi-Fi'})</span></div>`"
"+`<div class='kv'><span>Akku</span><span>${s.battery_available?(s.battery_percent+'%'+(s.battery_charging?' (Lädt)':(s.battery_time_to_empty_min!=null?(' · Rest '+Math.floor(s.battery_time_to_empty_min/60)+'h '+String(s.battery_time_to_empty_min%60).padStart(2,'0')+'m'):''))+' · '+(s.battery_voltage_mv/1000).toFixed(2)+'V'):'Kein Sensor / USB'}</span></div>`"
"+`<div class='kv'><span>Media Player</span><span>${s.media_state} (Vol ${s.volume}%)</span></div>`"
"+`<div class='kv'><span>Realtime AI</span><span>${s.realtime_active?'ACTIVE':'Standby'}</span></div>`"
"+`<div class='kv'><span>Free RAM / PSRAM</span><span>${Math.round(s.free_heap/1024)} KB / ${Math.round(s.free_psram/1024)} KB</span></div>`"
"+`<div class='kv'><span>UPnP UDN</span><span style='font-size:.76rem'>${s.upnp_uuid}</span></div>`;"
"if(s.last_error){errTitle.textContent='! '+(s.last_error_title||'Betriebsproblem');errMsg.textContent=s.last_error;"
"errMeta.textContent=`Quelle: ${s.last_error_source||'-'} · Code: ${s.last_error_code||'-'} · Zeit: ${s.last_error_time||'-'}`;errBanner.style.display='block';}"
"else{errBanner.style.display='none';}"
"refreshTimers();refreshLogs();}"
"function esc(v){return String(v==null?'':v).replace(/[&<>\"']/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','\"':'&quot;',\"'\":'&#39;'}[c]));}"
"async function refreshLogs(){"
"try{const d=await (await fetch('/api/logs')).json();const rows=d.logs||[];"
"logBox.innerHTML=rows.length?rows.map(r=>`<div class='logrow'><span style='color:#7486a3;min-width:62px'>${esc(r.time)}</span>"
"<span class='lvl-${esc(r.level)}' style='min-width:46px'>${esc(r.level)}</span>"
"<span style='color:#9ec5ff;min-width:74px'>[${esc(r.source)}]</span>"
"<span>${esc(r.message)} <span style='color:#6b7c96'>(${esc(r.code)})</span></span></div>`).join('')"
":'<div style=\"color:#8c9db8\">Keine Ereignisse protokolliert.</div>';}catch(e){}}"
"async function clearErr(){await fetch('/api/logs/clear_error',{method:'POST'});errBanner.style.display='none';refreshStatus();}"
"async function clearLogs(){await fetch('/api/logs/clear',{method:'POST'});refreshLogs();refreshStatus();}"
"async function refreshTimers(){"
"const t=await (await fetch('/api/timers')).json();"
"clockBox.textContent=t.synced?`${t.date} ${t.time} (${t.timezone})`:`Warte auf SNTP (${t.timezone})`;"
"stopAlarmBtn.style.display=t.alarm_ringing?'inline-block':'none';"
"const arr=t.timers||[];"
"timerList.innerHTML=arr.length?arr.map(x=>`<div class='kv'><span><b>${x.id}</b> ${x.label} &bull; <code>${x.action}</code>${x.repeat!=='none'?' ('+x.repeat+')':''}${x.wakeup_prompt?' &mdash; '+x.wakeup_prompt.slice(0,40):''}</span>"
"<span class='row'><span>${x.fire_at||''} ${x.remaining_sec!=null?'('+fmtRem(x.remaining_sec)+')':''}</span><button class='sec' style='padding:4px 9px' onclick='cancelTimer(\"${x.id}\")'>X</button></span></div>`).join('')"
":'<div style=\"color:#8c9db8;font-size:.84rem\">Keine aktiven Timer oder Wecker.</div>';}"
"async function adoptBrowserTz(){"
"const tz=Intl.DateTimeFormat().resolvedOptions().timeZone||'Europe/Berlin';"
"const px=posixFromBrowser(tz);timezone_name.value=tz;timezone_posix.value=px;"
"const r=await fetch('/api/config',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({timezone_name:tz,timezone_posix:px,unix_epoch:Math.floor(Date.now()/1000)})});"
"toast(r.ok?`Zeitzone ${tz} (${px}) uebernommen!`:'Fehler');refreshTimers();}"
"async function addTimer(){"
"const b={label:t_lbl.value||'Timer',action:t_act.value,repeat:t_rep.value};"
"if(t_dur.value)b.duration_seconds=+t_dur.value;else if(t_at.value)b.at=t_at.value;else{toast('Bitte Sekunden oder HH:MM angeben');return;}"
"if(t_prompt.value)b.wakeup_prompt=t_prompt.value;"
"const r=await (await fetch('/api/timers',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify(b)})).json();"
"toast(r.ok?`Timer ${r.id} angelegt!`:('Fehler: '+(r.error||'?')));t_dur.value='';t_at.value='';refreshTimers();}"
"async function cancelTimer(id){await fetch('/api/timers/manage',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({op:'cancel',id})});toast('Timer '+id+' geloescht');refreshTimers();}"
"async function stopAlarm(){await fetch('/api/timers/manage',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({op:'stop_alarm'})});toast('Alarm gestoppt');refreshTimers();}"
"let savedWifiSsid='',hasSavedKey=false,savedKeyMask='';"
"const AI_PRESETS={"
"openai:{urlPh:'ws://<HOST>:8765/v1/realtime/proxy oder wss://api.openai.com/v1/realtime',keyPh:'sk-...',defM:'gpt-realtime-1.5',defV:'ash',"
"models:[['gpt-realtime-1.5','gpt-realtime-1.5'],['gpt-realtime','gpt-realtime'],['gpt-realtime-mini','gpt-realtime-mini'],['gpt-4o-realtime-preview','gpt-4o-realtime-preview'],['gpt-4o-mini-realtime-preview','gpt-4o-mini-realtime-preview']],"
"voices:[['alloy','alloy'],['ash','ash'],['ballad','ballad'],['coral','coral'],['echo','echo'],['sage','sage'],['shimmer','shimmer'],['verse','verse'],['marin','marin'],['cedar','cedar']]},"
"gemini:{urlPh:'ws://<HOST>:8765/v1/realtime/gemini',keyPh:'AIza... (oder leer bei GEMINI_API_KEY in .env)',defM:'gemini-2.5-flash-native-audio-latest',defV:'Aoede',"
"models:[['gemini-2.5-flash-native-audio-latest','gemini-2.5-flash-native-audio-latest'],['gemini-2.5-flash-native-audio-preview-12-2025','gemini-2.5-flash-native-audio-preview-12-2025'],['gemini-3.1-flash-live-preview','gemini-3.1-flash-live-preview'],['gemini-3.8-live','gemini-3.8-live'],['gemini-4-live','gemini-4-live']],"
"voices:[['Aoede','Aoede (warm)'],['Kore','Kore (klar)'],['Puck','Puck (lebendig)'],['Charon','Charon (tief)'],['Fenrir','Fenrir (dynamisch)'],['Leda','Leda (sanft)'],['Orus','Orus (ruhig)'],['Zephyr','Zephyr (hell)']]},"
"local:{urlPh:'ws://<HOST>:8765/v1/realtime',keyPh:'optional (VOCAT_SERVER_API_KEY)',defM:'auto',defV:'de_DE-thorsten-medium',"
"models:[['auto','auto (Server-Standard)'],['qwen3.5','qwen3.5']],"
"voices:[['de_DE-thorsten-medium','de_DE-thorsten-medium'],['de_DE-thorsten-high','de_DE-thorsten-high']]}"
"};"
"function detectProvider(u,m){"
"const ul=(u||'').toLowerCase(),ml=(m||'').toLowerCase();"
"if(ul.includes('/gemini')||ul.includes('generativelanguage.googleapis.com')||ml.startsWith('gemini-'))return 'gemini';"
"if(!ul||ul.includes('api.openai.com')||ul.includes('/proxy')||ml.startsWith('gpt-'))return 'openai';"
"return 'local';}"
"function fillSelect(sel,pairs,curVal){"
"sel.innerHTML=pairs.map(([v,l])=>`<option value='${v}'>${l}</option>`).join('');"
"const match=pairs.some(([v])=>v===curVal);"
"if(match)sel.value=curVal;return match;}"
"function applyProviderUi(snapDefaults){"
"const p=AI_PRESETS[ai_provider.value]||AI_PRESETS.openai;"
"realtime_url.placeholder=p.urlPh;"
"if(!hasSavedKey)openai_api_key.placeholder=p.keyPh;"
"const hasM=fillSelect(openai_model_sel,p.models,openai_model.value);"
"const hasV=fillSelect(openai_voice_sel,p.voices,openai_voice.value);"
"if(snapDefaults&&!ai_manual.checked){"
"if(!hasM){openai_model_sel.value=p.defM;openai_model.value=p.defM;}"
"if(!hasV){openai_voice_sel.value=p.defV;openai_voice.value=p.defV;}}"
"toggleAiManual(true);}"
"function onProviderChange(){applyProviderUi(true);}"
"function toggleAiManual(skipSync){"
"const man=ai_manual.checked;"
"openai_model_sel.style.display=man?'none':'block';openai_model.style.display=man?'block':'none';"
"openai_voice_sel.style.display=man?'none':'block';openai_voice.style.display=man?'block':'none';"
"if(!man&&!skipSync){"
"const p=AI_PRESETS[ai_provider.value]||AI_PRESETS.openai;"
"if(!fillSelect(openai_model_sel,p.models,openai_model.value)){openai_model_sel.value=p.defM;openai_model.value=p.defM;}"
"if(!fillSelect(openai_voice_sel,p.voices,openai_voice.value)){openai_voice_sel.value=p.defV;openai_voice.value=p.defV;}}"
"validateAi();}"
"function validateAi(){"
"const prov=ai_provider.value,u=realtime_url.value.trim(),ul=u.toLowerCase();"
"const k=openai_api_key.value.trim(),m=openai_model.value.trim(),ml=m.toLowerCase(),v=openai_voice.value.trim();"
"const w=[];"
"if(u&&!ul.startsWith('ws://')&&!ul.startsWith('wss://'))w.push('Realtime URL sollte mit ws:// oder wss:// beginnen.');"
"if(prov==='gemini'){"
"if(!u||ul.includes('api.openai.com')||ul.includes('/proxy'))w.push('Fuer Gemini Live nutze ws://<HOST>:8765/v1/realtime/gemini.');"
"else if(!ul.includes('/gemini'))w.push('URL endet nicht auf /gemini (nur ok, falls REALTIME_UPSTREAM_URL=gemini am Server gesetzt ist).');"
"if(k.startsWith('sk-'))w.push('API-Key sieht nach OpenAI (sk-...) aus — Gemini braucht einen Google AI Studio Key (oder leer bei GEMINI_API_KEY in .env).');"
"else if(!k&&hasSavedKey&&savedKeyMask.startsWith('sk-'))w.push('Gespeicherter Key beginnt mit sk- (OpenAI) — fuer Gemini ggf. Google-Key eintragen oder GEMINI_API_KEY in .env nutzen.');"
"if(ml.startsWith('gpt-'))w.push('Modell startet mit gpt- — passt nicht zu Gemini Live.');"
"}else if(prov==='openai'){"
"if(ul.includes('/gemini'))w.push('URL zeigt auf /gemini, aber Provider steht auf OpenAI Realtime.');"
"if(k.startsWith('AIza')||k.startsWith('AQ.'))w.push('API-Key sieht nach Google Gemini aus, nicht nach OpenAI (sk-...).');"
"if((!u||ul.includes('api.openai.com'))&&!k&&!hasSavedKey)w.push('Direkte OpenAI Cloud erfordert einen OpenAI API-Key (sk-...).');"
"if(ml.startsWith('gemini-'))w.push('Modell startet mit gemini- — passt nicht zu OpenAI Realtime.');"
"}else if(prov==='local'){"
"if(!u||ul.includes('api.openai.com')||ul.includes('/proxy')||ul.includes('/gemini'))w.push('Fuer den lokalen Modus (Whisper + Piper) nutze ws://<HOST>:8765/v1/realtime.');"
"}"
"if(!m)w.push('Modellname ist leer (fuer lokale Server z.B. auto eingeben).');"
"if(!v)w.push('Stimme ist leer.');"
"aiWarnBox.style.display=w.length?'block':'none';"
"aiWarnBox.innerHTML=w.map(x=>'&bull; '+x).join('<br>');}"
"async function loadCfg(){"
"const c=await (await fetch('/api/config')).json();"
"savedWifiSsid=c.wifi_ssid||'';hasSavedKey=!!c.has_openai_key;savedKeyMask=c.openai_key_masked||'';"
"for(const k of ['device_name','wifi_ssid','realtime_url','openai_model','openai_voice','system_prompt','timezone_name','timezone_posix','alarm_audio_uri']){document.getElementById(k).value=c[k]||''}"
"ai_provider.value=detectProvider(c.realtime_url,c.openai_model);"
"const p=AI_PRESETS[ai_provider.value]||AI_PRESETS.openai;"
"const knownM=p.models.some(([x])=>x===(c.openai_model||''));"
"const knownV=p.voices.some(([x])=>x===(c.openai_voice||''));"
"ai_manual.checked=!(knownM&&knownV);"
"applyProviderUi(false);"
"promptLen.textContent=system_prompt.value.length;"
"document.getElementById('wakeword_enabled').checked=!!c.wakeword_enabled;"
"document.getElementById('volume').value=c.volume;document.getElementById('volVal').textContent=c.volume;"
"document.getElementById('brightness').value=c.brightness;document.getElementById('briVal').textContent=c.brightness;"
"document.getElementById('idle_sleep_mode').value=String(c.idle_sleep_mode??0);"
"if(c.has_openai_key)document.getElementById('openai_api_key').placeholder='Gespeichert ('+c.openai_key_masked+')';"
"if(c.has_mcp_token)document.getElementById('mcp_token').placeholder='Gespeichert (leer lassen zum Behalten)';validateAi();}"
"async function testWifi(save){"
"const wm=document.getElementById('wifiTestMsg');"
"wm.style.color='#7ec8ff';wm.textContent='Pruefe WLAN-Verbindung (bis 12s)...';"
"try{"
"const r=await fetch('/api/wifi/test',{method:'POST',headers:{'Content-Type':'application/json'},"
"body:JSON.stringify({wifi_ssid:wifi_ssid.value.trim(),wifi_pass:wifi_pass.value,save:!!save})});"
"const j=await r.json();"
"if(j.ok){wm.style.color='#7ef0a8';"
"const link=j.switching_to_sta&&j.ip?` — Setup-AP wird beendet! Web-UI jetzt unter http://${j.ip}/ (oder http://vocat.local/)`:'';"
"wm.textContent=j.message+(j.saved?' (gespeichert)':'')+link;"
"savedWifiSsid=wifi_ssid.value.trim();wifi_pass.value='';if(!j.switching_to_sta)refreshStatus();return true;}"
"wm.style.color='#ff8a8a';wm.textContent=(j.message||'Fehlgeschlagen')+' (alte Daten behalten)';return false;"
"}catch(e){wm.style.color='#ff8a8a';wm.textContent='Netzwerkfehler beim Test (evtl. neue IP?)';return false;}}"
"async function saveCfg(){"
"const ssidNow=wifi_ssid.value.trim();"
"const wifiChanged=(ssidNow!==savedWifiSsid)||!!wifi_pass.value;"
"if(wifiChanged&&ssidNow){const ok=await testWifi(true);if(!ok){toast('WLAN-Test fehlgeschlagen — nicht gespeichert!');return;}}"
"const body={device_name:device_name.value,realtime_url:realtime_url.value,openai_model:openai_model.value,"
"openai_voice:openai_voice.value,system_prompt:system_prompt.value,timezone_name:timezone_name.value,timezone_posix:timezone_posix.value,"
"alarm_audio_uri:alarm_audio_uri.value,wakeword_enabled:wakeword_enabled.checked,"
"volume:+volume.value,brightness:+brightness.value,idle_sleep_mode:+idle_sleep_mode.value};"
"if(openai_api_key.value)body.openai_api_key=openai_api_key.value;"
"if(mcp_token.value)body.mcp_token=mcp_token.value;"
"const r=await fetch('/api/config',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify(body)});"
"toast(r.ok?'Konfiguration gespeichert!':'Fehler beim Speichern');refreshStatus();loadCfg();}"
"async function scanWifi(){scanList.textContent='Scanne...';const a=await (await fetch('/api/wifi/scan')).json();"
"scanList.innerHTML=a.map(n=>`<a href='#' style='color:#7ec8ff;margin-right:10px' onclick='wifi_ssid.value=\"${n.ssid}\";return false'>${n.ssid} (${n.rssi}dBm)</a>`).join('')||'Keine Netze gefunden';}"
"async function uploadImg(){const f=imgFile.files[0];if(!f)return;const r=await fetch('/api/image?caption='+encodeURIComponent(f.name),{method:'POST',body:f});toast(r.ok?'Bild angezeigt!':'Bild-Fehler');}"
"async function mcpCall(name,args){const r=await fetch('/mcp',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({jsonrpc:'2.0',id:1,method:'tools/call',params:{name,arguments:args}})});const j=await r.json();toast(j.result?.content?.[0]?.text||'OK');refreshStatus();}"
"function playUrl(){if(audioUrl.value)mcpCall('media_play_url',{url:audioUrl.value})}"
"async function rebootDev(){await fetch('/api/reboot',{method:'POST'});toast('Neustart...');}"
"loadCfg();refreshStatus();setInterval(refreshStatus,3000);"
"</script></body></html>";

static esp_err_t index_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, INDEX_HTML, HTTPD_RESP_USE_STRLEN);
}

/* =========================================================================
 * REST API Handlers (/api/status, /api/config, /api/wifi/scan, /api/image, /api/reboot)
 * ========================================================================= */

static esp_err_t api_status_handler(httpd_req_t *req)
{
    char ip[32];
    vocat_net_get_ip(ip, sizeof(ip));
    vocat_net_state_t ns = vocat_net_get_state();
    const char *ns_str = (ns == VOCAT_NET_CONNECTED)  ? "CONNECTED" :
                         (ns == VOCAT_NET_AP_SETUP)   ? "AP_SETUP" :
                         (ns == VOCAT_NET_CONNECTING) ? "CONNECTING" : "OFFLINE";

    vocat_media_status_t ms;
    vocat_media_get_status(&ms);
    const char *ms_str = (ms.state == VOCAT_MEDIA_PLAYING) ? "PLAYING" :
                         (ms.state == VOCAT_MEDIA_PAUSED)  ? "PAUSED" : "STOPPED";

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "firmware", "CustomVoCat 1.0.0");
    cJSON_AddBoolToObject(root, "qemu", vocat_net_is_qemu());
    cJSON_AddStringToObject(root, "net_state", ns_str);
    cJSON_AddStringToObject(root, "ip", ip);
    cJSON_AddNumberToObject(root, "rssi", vocat_net_get_rssi());
    cJSON_AddStringToObject(root, "media_state", ms_str);
    cJSON_AddStringToObject(root, "media_uri", ms.uri);
    cJSON_AddStringToObject(root, "media_title", ms.title);
    cJSON_AddNumberToObject(root, "track_index", ms.track_index);
    cJSON_AddNumberToObject(root, "track_count", ms.track_count);
    cJSON_AddNumberToObject(root, "volume", ms.volume);
    cJSON_AddBoolToObject(root, "muted", ms.muted);
    cJSON_AddNumberToObject(root, "brightness", vocat_display_get_brightness());
    cJSON_AddNumberToObject(root, "hw_brightness", vocat_hal_display_get_brightness());
    cJSON_AddStringToObject(root, "sleep_state", vocat_display_get_sleep_state());
    cJSON_AddStringToObject(root, "menu_screen", vocat_display_get_menu_state());
    cJSON_AddBoolToObject(root, "showing_image", vocat_display_is_showing_image());
    cJSON_AddBoolToObject(root, "realtime_active", vocat_realtime_is_active());
    cJSON_AddBoolToObject(root, "mic_muted", vocat_realtime_is_mic_muted());
    cJSON_AddBoolToObject(root, "alarm_ringing", vocat_time_is_alarm_ringing());
    cJSON_AddBoolToObject(root, "time_synced", vocat_time_is_synced());
    vocat_battery_status_t bat;
    vocat_battery_get_status(&bat);
    cJSON_AddBoolToObject(root, "battery_available", bat.available);
    if (bat.available) {
        cJSON_AddNumberToObject(root, "battery_percent", bat.percent);
        cJSON_AddBoolToObject(root, "battery_charging", bat.charging);
        cJSON_AddNumberToObject(root, "battery_voltage_mv", bat.voltage_mv);
        cJSON_AddNumberToObject(root, "battery_current_ma", bat.current_ma);
        cJSON_AddNumberToObject(root, "battery_remaining_mah", bat.remaining_mah);
        cJSON_AddNumberToObject(root, "battery_full_mah", bat.full_mah);
        if (bat.time_to_empty_min >= 0) {
            cJSON_AddNumberToObject(root, "battery_time_to_empty_min", bat.time_to_empty_min);
        }
        if (bat.time_to_full_min >= 0) {
            cJSON_AddNumberToObject(root, "battery_time_to_full_min", bat.time_to_full_min);
        }
    }
    cJSON_AddNumberToObject(root, "free_heap", (double)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    cJSON_AddNumberToObject(root, "free_psram", (double)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    cJSON_AddStringToObject(root, "upnp_uuid", vocat_config_get_uuid());
    vocat_diag_add_status_fields(root);

    esp_err_t ret = send_json(req, root, NULL);
    cJSON_Delete(root);
    return ret;
}

static esp_err_t api_config_get_handler(httpd_req_t *req)
{
    vocat_config_t cfg;
    vocat_config_get(&cfg);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "device_name", cfg.device_name);
    cJSON_AddStringToObject(root, "wifi_ssid", cfg.wifi_ssid);
    cJSON_AddBoolToObject(root, "has_wifi_pass", cfg.wifi_pass[0] != '\0');
    cJSON_AddBoolToObject(root, "has_openai_key", cfg.openai_api_key[0] != '\0');
    if (strlen(cfg.openai_api_key) >= 8) {
        char masked[24];
        size_t l = strlen(cfg.openai_api_key);
        snprintf(masked, sizeof(masked), "%.3s...%s", cfg.openai_api_key, cfg.openai_api_key + l - 4);
        cJSON_AddStringToObject(root, "openai_key_masked", masked);
    } else {
        cJSON_AddStringToObject(root, "openai_key_masked", "");
    }
    cJSON_AddStringToObject(root, "realtime_url", cfg.realtime_url);
    cJSON_AddStringToObject(root, "openai_model", cfg.openai_model);
    cJSON_AddStringToObject(root, "openai_voice", cfg.openai_voice);
    cJSON_AddStringToObject(root, "system_prompt", cfg.system_prompt);
    cJSON_AddBoolToObject(root, "wakeword_enabled", cfg.wakeword_enabled);
    cJSON_AddBoolToObject(root, "has_mcp_token", cfg.mcp_token[0] != '\0');
    cJSON_AddStringToObject(root, "timezone_name", cfg.timezone_name);
    cJSON_AddStringToObject(root, "timezone_posix", cfg.timezone_posix);
    cJSON_AddStringToObject(root, "alarm_audio_uri", cfg.alarm_audio_uri);
    cJSON_AddNumberToObject(root, "volume", cfg.volume);
    cJSON_AddNumberToObject(root, "brightness", cfg.brightness);
    cJSON_AddNumberToObject(root, "idle_sleep_mode", cfg.idle_sleep_mode);

    esp_err_t ret = send_json(req, root, NULL);
    cJSON_Delete(root);
    return ret;
}

static esp_err_t api_config_post_handler(httpd_req_t *req)
{
    size_t len = 0;
    char *body = recv_body_psram(req, 8192, &len);
    if (!body) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Empty or too large body");
    }

    cJSON *root = cJSON_ParseWithLength(body, len);
    free(body);
    if (!root) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
    }

    vocat_config_t cfg;
    vocat_config_get(&cfg);

    const char *s;
    if ((s = cJSON_GetStringValue(cJSON_GetObjectItem(root, "device_name"))) && s[0])
        snprintf(cfg.device_name, sizeof(cfg.device_name), "%s", s);
    if ((s = cJSON_GetStringValue(cJSON_GetObjectItem(root, "wifi_ssid")))) {
        if (strlen(s) > 32) {
            cJSON_Delete(root);
            return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "SSID too long (max 32)");
        }
        snprintf(cfg.wifi_ssid, sizeof(cfg.wifi_ssid), "%s", s);
    }
    if ((s = cJSON_GetStringValue(cJSON_GetObjectItem(root, "wifi_pass"))) && s[0]) {
        size_t pl = strlen(s);
        if (pl < 8 || pl > 63) {
            cJSON_Delete(root);
            return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "WPA2 password must be 8-63 chars");
        }
        snprintf(cfg.wifi_pass, sizeof(cfg.wifi_pass), "%s", s);
    }
    if ((s = cJSON_GetStringValue(cJSON_GetObjectItem(root, "realtime_url"))) && s[0])
        snprintf(cfg.realtime_url, sizeof(cfg.realtime_url), "%s", s);
    if ((s = cJSON_GetStringValue(cJSON_GetObjectItem(root, "openai_api_key"))) && s[0])
        snprintf(cfg.openai_api_key, sizeof(cfg.openai_api_key), "%s", s);
    if ((s = cJSON_GetStringValue(cJSON_GetObjectItem(root, "openai_model"))) && s[0])
        snprintf(cfg.openai_model, sizeof(cfg.openai_model), "%s", s);
    if ((s = cJSON_GetStringValue(cJSON_GetObjectItem(root, "openai_voice"))) && s[0])
        snprintf(cfg.openai_voice, sizeof(cfg.openai_voice), "%s", s);
    if ((s = cJSON_GetStringValue(cJSON_GetObjectItem(root, "system_prompt"))))
        snprintf(cfg.system_prompt, sizeof(cfg.system_prompt), "%s", s);
    if ((s = cJSON_GetStringValue(cJSON_GetObjectItem(root, "mcp_token"))))
        snprintf(cfg.mcp_token, sizeof(cfg.mcp_token), "%s", s);
    if ((s = cJSON_GetStringValue(cJSON_GetObjectItem(root, "timezone_name"))) && s[0])
        snprintf(cfg.timezone_name, sizeof(cfg.timezone_name), "%s", s);
    if ((s = cJSON_GetStringValue(cJSON_GetObjectItem(root, "timezone_posix"))) && s[0]) {
        snprintf(cfg.timezone_posix, sizeof(cfg.timezone_posix), "%s", s);
        vocat_time_apply_timezone(cfg.timezone_posix);
    }
    if ((s = cJSON_GetStringValue(cJSON_GetObjectItem(root, "alarm_audio_uri"))))
        snprintf(cfg.alarm_audio_uri, sizeof(cfg.alarm_audio_uri), "%s", s);

    cJSON *ep = cJSON_GetObjectItem(root, "unix_epoch");
    if (cJSON_IsNumber(ep) && !vocat_time_is_synced()) {
        vocat_time_set_epoch((int64_t)ep->valuedouble);
    }

    cJSON *ww = cJSON_GetObjectItem(root, "wakeword_enabled");
    if (cJSON_IsBool(ww)) cfg.wakeword_enabled = cJSON_IsTrue(ww);

    cJSON *vol = cJSON_GetObjectItem(root, "volume");
    if (cJSON_IsNumber(vol)) {
        int v = vol->valueint;
        if (v < 0) v = 0;
        if (v > 100) v = 100;
        cfg.volume = (uint8_t)v;
        vocat_media_set_volume(cfg.volume);
    }

    cJSON *bri = cJSON_GetObjectItem(root, "brightness");
    if (cJSON_IsNumber(bri)) {
        int b = bri->valueint;
        if (b < 5) b = 5;
        if (b > 100) b = 100;
        cfg.brightness = (uint8_t)b;
        vocat_display_set_brightness(cfg.brightness);
    }

    cJSON *ism = cJSON_GetObjectItem(root, "idle_sleep_mode");
    if (cJSON_IsNumber(ism)) {
        int m = ism->valueint;
        if (m < 0 || m > 2) m = 0;
        cfg.idle_sleep_mode = (uint8_t)m;
    }

    cJSON_Delete(root);
    esp_err_t err = vocat_config_save(&cfg);

    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", err == ESP_OK);
    esp_err_t ret = send_json(req, resp, NULL);
    cJSON_Delete(resp);
    return ret;
}

static esp_err_t api_wifi_scan_handler(httpd_req_t *req)
{
    char *json = malloc(2048);
    if (!json) return ESP_ERR_NO_MEM;
    vocat_net_scan_json(json, 2048);
    set_cors_headers(req);
    httpd_resp_set_type(req, "application/json");
    esp_err_t ret = httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
    free(json);
    return ret;
}

static esp_err_t api_wifi_test_handler(httpd_req_t *req)
{
    size_t len = 0;
    char *body = recv_body_psram(req, 2048, &len);
    if (!body) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Empty body");
    }
    cJSON *root = cJSON_ParseWithLength(body, len);
    free(body);
    if (!root) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
    }

    vocat_config_t cfg;
    vocat_config_get(&cfg);

    const char *ssid = cJSON_GetStringValue(cJSON_GetObjectItem(root, "wifi_ssid"));
    const char *pass = cJSON_GetStringValue(cJSON_GetObjectItem(root, "wifi_pass"));
    cJSON *j_save = cJSON_GetObjectItem(root, "save");
    cJSON *j_open = cJSON_GetObjectItem(root, "open");
    bool do_save = !cJSON_IsBool(j_save) || cJSON_IsTrue(j_save);
    bool is_open = cJSON_IsBool(j_open) && cJSON_IsTrue(j_open);

    char test_ssid[40] = {0};
    char test_pass[72] = {0};
    if (ssid) strlcpy(test_ssid, ssid, sizeof(test_ssid));
    if (!is_open) {
        if (pass && pass[0]) {
            strlcpy(test_pass, pass, sizeof(test_pass));
        } else if (test_ssid[0] && strcmp(test_ssid, cfg.wifi_ssid) == 0) {
            strlcpy(test_pass, cfg.wifi_pass, sizeof(test_pass));
        }
    }
    cJSON_Delete(root);

    vocat_wifi_test_result_t res;
    vocat_net_test_wifi(test_ssid, test_pass, 12000, &res);

    bool saved = false;
    bool switching_to_sta = false;
    if (res.ok && do_save) {
        strlcpy(cfg.wifi_ssid, test_ssid, sizeof(cfg.wifi_ssid));
        strlcpy(cfg.wifi_pass, test_pass, sizeof(cfg.wifi_pass));
        saved = (vocat_config_save(&cfg) == ESP_OK);
        if (saved && !res.simulated && vocat_net_is_ap_active()) {
            switching_to_sta = true;
        }
    }

    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", res.ok);
    cJSON_AddBoolToObject(resp, "saved", saved);
    cJSON_AddBoolToObject(resp, "simulated", res.simulated);
    cJSON_AddBoolToObject(resp, "switching_to_sta", switching_to_sta);
    cJSON_AddStringToObject(resp, "ip", res.ip);
    cJSON_AddNumberToObject(resp, "rssi", res.rssi);
    cJSON_AddNumberToObject(resp, "reason_code", res.reason_code);
    cJSON_AddStringToObject(resp, "message", res.message);

    esp_err_t ret = send_json(req, resp, res.ok ? NULL : "400 Bad Request");
    cJSON_Delete(resp);

    if (switching_to_sta) {
        /* Give HTTP response 1.5 s to finish delivering over 192.168.4.1 before shutting down SoftAP */
        vocat_net_finish_ap_handoff_async(1500);
    }
    return ret;
}

static esp_err_t api_image_post_handler(httpd_req_t *req)
{
    char query[256] = {0};
    char caption[96] = {0};
    int duration = 0;
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        if (httpd_query_key_value(query, "caption", caption, sizeof(caption)) == ESP_OK) {
            url_decode(caption);
        }
        char dur_s[16] = {0};
        if (httpd_query_key_value(query, "duration", dur_s, sizeof(dur_s)) == ESP_OK) {
            duration = atoi(dur_s);
        }
    }

    size_t len = 0;
    char *img_data = recv_body_psram(req, MAX_UPLOAD_BYTES, &len);
    if (!img_data || len == 0) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Image body missing or >512KB");
    }

    esp_err_t err = vocat_display_show_image_mem((const uint8_t *)img_data, len,
                                                 caption[0] ? caption : NULL, duration);
    free(img_data);

    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", err == ESP_OK);
    if (err != ESP_OK) cJSON_AddStringToObject(resp, "error", esp_err_to_name(err));
    esp_err_t ret = send_json(req, resp, err == ESP_OK ? NULL : "400 Bad Request");
    cJSON_Delete(resp);
    return ret;
}

static void reboot_timer_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
}

static esp_err_t api_reboot_handler(httpd_req_t *req)
{
    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", true);
    esp_err_t ret = send_json(req, resp, NULL);
    cJSON_Delete(resp);
    xTaskCreate(reboot_timer_task, "reboot", 2048, NULL, 5, NULL);
    return ret;
}

static esp_err_t api_battery_debug_handler(httpd_req_t *req)
{
    size_t len = 0;
    char *body = recv_body_psram(req, 1024, &len);
    if (!body) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Empty body");
    cJSON *j = cJSON_ParseWithLength(body, len);
    free(body);
    if (!j) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");

    vocat_battery_status_t st = {
        .available = true,
        .battery_present = true,
        .time_to_empty_min = -1,
        .time_to_full_min = -1,
    };
    cJSON *v;
    if ((v = cJSON_GetObjectItem(j, "available")) && cJSON_IsBool(v)) st.available = cJSON_IsTrue(v);
    if ((v = cJSON_GetObjectItem(j, "charging")) && cJSON_IsBool(v)) st.charging = cJSON_IsTrue(v);
    if ((v = cJSON_GetObjectItem(j, "full")) && cJSON_IsBool(v)) st.full = cJSON_IsTrue(v);
    if ((v = cJSON_GetObjectItem(j, "percent")) && cJSON_IsNumber(v)) st.percent = (uint8_t)v->valueint;
    if ((v = cJSON_GetObjectItem(j, "voltage_mv")) && cJSON_IsNumber(v)) st.voltage_mv = (uint16_t)v->valueint;
    if ((v = cJSON_GetObjectItem(j, "current_ma")) && cJSON_IsNumber(v)) st.current_ma = (int16_t)v->valueint;
    if ((v = cJSON_GetObjectItem(j, "remaining_mah")) && cJSON_IsNumber(v)) st.remaining_mah = (uint16_t)v->valueint;
    if ((v = cJSON_GetObjectItem(j, "full_mah")) && cJSON_IsNumber(v)) st.full_mah = (uint16_t)v->valueint;
    if ((v = cJSON_GetObjectItem(j, "time_to_empty_min")) && cJSON_IsNumber(v)) st.time_to_empty_min = (int32_t)v->valueint;
    if ((v = cJSON_GetObjectItem(j, "time_to_full_min")) && cJSON_IsNumber(v)) st.time_to_full_min = (int32_t)v->valueint;
    cJSON_Delete(j);

    vocat_battery_debug_set(&st);
    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", true);
    esp_err_t ret = send_json(req, resp, NULL);
    cJSON_Delete(resp);
    return ret;
}

static esp_err_t api_logs_get_handler(httpd_req_t *req)
{
    cJSON *root = vocat_diag_build_json();
    esp_err_t ret = send_json(req, root, NULL);
    cJSON_Delete(root);
    return ret;
}

static esp_err_t api_logs_clear_error_handler(httpd_req_t *req)
{
    vocat_diag_clear_error(NULL);
    vocat_display_clear_error();
    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", true);
    esp_err_t ret = send_json(req, resp, NULL);
    cJSON_Delete(resp);
    return ret;
}

static esp_err_t api_logs_clear_handler(httpd_req_t *req)
{
    vocat_diag_clear_all();
    vocat_display_clear_error();
    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", true);
    esp_err_t ret = send_json(req, resp, NULL);
    cJSON_Delete(resp);
    return ret;
}

static esp_err_t api_timers_get_handler(httpd_req_t *req)
{
    cJSON *root = vocat_time_build_now_json(true);
    esp_err_t ret = send_json(req, root, NULL);
    cJSON_Delete(root);
    return ret;
}

static esp_err_t api_timers_post_handler(httpd_req_t *req)
{
    size_t len = 0;
    char *body = recv_body_psram(req, 4096, &len);
    if (!body) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Empty body");
    cJSON *args = cJSON_ParseWithLength(body, len);
    free(body);
    if (!args) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");

    cJSON *res = vocat_time_handle_schedule_json(args);
    cJSON_Delete(args);
    esp_err_t ret = send_json(req, res, NULL);
    cJSON_Delete(res);
    return ret;
}

static esp_err_t api_timers_manage_handler(httpd_req_t *req)
{
    size_t len = 0;
    char *body = recv_body_psram(req, 2048, &len);
    if (!body) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Empty body");
    cJSON *args = cJSON_ParseWithLength(body, len);
    free(body);
    if (!args) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");

    cJSON *res = vocat_time_handle_manage_json(args);
    cJSON_Delete(args);
    esp_err_t ret = send_json(req, res, NULL);
    cJSON_Delete(res);
    return ret;
}

/* =========================================================================
 * MCP Streamable HTTP JSON-RPC 2.0 Server (POST /mcp)
 * Combines Image Presentation MCP + Media Player MCP
 * ========================================================================= */

static void add_tool_schema(cJSON *tools, const char *name, const char *desc,
                            const char *props_json, const char *req_json)
{
    cJSON *t = cJSON_CreateObject();
    cJSON_AddStringToObject(t, "name", name);
    cJSON_AddStringToObject(t, "description", desc);
    cJSON *schema = cJSON_AddObjectToObject(t, "inputSchema");
    cJSON_AddStringToObject(schema, "type", "object");
    cJSON *props = props_json ? cJSON_Parse(props_json) : cJSON_CreateObject();
    cJSON_AddItemToObject(schema, "properties", props ? props : cJSON_CreateObject());
    if (req_json) {
        cJSON *req = cJSON_Parse(req_json);
        if (req) cJSON_AddItemToObject(schema, "required", req);
    }
    cJSON_AddItemToArray(tools, t);
}

static cJSON *build_mcp_tools_list(void)
{
    cJSON *res = cJSON_CreateObject();
    cJSON *tools = cJSON_AddArrayToObject(res, "tools");

    /* Image Presentation MCP tools */
    add_tool_schema(tools, "display_show_image",
        "Present a JPEG, PNG, or BMP image on ESP-VoCat's 360x360 circular display from a URL, Base64 data, or local /spiffs file.",
        "{\"url\":{\"type\":\"string\",\"description\":\"HTTP/HTTPS image URL\"},"
        "\"base64\":{\"type\":\"string\",\"description\":\"Base64-encoded JPEG/PNG/BMP image bytes\"},"
        "\"file\":{\"type\":\"string\",\"description\":\"Local file path (e.g. /spiffs/pic.jpg)\"},"
        "\"caption\":{\"type\":\"string\",\"description\":\"Optional short text banner\"},"
        "\"duration_sec\":{\"type\":\"integer\",\"description\":\"Auto-dismiss timeout in seconds (0 = stay until cleared)\"}}",
        NULL);

    add_tool_schema(tools, "display_show_status",
        "Set VoCat's animated face mood and status banner text.",
        "{\"mood\":{\"type\":\"string\",\"enum\":[\"idle\",\"listening\",\"thinking\",\"speaking\",\"media\",\"error\"]},"
        "\"text\":{\"type\":\"string\",\"description\":\"Short status text\"}}",
        "[\"mood\"]");

    add_tool_schema(tools, "display_clear",
        "Clear any presented image and return to VoCat's animated face.",
        "{}", NULL);

    add_tool_schema(tools, "display_set_brightness",
        "Set display backlight brightness (5-100%).",
        "{\"percent\":{\"type\":\"integer\",\"minimum\":5,\"maximum\":100}}",
        "[\"percent\"]");

    add_tool_schema(tools, "display_list_images",
        "List image files stored locally on /spiffs.",
        "{}", NULL);

    /* Media Player MCP tools */
    add_tool_schema(tools, "media_play_url",
        "Stream and play an HTTP/HTTPS WAV or MP3 audio URL through VoCat's speaker.",
        "{\"url\":{\"type\":\"string\",\"description\":\"HTTP/HTTPS URL to MP3 or WAV audio\"}}",
        "[\"url\"]");

    add_tool_schema(tools, "media_play_file",
        "Play a local WAV or MP3 audio file from /spiffs.",
        "{\"path\":{\"type\":\"string\",\"description\":\"Path such as /spiffs/sound.wav\"}}",
        "[\"path\"]");

    add_tool_schema(tools, "media_pause",
        "Pause current media playback.",
        "{}", NULL);

    add_tool_schema(tools, "media_stop",
        "Stop current media playback.",
        "{}", NULL);

    add_tool_schema(tools, "media_set_volume",
        "Set speaker volume (0-100%) and optional mute flag.",
        "{\"percent\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":100},"
        "\"muted\":{\"type\":\"boolean\"}}",
        NULL);

    add_tool_schema(tools, "media_get_status",
        "Get current media player / UPnP AVTransport playback state, URI, volume, and position.",
        "{}", NULL);

    /* Time, Timer & Scheduled Wakeup MCP tools */
    add_tool_schema(tools, "time_now",
        "Get current local date, time, weekday, timezone, and optionally all active timers/alarms/wakeups.",
        "{\"include_timers\":{\"type\":\"boolean\",\"description\":\"Include active timers (default true)\"}}",
        NULL);

    add_tool_schema(tools, "timer_schedule",
        "Schedule a countdown timer (duration_seconds) or clock alarm/wakeup (at='HH:MM' or ISO-8601). Max 3 active timers.",
        "{\"duration_seconds\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":604800},"
        "\"at\":{\"type\":\"string\",\"description\":\"HH:MM or YYYY-MM-DDTHH:MM:SS\"},"
        "\"label\":{\"type\":\"string\",\"description\":\"Short label shown on display\"},"
        "\"action\":{\"type\":\"string\",\"enum\":[\"alarm\",\"wakeup\",\"alarm_and_wakeup\"]},"
        "\"wakeup_prompt\":{\"type\":\"string\",\"description\":\"Prompt VoCat executes/speaks on wakeup\"},"
        "\"repeat\":{\"type\":\"string\",\"enum\":[\"none\",\"daily\",\"weekdays\"]}}",
        NULL);

    add_tool_schema(tools, "timer_manage",
        "List, cancel, cancel_all, or stop_alarm for VoCat timers and scheduled wakeups.",
        "{\"op\":{\"type\":\"string\",\"enum\":[\"list\",\"cancel\",\"cancel_all\",\"stop_alarm\"]},"
        "\"id\":{\"type\":\"string\"},\"label\":{\"type\":\"string\"}}",
        "[\"op\"]");

    return res;
}

static cJSON *mcp_tool_text_result(const char *text, bool is_error)
{
    cJSON *res = cJSON_CreateObject();
    cJSON *content = cJSON_AddArrayToObject(res, "content");
    cJSON *item = cJSON_CreateObject();
    cJSON_AddStringToObject(item, "type", "text");
    cJSON_AddStringToObject(item, "text", text ? text : "");
    cJSON_AddItemToArray(content, item);
    if (is_error) cJSON_AddBoolToObject(res, "isError", true);
    return res;
}

static cJSON *dispatch_mcp_tool(const char *name, cJSON *args)
{
    char msg[512] = {0};

    if (strcmp(name, "display_show_image") == 0) {
        const char *url = args ? cJSON_GetStringValue(cJSON_GetObjectItem(args, "url")) : NULL;
        const char *b64 = args ? cJSON_GetStringValue(cJSON_GetObjectItem(args, "base64")) : NULL;
        const char *file = args ? cJSON_GetStringValue(cJSON_GetObjectItem(args, "file")) : NULL;
        const char *cap = args ? cJSON_GetStringValue(cJSON_GetObjectItem(args, "caption")) : NULL;
        cJSON *dur_j = args ? cJSON_GetObjectItem(args, "duration_sec") : NULL;
        int dur = cJSON_IsNumber(dur_j) ? dur_j->valueint : 0;

        esp_err_t err = ESP_ERR_INVALID_ARG;
        if (b64 && b64[0]) {
            /* Strip optional data:image/...;base64, prefix */
            const char *comma = strchr(b64, ',');
            if (comma && strncmp(b64, "data:", 5) == 0) b64 = comma + 1;

            size_t b64_len = strlen(b64);
            size_t max_dec = (b64_len * 3) / 4 + 16;
            uint8_t *raw = heap_caps_malloc(max_dec, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (!raw) raw = malloc(max_dec);
            if (!raw) return mcp_tool_text_result("Out of memory decoding base64 image", true);

            size_t out_len = 0;
            int rc = mbedtls_base64_decode(raw, max_dec, &out_len, (const unsigned char *)b64, b64_len);
            if (rc == 0 && out_len > 0) {
                err = vocat_display_show_image_mem(raw, out_len, cap, dur);
            } else {
                err = ESP_ERR_INVALID_ARG;
            }
            free(raw);
        } else if (url && url[0]) {
            err = vocat_display_show_image_url(url, cap, dur);
        } else if (file && file[0]) {
            err = vocat_display_show_image_file(file, cap, dur);
        } else {
            return mcp_tool_text_result("Provide one of: url, base64, or file", true);
        }

        if (err == ESP_OK) {
            snprintf(msg, sizeof(msg), "Image displayed on 360x360 VoCat screen%s%s",
                     cap ? " with caption: " : "", cap ? cap : "");
            return mcp_tool_text_result(msg, false);
        }
        snprintf(msg, sizeof(msg), "Failed to display image: %s", esp_err_to_name(err));
        return mcp_tool_text_result(msg, true);
    }

    if (strcmp(name, "display_show_status") == 0) {
        const char *mood_s = args ? cJSON_GetStringValue(cJSON_GetObjectItem(args, "mood")) : "idle";
        const char *text = args ? cJSON_GetStringValue(cJSON_GetObjectItem(args, "text")) : NULL;
        vocat_ui_mood_t m = VOCAT_UI_IDLE;
        if (mood_s) {
            if (strcmp(mood_s, "listening") == 0) m = VOCAT_UI_LISTENING;
            else if (strcmp(mood_s, "thinking") == 0) m = VOCAT_UI_THINKING;
            else if (strcmp(mood_s, "speaking") == 0) m = VOCAT_UI_SPEAKING;
            else if (strcmp(mood_s, "media") == 0) m = VOCAT_UI_PLAYING_MEDIA;
            else if (strcmp(mood_s, "ap_setup") == 0) m = VOCAT_UI_AP_SETUP;
            else if (strcmp(mood_s, "error") == 0) m = VOCAT_UI_ERROR;
        }
        vocat_display_clear_image();
        vocat_display_set_mood(m, text);
        cJSON *isec = args ? cJSON_GetObjectItem(args, "idle_sec") : NULL;
        if (cJSON_IsNumber(isec) && isec->valueint >= 0) {
            vocat_display_debug_set_idle_sec((uint32_t)isec->valueint);
        }
        snprintf(msg, sizeof(msg), "Display mood set to %s", mood_s ? mood_s : "idle");
        return mcp_tool_text_result(msg, false);
    }

    if (strcmp(name, "display_clear") == 0) {
        vocat_display_clear_image();
        return mcp_tool_text_result("Display cleared back to VoCat face", false);
    }

    if (strcmp(name, "display_set_brightness") == 0) {
        cJSON *p = args ? cJSON_GetObjectItem(args, "percent") : NULL;
        if (!cJSON_IsNumber(p)) return mcp_tool_text_result("Missing 'percent'", true);
        int b = p->valueint;
        if (b < 5) b = 5;
        if (b > 100) b = 100;
        vocat_display_set_brightness((uint8_t)b);
        snprintf(msg, sizeof(msg), "Display brightness set to %d%%", b);
        return mcp_tool_text_result(msg, false);
    }

    if (strcmp(name, "display_list_images") == 0) {
        DIR *dir = opendir("/spiffs");
        if (!dir) return mcp_tool_text_result("[]", false);
        size_t pos = 0;
        pos += (size_t)snprintf(msg + pos, sizeof(msg) - pos, "Files in /spiffs: ");
        struct dirent *ent;
        int cnt = 0;
        while ((ent = readdir(dir)) != NULL && pos + 64 < sizeof(msg)) {
            if (cnt++ > 0) pos += (size_t)snprintf(msg + pos, sizeof(msg) - pos, ", ");
            pos += (size_t)snprintf(msg + pos, sizeof(msg) - pos, "/spiffs/%s", ent->d_name);
        }
        closedir(dir);
        if (cnt == 0) snprintf(msg, sizeof(msg), "No files stored in /spiffs");
        return mcp_tool_text_result(msg, false);
    }

    if (strcmp(name, "media_play_url") == 0) {
        cJSON *pl = args ? cJSON_GetObjectItem(args, "playlist") : NULL;
        if (cJSON_IsArray(pl) && cJSON_GetArraySize(pl) > 0) {
            int n = cJSON_GetArraySize(pl);
            if (n > VOCAT_MEDIA_MAX_PLAYLIST) n = VOCAT_MEDIA_MAX_PLAYLIST;
            vocat_media_track_t *tracks = heap_caps_calloc((size_t)n, sizeof(vocat_media_track_t),
                                                           MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (!tracks) return mcp_tool_text_result("OOM", true);
            size_t valid = 0;
            for (int i = 0; i < n; ++i) {
                cJSON *it = cJSON_GetArrayItem(pl, i);
                const char *u = cJSON_IsString(it) ? it->valuestring : cJSON_GetStringValue(cJSON_GetObjectItem(it, "url"));
                const char *t = cJSON_IsObject(it) ? cJSON_GetStringValue(cJSON_GetObjectItem(it, "title")) : NULL;
                if (u && u[0]) {
                    strlcpy(tracks[valid].uri, u, sizeof(tracks[valid].uri));
                    if (t && t[0]) strlcpy(tracks[valid].title, t, sizeof(tracks[valid].title));
                    valid++;
                }
            }
            cJSON *si = args ? cJSON_GetObjectItem(args, "start_index") : NULL;
            size_t start_idx = (cJSON_IsNumber(si) && si->valueint >= 0) ? (size_t)si->valueint : 0;
            esp_err_t err = valid > 0 ? vocat_media_play_playlist(tracks, valid, start_idx) : ESP_ERR_INVALID_ARG;
            free(tracks);
            snprintf(msg, sizeof(msg), "Playing playlist (%u tracks, %s)", (unsigned)valid, esp_err_to_name(err));
            return mcp_tool_text_result(msg, err != ESP_OK);
        }
        const char *url = args ? cJSON_GetStringValue(cJSON_GetObjectItem(args, "url")) : NULL;
        const char *title = args ? cJSON_GetStringValue(cJSON_GetObjectItem(args, "title")) : NULL;
        if (!url || !url[0]) return mcp_tool_text_result("Missing 'url'", true);
        esp_err_t err = vocat_media_play_uri_titled(url, title);
        snprintf(msg, sizeof(msg), "Playing URL: %s (%s)", url, esp_err_to_name(err));
        return mcp_tool_text_result(msg, err != ESP_OK);
    }

    if (strcmp(name, "media_next") == 0) {
        esp_err_t err = vocat_media_next();
        return mcp_tool_text_result(err == ESP_OK ? "Next track" : "No playlist", err != ESP_OK);
    }

    if (strcmp(name, "media_prev") == 0) {
        esp_err_t err = vocat_media_prev();
        return mcp_tool_text_result(err == ESP_OK ? "Previous track" : "No playlist", err != ESP_OK);
    }

    if (strcmp(name, "media_play_file") == 0) {
        const char *path = args ? cJSON_GetStringValue(cJSON_GetObjectItem(args, "path")) : NULL;
        if (!path || !path[0]) return mcp_tool_text_result("Missing 'path'", true);
        esp_err_t err = vocat_media_play_uri(path);
        snprintf(msg, sizeof(msg), "Playing file: %s (%s)", path, esp_err_to_name(err));
        return mcp_tool_text_result(msg, err != ESP_OK);
    }

    if (strcmp(name, "media_pause") == 0) {
        vocat_media_pause();
        return mcp_tool_text_result("Media paused", false);
    }

    if (strcmp(name, "media_stop") == 0) {
        vocat_media_stop();
        return mcp_tool_text_result("Media stopped", false);
    }

    if (strcmp(name, "media_set_volume") == 0) {
        cJSON *p = args ? cJSON_GetObjectItem(args, "percent") : NULL;
        cJSON *m = args ? cJSON_GetObjectItem(args, "muted") : NULL;
        if (cJSON_IsNumber(p)) {
            int v = p->valueint;
            if (v < 0) v = 0;
            if (v > 100) v = 100;
            vocat_media_set_volume((uint8_t)v);
        }
        if (cJSON_IsBool(m)) {
            vocat_media_set_mute(cJSON_IsTrue(m));
        }
        snprintf(msg, sizeof(msg), "Volume=%u%%, Muted=%s",
                 (unsigned)vocat_media_get_volume(), vocat_media_get_mute() ? "true" : "false");
        return mcp_tool_text_result(msg, false);
    }

    if (strcmp(name, "media_get_status") == 0) {
        vocat_media_status_t st;
        vocat_media_get_status(&st);
        const char *s = (st.state == VOCAT_MEDIA_PLAYING) ? "PLAYING" :
                        (st.state == VOCAT_MEDIA_PAUSED)  ? "PAUSED" : "STOPPED";
        snprintf(msg, sizeof(msg),
                 "{\"state\":\"%s\",\"uri\":\"%s\",\"volume\":%u,\"muted\":%s,\"position_sec\":%lu}",
                 s, st.uri, (unsigned)st.volume, st.muted ? "true" : "false",
                 (unsigned long)st.position_sec);
        return mcp_tool_text_result(msg, false);
    }

    if (strcmp(name, "time_now") == 0) {
        bool inc = true;
        if (args) {
            cJSON *j_inc = cJSON_GetObjectItem(args, "include_timers");
            if (cJSON_IsBool(j_inc)) inc = cJSON_IsTrue(j_inc);
        }
        cJSON *tr = vocat_time_build_now_json(inc);
        char *ts = cJSON_PrintUnformatted(tr);
        cJSON_Delete(tr);
        cJSON *out = mcp_tool_text_result(ts ? ts : "{}", false);
        free(ts);
        return out;
    }

    if (strcmp(name, "timer_schedule") == 0) {
        cJSON *tr = vocat_time_handle_schedule_json(args);
        bool ok = cJSON_IsTrue(cJSON_GetObjectItem(tr, "ok"));
        char *ts = cJSON_PrintUnformatted(tr);
        cJSON_Delete(tr);
        cJSON *out = mcp_tool_text_result(ts ? ts : "{}", !ok);
        free(ts);
        return out;
    }

    if (strcmp(name, "timer_manage") == 0) {
        cJSON *tr = vocat_time_handle_manage_json(args);
        bool ok = cJSON_IsTrue(cJSON_GetObjectItem(tr, "ok"));
        char *ts = cJSON_PrintUnformatted(tr);
        cJSON_Delete(tr);
        cJSON *out = mcp_tool_text_result(ts ? ts : "{}", !ok);
        free(ts);
        return out;
    }

    snprintf(msg, sizeof(msg), "Unknown tool: %s", name);
    return mcp_tool_text_result(msg, true);
}

static esp_err_t mcp_options_handler(httpd_req_t *req)
{
    set_cors_headers(req);
    httpd_resp_set_status(req, "204 No Content");
    return httpd_resp_send(req, NULL, 0);
}

static esp_err_t mcp_post_handler(httpd_req_t *req)
{
    /* Optional Bearer Token Authentication */
    vocat_config_t cfg;
    vocat_config_get(&cfg);
    if (cfg.mcp_token[0] != '\0') {
        char auth[192] = {0};
        char expected[192] = {0};
        snprintf(expected, sizeof(expected), "Bearer %s", cfg.mcp_token);
        if (httpd_req_get_hdr_value_str(req, "Authorization", auth, sizeof(auth)) != ESP_OK ||
            strcmp(auth, expected) != 0) {
            set_cors_headers(req);
            return httpd_resp_send_err(req, HTTPD_401_UNAUTHORIZED, "Invalid MCP Bearer Token");
        }
    }

    size_t len = 0;
    char *body = recv_body_psram(req, MAX_UPLOAD_BYTES, &len);
    if (!body) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Empty or oversized MCP request");
    }

    cJSON *rpc = cJSON_ParseWithLength(body, len);
    free(body);
    if (!rpc) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON-RPC");
    }

    const char *method = cJSON_GetStringValue(cJSON_GetObjectItem(rpc, "method"));
    cJSON *id = cJSON_GetObjectItem(rpc, "id");
    cJSON *params = cJSON_GetObjectItem(rpc, "params");

    if (!method) {
        cJSON_Delete(rpc);
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing method");
    }

    ESP_LOGI(TAG, "MCP method: %s", method);

    /* JSON-RPC notifications have no id */
    if (!id || strcmp(method, "notifications/initialized") == 0) {
        cJSON_Delete(rpc);
        set_cors_headers(req);
        httpd_resp_set_status(req, "202 Accepted");
        return httpd_resp_send(req, NULL, 0);
    }

    cJSON *resp = cJSON_CreateObject();
    cJSON_AddStringToObject(resp, "jsonrpc", "2.0");
    cJSON_AddItemToObject(resp, "id", cJSON_Duplicate(id, true));

    if (strcmp(method, "initialize") == 0) {
        cJSON *res = cJSON_AddObjectToObject(resp, "result");
        cJSON_AddStringToObject(res, "protocolVersion", "2025-03-26");
        cJSON *caps = cJSON_AddObjectToObject(res, "capabilities");
        cJSON_AddObjectToObject(caps, "tools");
        cJSON *info = cJSON_AddObjectToObject(res, "serverInfo");
        cJSON_AddStringToObject(info, "name", "esp-vocat-mcp");
        cJSON_AddStringToObject(info, "version", "1.0.0");
    } else if (strcmp(method, "ping") == 0) {
        cJSON_AddObjectToObject(resp, "result");
    } else if (strcmp(method, "tools/list") == 0) {
        cJSON_AddItemToObject(resp, "result", build_mcp_tools_list());
    } else if (strcmp(method, "tools/call") == 0) {
        const char *tname = params ? cJSON_GetStringValue(cJSON_GetObjectItem(params, "name")) : NULL;
        cJSON *targs = params ? cJSON_GetObjectItem(params, "arguments") : NULL;
        if (!tname) {
            cJSON *err = cJSON_AddObjectToObject(resp, "error");
            cJSON_AddNumberToObject(err, "code", -32602);
            cJSON_AddStringToObject(err, "message", "Missing params.name");
        } else {
            cJSON_AddItemToObject(resp, "result", dispatch_mcp_tool(tname, targs));
        }
    } else {
        cJSON *err = cJSON_AddObjectToObject(resp, "error");
        cJSON_AddNumberToObject(err, "code", -32601);
        cJSON_AddStringToObject(err, "message", "Method not found");
    }

    cJSON_Delete(rpc);
    esp_err_t ret = send_json(req, resp, NULL);
    cJSON_Delete(resp);
    return ret;
}

/* Captive Portal 404 redirect when in AP setup mode */
static esp_err_t captive_404_handler(httpd_req_t *req, httpd_err_code_t err)
{
    (void)err;
    if (vocat_net_get_state() == VOCAT_NET_AP_SETUP) {
        httpd_resp_set_status(req, "302 Found");
        httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
        return httpd_resp_send(req, "Redirecting to VoCat Setup...", HTTPD_RESP_USE_STRLEN);
    }
    return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Not Found");
}

esp_err_t vocat_web_start(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = 80;
    config.max_uri_handlers = 24;
    config.stack_size = 10240;
    config.recv_wait_timeout = 15;
    config.send_wait_timeout = 15;
    config.lru_purge_enable = true;

    esp_err_t err = httpd_start(&s_server, &config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed: %s", esp_err_to_name(err));
        return err;
    }

    const httpd_uri_t uris[] = {
        { .uri = "/",              .method = HTTP_GET,     .handler = index_handler },
        { .uri = "/api/status",    .method = HTTP_GET,     .handler = api_status_handler },
        { .uri = "/api/config",    .method = HTTP_GET,     .handler = api_config_get_handler },
        { .uri = "/api/config",    .method = HTTP_POST,    .handler = api_config_post_handler },
        { .uri = "/api/wifi/scan", .method = HTTP_GET,     .handler = api_wifi_scan_handler },
        { .uri = "/api/wifi/test", .method = HTTP_POST,    .handler = api_wifi_test_handler },
        { .uri = "/api/image",            .method = HTTP_POST,    .handler = api_image_post_handler },
        { .uri = "/api/reboot",           .method = HTTP_POST,    .handler = api_reboot_handler },
        { .uri = "/api/logs",             .method = HTTP_GET,     .handler = api_logs_get_handler },
        { .uri = "/api/logs/clear",       .method = HTTP_POST,    .handler = api_logs_clear_handler },
        { .uri = "/api/logs/clear_error", .method = HTTP_POST,    .handler = api_logs_clear_error_handler },
        { .uri = "/api/timers",           .method = HTTP_GET,     .handler = api_timers_get_handler },
        { .uri = "/api/timers",        .method = HTTP_POST,    .handler = api_timers_post_handler },
        { .uri = "/api/timers/manage", .method = HTTP_POST,    .handler = api_timers_manage_handler },
        { .uri = "/api/battery/debug", .method = HTTP_POST,    .handler = api_battery_debug_handler },
        { .uri = "/mcp",               .method = HTTP_POST,    .handler = mcp_post_handler },
        { .uri = "/mcp",           .method = HTTP_OPTIONS, .handler = mcp_options_handler },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); ++i) {
        httpd_register_uri_handler(s_server, &uris[i]);
    }

    httpd_register_err_handler(s_server, HTTPD_404_NOT_FOUND, captive_404_handler);

    /* Register UPnP AV / DLNA XML + SOAP handlers on the same HTTP server */
    vocat_upnp_register_http(s_server);

    ESP_LOGI(TAG, "HTTP Server started on port 80 (Web Config + MCP /mcp + UPnP /upnp/*)");
    return ESP_OK;
}
