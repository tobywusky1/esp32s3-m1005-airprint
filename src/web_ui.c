#include "web_ui.h"

#include "app_config.h"
#include "ipp_server.h"
#include "m1005_xqx.h"
#include "print_pipeline.h"
#include "status_led.h"
#include "usb_m1005.h"
#include "wifi_mgr.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "web_ui";

#define FW_VERSION_STR "v1.0.0 (M1005-AirPrint)"

/* Embedded single-page responsive Chinese Web Dashboard (zero external CDN dependencies) */
static const char k_index_html[] =
"<!DOCTYPE html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\">"
"<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
"<title>HP LaserJet M1005 无线打印服务器</title>"
"<style>"
":root{--bg:#0b1120;--card:#131c31;--border:#233252;--txt:#e2e8f0;--sub:#94a3b8;--pri:#38bdf8;--ok:#22c55e;--warn:#f59e0b;--err:#ef4444;}"
"*{box-sizing:border-box}body{margin:0;font-family:-apple-system,BlinkMacSystemFont,'Segoe UI','PingFang SC','Microsoft YaHei',sans-serif;background:var(--bg);color:var(--txt);line-height:1.5;padding:16px}"
".wrap{max-width:860px;margin:0 auto}"
".hdr{display:flex;justify-content:space-between;align-items:center;flex-wrap:wrap;gap:10px;margin-bottom:16px}"
".hdr h1{font-size:1.3rem;margin:0;display:flex;align-items:center;gap:8px}"
".badge{padding:4px 10px;border-radius:999px;font-size:.8rem;font-weight:600;background:#1e293b}"
".b-ok{background:rgba(34,197,94,.18);color:#4ade80;border:1px solid rgba(34,197,94,.4)}"
".b-warn{background:rgba(245,158,11,.18);color:#fbbf24;border:1px solid rgba(245,158,11,.4)}"
".b-err{background:rgba(239,68,68,.18);color:#f87171;border:1px solid rgba(239,68,68,.4)}"
".grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(340px,1fr));gap:14px;margin-bottom:14px}"
".card{background:var(--card);border:1px solid var(--border);border-radius:14px;padding:16px;box-shadow:0 6px 20px rgba(0,0,0,.25)}"
".card h2{margin:0 0 12px;font-size:1.02rem;color:var(--pri);border-bottom:1px solid var(--border);padding-bottom:8px}"
".kv{display:flex;justify-content:space-between;padding:5px 0;font-size:.88rem;border-bottom:1px dashed rgba(255,255,255,.06)}"
".kv span:first-child{color:var(--sub)}.kv b{font-weight:600;text-align:right;word-break:break-all}"
".btns{display:flex;flex-wrap:wrap;gap:8px;margin-top:12px}"
"button,.btn{cursor:pointer;border:1px solid var(--border);background:#1e293b;color:var(--txt);padding:8px 14px;border-radius:8px;font-size:.88rem;font-weight:600;transition:.15s}"
"button:hover{filter:brightness(1.15)}button.pri{background:#0284c7;border-color:#0ea5e9;color:#fff}"
"button.danger{background:rgba(239,68,68,.2);border-color:#ef4444;color:#fca5a5}"
"label{display:block;font-size:.83rem;color:var(--sub);margin:10px 0 4px}"
"input,select{width:100%;padding:8px 10px;border-radius:8px;border:1px solid var(--border);background:#0f172a;color:var(--txt);font-size:.9rem}"
"input[type=checkbox]{width:auto;margin-right:6px}"
".prog{height:8px;background:#0f172a;border-radius:99px;overflow:hidden;margin-top:8px}"
".prog-bar{height:100%;background:linear-gradient(90deg,#0ea5e9,#22c55e);width:0%;transition:width .25s}"
".toast{position:fixed;bottom:18px;right:18px;padding:10px 16px;border-radius:10px;background:#0284c7;color:#fff;font-size:.88rem;font-weight:600;display:none;z-index:99;box-shadow:0 8px 24px rgba(0,0,0,.4)}"
".tip{font-size:.8rem;color:var(--sub);margin-top:8px;background:rgba(15,23,42,.6);padding:8px 10px;border-radius:8px}"
"</style></head><body><div class=\"wrap\">"
"<div class=\"hdr\"><h1>🖨️ HP LaserJet M1005 无线打印中心</h1><span id=\"usbBadge\" class=\"badge\">检测中...</span></div>"

"<div class=\"grid\">"
"<div class=\"card\"><h2>实时设备状态</h2>"
"<div class=\"kv\"><span>打印机 USB 连接</span><b id=\"stUsb\">-</b></div>"
"<div class=\"kv\"><span>纸盒 / 硬件状态</span><b id=\"stPaper\">-</b></div>"
"<div class=\"kv\"><span>当前打印任务</span><b id=\"stJob\">空闲</b></div>"
"<div class=\"prog\" id=\"jobProgWrap\" style=\"display:none\"><div class=\"prog-bar\" id=\"jobProg\"></div></div>"
"<div class=\"kv\"><span>累计完成任务 / 页数</span><b id=\"stCount\">0 次 / 0 页</b></div>"
"<div class=\"kv\"><span>片内 RAM / 8MB PSRAM 剩余</span><b id=\"stMem\">-</b></div>"
"<div class=\"btns\">"
"<button class=\"pri\" onclick=\"act('/api/test-page','已发送 600DPI 校准测试页')\">📄 打印测试页</button>"
"<button class=\"danger\" onclick=\"act('/api/cancel','已请求取消任务')\">⏹ 取消任务</button>"
"<button onclick=\"act('/api/usb-reset','正在硬件重置 USB 总线')\">🔄 重置 USB</button>"
"<button onclick=\"act('/api/identify','板载指示灯闪烁中')\">💡 寻机闪灯</button>"
"</div></div>"

"<div class=\"card\"><h2>手机 AirPrint / 安卓 / 电脑连接</h2>"
"<div class=\"kv\"><span>Wi-Fi 状态</span><b id=\"stWifi\">-</b></div>"
"<div class=\"kv\"><span>局域网 IPv4 地址</span><b id=\"stIp\">-</b></div>"
"<div class=\"kv\"><span>苹果 AirPrint / 安卓名称</span><b id=\"stPname\">-</b></div>"
"<div class=\"kv\"><span>IPP 无驱打印地址</span><b id=\"stIpp\">-</b></div>"
"<div class=\"kv\"><span>Windows RAW 端口</span><b id=\"stRaw\">-</b></div>"
"<div class=\"tip\">📱 <b>iPhone / iPad</b>：打开照片或文件 → 共享 → <b>打印</b> → 直接选择上方打印机（原生 AirPrint 免装 App）。<br>"
"🤖 <b>安卓手机</b>：系统设置开启“默认打印服务”或 Mopria，点击打印即可自动发现。<br>"
"💻 <b>Win10/11</b>：可直接添加 IPP 网络打印机，或添加标准 TCP/IP 端口（RAW 9100）配合 HP M1005 驱动使用。</div>"
"</div></div>"

"<div class=\"grid\">"
"<div class=\"card\"><h2>打印质量与名称设置（即时生效）</h2>"
"<label>AirPrint / 安卓广播显示名称</label><input id=\"fPname\" maxlength=\"60\">"
"<label>默认纸张规格</label><select id=\"fPaper\">"
"<option value=\"0\">A4 (210 × 297 mm)</option>"
"<option value=\"1\">Letter (8.5 × 11 in)</option>"
"<option value=\"2\">A5 (148 × 210 mm)</option>"
"<option value=\"3\">B5 JIS (182 × 257 mm)</option>"
"<option value=\"4\">Legal (8.5 × 14 in)</option></select>"
"<label>半色调图像抖动算法</label><select id=\"fDither\">"
"<option value=\"0\">混合模式：文字锐利黑边 + 图片平滑抖动（推荐）</option>"
"<option value=\"1\">Floyd-Steinberg 误差扩散（打印照片/灰阶图最佳）</option>"
"<option value=\"2\">8×8 激光聚簇网点半色调（传统激光画册质感）</option>"
"<option value=\"3\">纯黑白高锐度二值阈值（纯文字/二维码/条形码最佳）</option></select>"
"<label>激光碳粉浓度：<span id=\"lblDen\">3</span> / 5</label>"
"<input type=\"range\" id=\"fDensity\" min=\"1\" max=\"5\" value=\"3\" oninput=\"lblDen.textContent=this.value\">"
"<label>深浅/对比度微调：<span id=\"lblCon\">0</span>（发票字迹淡可调至 +15 ~ +30）</label>"
"<input type=\"range\" id=\"fContrast\" min=\"-40\" max=\"40\" value=\"0\" oninput=\"lblCon.textContent=this.value\">"
"<label style=\"margin-top:10px\"><input type=\"checkbox\" id=\"fEcono\">开启 HP EconoMode 省墨模式</label>"
"<div class=\"btns\"><button class=\"pri\" onclick=\"savePrint()\">💾 保存打印设置</button></div>"
"</div>"

"<div class=\"card\"><h2>家庭 2.4GHz Wi-Fi 与固定 IP 配置</h2>"
"<div style=\"display:flex;gap:8px;align-items:flex-end\">"
"<div style=\"flex:1\"><label>2.4GHz Wi-Fi 名称 (SSID)</label><input id=\"fSsid\" maxlength=\"32\" placeholder=\"输入或点击右侧扫描\"></div>"
"<button onclick=\"scanWifi()\">🔍 扫描</button></div>"
"<select id=\"wifiList\" style=\"margin-top:6px;display:none\" onchange=\"if(this.value)fSsid.value=this.value\"></select>"
"<label>Wi-Fi 密码</label><input id=\"fPass\" type=\"password\" maxlength=\"64\" placeholder=\"留空表示不修改已存密码\">"
"<label>局域网主机名 (.local)</label><input id=\"fHost\" maxlength=\"30\" placeholder=\"hp-m1005\">"
"<label style=\"margin-top:10px\"><input type=\"checkbox\" id=\"fStatic\" onchange=\"stBox.style.display=this.checked?'block':'none'\">使用固定静态 IP（推荐给 Windows 9100 端口）</label>"
"<div id=\"stBox\" style=\"display:none\">"
"<label>固定 IPv4 地址</label><input id=\"fSip\" placeholder=\"192.168.1.188\">"
"<label>默认网关</label><input id=\"fSgw\" placeholder=\"192.168.1.1\">"
"<label>子网掩码</label><input id=\"fSmask\" value=\"255.255.255.0\">"
"</div>"
"<div class=\"btns\"><button class=\"pri\" onclick=\"saveWifi()\">📶 保存网络并重启</button></div>"
"</div></div>"

"<div class=\"card\"><h2>固件无线升级 (Web OTA)</h2>"
"<div style=\"display:flex;flex-wrap:wrap;gap:10px;align-items:center\">"
"<input type=\"file\" id=\"otaFile\" accept=\".bin\" style=\"flex:1;min-width:220px\">"
"<button class=\"pri\" onclick=\"uploadOta()\">🚀 上传 firmware.bin 升级</button></div>"
"<div class=\"prog\" id=\"otaProgWrap\" style=\"display:none\"><div class=\"prog-bar\" id=\"otaProg\"></div></div>"
"<div class=\"tip\">当前固件版本：<b>" FW_VERSION_STR "</b>（板载物理 BOOT 键：短按打印测试页 ｜ 长按 2 秒取消打印 ｜ 长按 6 秒重新开启配网热点）</div>"
"</div></div>"
"<div class=\"toast\" id=\"toast\"></div>"

"<script>"
"let formLoaded=false;"
"function msg(t,err){const el=document.getElementById('toast');el.textContent=t;el.style.background=err?'#dc2626':'#0284c7';el.style.display='block';setTimeout(()=>el.style.display='none',3200);}"
"async function act(u,okMsg){try{const r=await fetch(u,{method:'POST'});const j=await r.json();msg(j.ok?okMsg:(j.msg||'操作失败'),!j.ok);poll();}catch(e){msg('网络请求失败',true);}}"
"async function poll(){try{const r=await fetch('/api/status');const d=await r.json();"
"const ub=document.getElementById('usbBadge');"
"if(!d.usb.connected){ub.className='badge b-err';ub.textContent='USB 未连接打印机';stUsb.textContent='未检测到 USB 打印机 (请检查 OTG 口与 5V VBUS)';stPaper.textContent='-';}"
"else{stUsb.textContent=d.usb.product+' ('+d.usb.vid_pid+')';"
"if(d.usb.paper_empty){ub.className='badge b-warn';ub.textContent='打印机缺纸';stPaper.textContent='⚠️ 缺纸 (放入纸张自动继续)';}"
"else if(d.usb.has_error){ub.className='badge b-warn';ub.textContent='打印机状态异常';stPaper.textContent='请检查硒鼓舱门或卡纸 (0x'+d.usb.port_hex+')';}"
"else{ub.className='badge b-ok';ub.textContent='M1005 就绪';stPaper.textContent='正常在线 (0x'+d.usb.port_hex+')';}}"
"if(d.job.busy){stJob.textContent=d.job.source+' - '+d.job.name+' (第 '+d.job.page+' 页)';jobProgWrap.style.display='block';jobProg.style.width=(d.job.pct>=0?d.job.pct:50)+'%';}"
"else{stJob.textContent=d.job.last_err?('空闲 (上次: '+d.job.last_err+')'):'空闲待命';jobProgWrap.style.display='none';}"
"stCount.textContent=d.job.done_jobs+' 次 / '+d.job.done_pages+' 页';"
"stMem.textContent=d.sys.iram_kb+' KB / '+d.sys.psram_kb+' KB';"
"stWifi.textContent=d.wifi.connected?(d.wifi.ssid+' ('+d.wifi.rssi+' dBm)'):(d.wifi.ap_active?('配网热点: '+d.wifi.ap_ssid):'正在连接...');"
"stIp.textContent=d.wifi.ip;stPname.textContent=d.cfg.printer_name;"
"stIpp.textContent='http://'+d.wifi.ip+':631/ipp/print';stRaw.textContent=d.wifi.ip+' : 9100';"
"if(!formLoaded){formLoaded=true;fPname.value=d.cfg.printer_name;fPaper.value=d.cfg.paper;fDither.value=d.cfg.dither;"
"fDensity.value=d.cfg.density;lblDen.textContent=d.cfg.density;fContrast.value=d.cfg.contrast;lblCon.textContent=d.cfg.contrast;"
"fEcono.checked=d.cfg.economode;fSsid.value=d.cfg.ssid;fHost.value=d.cfg.hostname;"
"fStatic.checked=d.cfg.static_en;stBox.style.display=d.cfg.static_en?'block':'none';"
"if(d.cfg.sip)fSip.value=d.cfg.sip;if(d.cfg.sgw)fSgw.value=d.cfg.sgw;if(d.cfg.smask)fSmask.value=d.cfg.smask;}"
"}catch(e){}}"
"async function savePrint(){const p=new URLSearchParams({pname:fPname.value,paper:fPaper.value,dither:fDither.value,density:fDensity.value,contrast:fContrast.value,econo:fEcono.checked?'1':'0'});"
"const r=await fetch('/api/settings/print',{method:'POST',body:p});const j=await r.json();msg(j.msg||'已保存',!j.ok);poll();}"
"async function scanWifi(){msg('正在扫描 2.4GHz Wi-Fi...');try{const r=await fetch('/api/wifi-scan');const list=await r.json();"
"wifiList.innerHTML='<option value=\"\">-- 点击选择扫描到的 Wi-Fi ('+list.length+' 个) --</option>';"
"list.forEach(ap=>{const o=document.createElement('option');o.value=ap.ssid;o.textContent=ap.ssid+' ('+ap.rssi+' dBm)'+(ap.open?' [开放]':'');wifiList.appendChild(o);});"
"wifiList.style.display='block';if(list.length&&!fSsid.value)fSsid.value=list[0].ssid;}catch(e){msg('扫描失败',true);}}"
"async function saveWifi(){if(!fSsid.value.trim()){msg('请输入 Wi-Fi 名称',true);return;}"
"const p=new URLSearchParams({ssid:fSsid.value.trim(),pass:fPass.value,host:fHost.value.trim(),static_en:fStatic.checked?'1':'0',sip:fSip.value.trim(),sgw:fSgw.value.trim(),smask:fSmask.value.trim()});"
"const r=await fetch('/api/settings/wifi',{method:'POST',body:p});const j=await r.json();msg(j.msg||'已保存，设备即将重启',!j.ok);}"
"function uploadOta(){const f=otaFile.files[0];if(!f){msg('请先选择 firmware.bin 文件',true);return;}"
"otaProgWrap.style.display='block';otaProg.style.width='0%';const xhr=new XMLHttpRequest();xhr.open('POST','/api/ota');"
"xhr.upload.onprogress=e=>{if(e.lengthComputable)otaProg.style.width=Math.round(e.loaded*100/e.total)+'%';};"
"xhr.onload=()=>{if(xhr.status===200){msg('固件升级成功！ESP32 正在重启...');}else{msg('升级失败: '+xhr.responseText,true);}};"
"xhr.onerror=()=>msg('上传中断',true);xhr.send(f);}"
"poll();setInterval(poll,2000);"
"</script></body></html>";

/* Simple URL form decoder (`key=val&...`) */
static int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool form_get_field(const char *body, const char *key, char *out, size_t out_sz)
{
    if (!out || out_sz == 0) return false;
    out[0] = '\0';
    if (!body || !key) return false;

    size_t klen = strlen(key);
    const char *p = body;
    while (*p) {
        if (strncmp(p, key, klen) == 0 && p[klen] == '=') {
            p += klen + 1;
            size_t j = 0;
            while (*p && *p != '&' && j < out_sz - 1) {
                if (*p == '+') {
                    out[j++] = ' ';
                    p++;
                } else if (*p == '%' && hex_val(p[1]) >= 0 && hex_val(p[2]) >= 0) {
                    out[j++] = (char)((hex_val(p[1]) << 4) | hex_val(p[2]));
                    p += 3;
                } else {
                    out[j++] = *p++;
                }
            }
            out[j] = '\0';
            return true;
        }
        const char *amp = strchr(p, '&');
        if (!amp) break;
        p = amp + 1;
    }
    return false;
}

static size_t json_str(char *dst, size_t pos, size_t cap, const char *s)
{
    if (pos + 2 >= cap) return pos;
    dst[pos++] = '"';
    if (s) {
        for (size_t i = 0; s[i] && pos + 6 < cap; i++) {
            unsigned char c = (unsigned char)s[i];
            if (c == '"' || c == '\\') {
                dst[pos++] = '\\';
                dst[pos++] = (char)c;
            } else if (c >= 0x20) {
                dst[pos++] = (char)c;
            }
        }
    }
    if (pos + 1 < cap) dst[pos++] = '"';
    dst[pos] = '\0';
    return pos;
}

static esp_err_t send_json(httpd_req_t *req, const char *json)
{
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
}

static void delayed_reboot_cb(void *arg)
{
    (void)arg;
    esp_restart();
}

static void schedule_reboot_ms(uint32_t delay_ms)
{
    esp_timer_handle_t t = NULL;
    const esp_timer_create_args_t args = { .callback = delayed_reboot_cb, .name = "reboot" };
    if (esp_timer_create(&args, &t) == ESP_OK) {
        esp_timer_start_once(t, (uint64_t)delay_ms * 1000ULL);
    }
}

/* -------------------------------------------------------------------------- */
/* HTTP Route Handlers                                                        */
/* -------------------------------------------------------------------------- */

static esp_err_t handle_root_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, k_index_html, sizeof(k_index_html) - 1);
}

static esp_err_t handle_api_status(httpd_req_t *req)
{
    app_config_t cfg;
    app_config_get(&cfg);

    usb_m1005_status_t ust;
    usb_m1005_get_status(&ust, true);

    pipe_status_t pst;
    print_pipeline_get_status(&pst);

    wifi_status_info_t wst;
    wifi_mgr_get_status(&wst);
    char ip_str[32];
    wifi_mgr_get_ip_str(ip_str, sizeof(ip_str));

    char *buf = (char *)malloc(2048);
    if (!buf) {
        return httpd_resp_send_500(req);
    }

    size_t p = 0;
    const size_t cap = 2048;
#define PUT(...) (p += (size_t)snprintf(buf + p, p < cap ? cap - p : 0, __VA_ARGS__))
#define JSTR(s)  (p = json_str(buf, p, cap, (s)))

    PUT("{\"usb\":{\"connected\":%s,\"vid_pid\":\"%04x:%04x\",\"port_hex\":\"%02x\","
        "\"paper_empty\":%s,\"has_error\":%s,\"product\":",
        ust.connected ? "true" : "false", ust.vid, ust.pid, ust.port_status,
        ust.paper_empty ? "true" : "false", ust.has_error ? "true" : "false");
    JSTR(ust.product);
    PUT("},\"job\":{\"busy\":%s,\"page\":%d,\"pct\":%d,\"done_jobs\":%lu,\"done_pages\":%lu,\"source\":",
        pst.state != PIPE_STATE_IDLE ? "true" : "false",
        pst.current_page, pst.progress_percent,
        (unsigned long)pst.completed_jobs, (unsigned long)pst.completed_pages);
    JSTR(pst.active_source);
    PUT(",\"name\":");
    JSTR(pst.active_job_name);
    PUT(",\"last_err\":");
    JSTR(pst.last_error);
    PUT("},\"wifi\":{\"connected\":%s,\"ap_active\":%s,\"rssi\":%d,\"ip\":",
        wst.sta_connected ? "true" : "false", wst.ap_active ? "true" : "false", wst.rssi);
    JSTR(ip_str);
    PUT(",\"ssid\":");
    JSTR(wst.ssid);
    PUT(",\"ap_ssid\":");
    JSTR(wst.ap_ssid);
    PUT("},\"cfg\":{\"printer_name\":");
    JSTR(cfg.printer_name);
    PUT(",\"hostname\":");
    JSTR(cfg.hostname);
    PUT(",\"ssid\":");
    JSTR(cfg.wifi_ssid);
    PUT(",\"density\":%d,\"economode\":%s,\"dither\":%d,\"contrast\":%d,\"paper\":%d,\"static_en\":%s,\"sip\":",
        cfg.density, cfg.economode ? "true" : "false", cfg.dither_mode,
        cfg.contrast_bias, cfg.default_paper, cfg.use_static_ip ? "true" : "false");
    JSTR(cfg.static_ip);
    PUT(",\"sgw\":");
    JSTR(cfg.static_gw);
    PUT(",\"smask\":");
    JSTR(cfg.static_mask);
    PUT("},\"sys\":{\"iram_kb\":%u,\"psram_kb\":%u}}",
        (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
        (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));

#undef PUT
#undef JSTR

    esp_err_t err = send_json(req, buf);
    free(buf);
    return err;
}

static esp_err_t handle_api_test_page(httpd_req_t *req)
{
    if (!usb_m1005_is_connected()) {
        return send_json(req, "{\"ok\":false,\"msg\":\"未检测到 USB 打印机连接\"}");
    }
    if (print_pipeline_trigger_test_page() != ESP_OK) {
        return send_json(req, "{\"ok\":false,\"msg\":\"打印机当前正忙\"}");
    }
    return send_json(req, "{\"ok\":true}");
}

static esp_err_t handle_api_cancel(httpd_req_t *req)
{
    print_pipeline_request_cancel();
    return send_json(req, "{\"ok\":true}");
}

static esp_err_t handle_api_usb_reset(httpd_req_t *req)
{
    usb_m1005_bus_reset();
    return send_json(req, "{\"ok\":true}");
}

static esp_err_t handle_api_identify(httpd_req_t *req)
{
    status_led_identify();
    return send_json(req, "{\"ok\":true}");
}

static esp_err_t handle_api_wifi_scan(httpd_req_t *req)
{
    char *buf = (char *)malloc(2048);
    if (!buf) return httpd_resp_send_500(req);
    wifi_mgr_scan_json(buf, 2048);
    esp_err_t err = send_json(req, buf);
    free(buf);
    return err;
}

static esp_err_t read_post_form(httpd_req_t *req, char *buf, size_t cap)
{
    if (req->content_len >= cap) return ESP_FAIL;
    size_t got = 0;
    while (got < req->content_len) {
        int r = httpd_req_recv(req, buf + got, req->content_len - got);
        if (r <= 0) return ESP_FAIL;
        got += (size_t)r;
    }
    buf[got] = '\0';
    return ESP_OK;
}

static esp_err_t handle_api_save_print(httpd_req_t *req)
{
    char body[512];
    if (read_post_form(req, body, sizeof(body)) != ESP_OK) {
        return send_json(req, "{\"ok\":false,\"msg\":\"请求无效\"}");
    }

    char pname[64] = "", s_paper[16] = "", s_dither[16] = "", s_den[16] = "", s_con[16] = "", s_eco[8] = "";
    form_get_field(body, "pname", pname, sizeof(pname));
    form_get_field(body, "paper", s_paper, sizeof(s_paper));
    form_get_field(body, "dither", s_dither, sizeof(s_dither));
    form_get_field(body, "density", s_den, sizeof(s_den));
    form_get_field(body, "contrast", s_con, sizeof(s_con));
    form_get_field(body, "econo", s_eco, sizeof(s_eco));

    esp_err_t err = app_config_save_print_tuning(
        s_den[0] ? atoi(s_den) : 3,
        strcmp(s_eco, "1") == 0,
        s_dither[0] ? atoi(s_dither) : 0,
        s_con[0] ? atoi(s_con) : 0,
        s_paper[0] ? atoi(s_paper) : 0,
        pname);
    if (err != ESP_OK) {
        return send_json(req, "{\"ok\":false,\"msg\":\"保存 NVS 失败\"}");
    }

    /* Live update mDNS AirPrint & Mopria instance name without rebooting! */
    ipp_server_refresh_mdns();
    return send_json(req, "{\"ok\":true,\"msg\":\"打印质量与广播名称已保存并立即生效！\"}");
}

static esp_err_t handle_api_save_wifi(httpd_req_t *req)
{
    char body[512];
    if (read_post_form(req, body, sizeof(body)) != ESP_OK) {
        return send_json(req, "{\"ok\":false,\"msg\":\"请求无效\"}");
    }

    app_config_t cfg;
    app_config_get(&cfg);

    char ssid[33] = "", pass[65] = "", host[32] = "", st_en[8] = "";
    form_get_field(body, "ssid", ssid, sizeof(ssid));
    bool has_pass = form_get_field(body, "pass", pass, sizeof(pass));
    form_get_field(body, "host", host, sizeof(host));
    form_get_field(body, "static_en", st_en, sizeof(st_en));

    if (!ssid[0]) {
        return send_json(req, "{\"ok\":false,\"msg\":\"SSID 不能为空\"}");
    }
    snprintf(cfg.wifi_ssid, sizeof(cfg.wifi_ssid), "%s", ssid);
    if (has_pass && pass[0] != '\0') {
        snprintf(cfg.wifi_pass, sizeof(cfg.wifi_pass), "%s", pass);
    }
    if (host[0]) {
        snprintf(cfg.hostname, sizeof(cfg.hostname), "%s", host);
    }
    cfg.use_static_ip = (strcmp(st_en, "1") == 0);
    if (cfg.use_static_ip) {
        form_get_field(body, "sip", cfg.static_ip, sizeof(cfg.static_ip));
        form_get_field(body, "sgw", cfg.static_gw, sizeof(cfg.static_gw));
        form_get_field(body, "smask", cfg.static_mask, sizeof(cfg.static_mask));
    }

    if (app_config_save(&cfg) != ESP_OK) {
        return send_json(req, "{\"ok\":false,\"msg\":\"写入配置失败\"}");
    }

    schedule_reboot_ms(1200);
    return send_json(req, "{\"ok\":true,\"msg\":\"Wi-Fi 配置已保存，正在重启连接家庭网络...\"}");
}

static esp_err_t handle_api_ota(httpd_req_t *req)
{
    if (print_pipeline_is_busy()) {
        httpd_resp_set_status(req, "409 Conflict");
        return httpd_resp_send(req, "Printer is busy printing", HTTPD_RESP_USE_STRLEN);
    }
    if (req->content_len < 65536) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_send(req, "Invalid firmware size", HTTPD_RESP_USE_STRLEN);
    }

    const esp_partition_t *update_part = esp_ota_get_next_update_partition(NULL);
    if (!update_part) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        return httpd_resp_send(req, "No OTA partition found", HTTPD_RESP_USE_STRLEN);
    }

    esp_ota_handle_t ota_hdl = 0;
    esp_err_t err = esp_ota_begin(update_part, OTA_WITH_SEQUENTIAL_WRITES, &ota_hdl);
    if (err != ESP_OK) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        return httpd_resp_send(req, esp_err_to_name(err), HTTPD_RESP_USE_STRLEN);
    }

    uint8_t *chunk = (uint8_t *)malloc(4096);
    if (!chunk) {
        esp_ota_abort(ota_hdl);
        return httpd_resp_send_500(req);
    }

    size_t remaining = req->content_len;
    while (remaining > 0) {
        size_t to_read = remaining < 4096 ? remaining : 4096;
        int r = httpd_req_recv(req, (char *)chunk, to_read);
        if (r <= 0) {
            free(chunk);
            esp_ota_abort(ota_hdl);
            httpd_resp_set_status(req, "400 Bad Request");
            return httpd_resp_send(req, "Upload interrupted", HTTPD_RESP_USE_STRLEN);
        }
        err = esp_ota_write(ota_hdl, chunk, (size_t)r);
        if (err != ESP_OK) {
            free(chunk);
            esp_ota_abort(ota_hdl);
            httpd_resp_set_status(req, "500 Internal Server Error");
            return httpd_resp_send(req, esp_err_to_name(err), HTTPD_RESP_USE_STRLEN);
        }
        remaining -= (size_t)r;
    }
    free(chunk);

    err = esp_ota_end(ota_hdl);
    if (err == ESP_OK) {
        err = esp_ota_set_boot_partition(update_part);
    }
    if (err != ESP_OK) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        return httpd_resp_send(req, "Firmware verification failed", HTTPD_RESP_USE_STRLEN);
    }

    ESP_LOGI(TAG, "OTA firmware written successfully; rebooting into new partition!");
    schedule_reboot_ms(1200);
    return send_json(req, "{\"ok\":true}");
}

/* Captive portal 302 redirect so iOS / Android pop-up opens http://192.168.4.1/ automatically */
static esp_err_t handle_captive_redirect(httpd_req_t *req, httpd_err_code_t err)
{
    (void)err;
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
    return httpd_resp_send(req, "Redirecting to Setup", HTTPD_RESP_USE_STRLEN);
}

esp_err_t web_ui_start(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = 80;
    config.stack_size = 8192; /* Allocated in internal SRAM -> 100% safe for NVS & OTA Flash writes! */
    config.max_uri_handlers = 12;
    config.lru_purge_enable = true;

    httpd_handle_t server = NULL;
    esp_err_t err = httpd_start(&server, &config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start Web UI on port 80: %s", esp_err_to_name(err));
        return err;
    }

    static const httpd_uri_t routes[] = {
        { .uri = "/",                   .method = HTTP_GET,  .handler = handle_root_get },
        { .uri = "/api/status",         .method = HTTP_GET,  .handler = handle_api_status },
        { .uri = "/api/wifi-scan",      .method = HTTP_GET,  .handler = handle_api_wifi_scan },
        { .uri = "/api/test-page",      .method = HTTP_POST, .handler = handle_api_test_page },
        { .uri = "/api/cancel",         .method = HTTP_POST, .handler = handle_api_cancel },
        { .uri = "/api/usb-reset",      .method = HTTP_POST, .handler = handle_api_usb_reset },
        { .uri = "/api/identify",       .method = HTTP_POST, .handler = handle_api_identify },
        { .uri = "/api/settings/print", .method = HTTP_POST, .handler = handle_api_save_print },
        { .uri = "/api/settings/wifi",  .method = HTTP_POST, .handler = handle_api_save_wifi },
        { .uri = "/api/ota",            .method = HTTP_POST, .handler = handle_api_ota },
    };

    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); i++) {
        httpd_register_uri_handler(server, &routes[i]);
    }
    httpd_register_err_handler(server, HTTPD_404_NOT_FOUND, handle_captive_redirect);

    ESP_LOGI(TAG, "Web Admin Dashboard & OTA server started on HTTP port 80");
    return ESP_OK;
}
