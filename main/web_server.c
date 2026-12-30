#include "web_server.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "app_config.h"
#include "esp_http_server.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "tcp_print_server.h"
#include "ipp_server.h"
#include "printer_proto.h"
#include "usb_printer.h"
#include "wifi_manager.h"
#include "wsd_service.h"

#define TAG "web_srv"

static httpd_handle_t s_server = NULL;

static const char INDEX_HTML[] =
"<!DOCTYPE html><html lang='zh-CN'><head>"
"<meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'>"
"<title>ESP32-S3 无线打印服务器</title>"
"<style>"
"body{font-family:-apple-system,BlinkMacSystemFont,'Segoe UI',sans-serif;background:#f5f6f8;color:#1f2937;margin:0;padding:16px}"
".wrap{max-width:560px;margin:0 auto}"
".card{background:#fff;border-radius:12px;padding:16px;margin-bottom:14px;box-shadow:0 1px 4px rgba(0,0,0,.08)}"
"h1{font-size:20px;margin:0 0 6px}h2{font-size:15px;margin:0 0 10px}"
".sub{font-size:13px;color:#6b7280;margin:0 0 12px}"
".row{display:flex;justify-content:space-between;font-size:14px;padding:5px 0;border-bottom:1px solid #f0f1f3}"
".row:last-child{border-bottom:none}"
".ok{color:#059669;font-weight:600}.bad{color:#dc2626;font-weight:600}"
"label{display:block;font-size:13px;margin:8px 0 4px;color:#374151}"
"input,select{width:100%;box-sizing:border-box;padding:9px 10px;border:1px solid #d1d5db;border-radius:8px;font-size:14px}"
"button,a.btn{display:inline-block;padding:9px 14px;border:none;border-radius:8px;font-size:14px;cursor:pointer;text-decoration:none;text-align:center;margin:6px 6px 0 0}"
".pri{background:#2563eb;color:#fff}.sec{background:#eef2ff;color:#1d4ed8}.dan{background:#fee2e2;color:#b91c1c}"
".msg{font-size:13px;margin-top:8px;color:#059669}"
"</style></head><body><div class='wrap'>"
"<div class='card'><h1>ESP32-S3 无线打印服务器</h1>"
"<p class='sub'>Raw TCP 9100 透传 · USB Host Printer Class</p>"
"<div class='row'><span>免驱打印 (AirPrint/IPP)</span><span class='ok' id='ipp_addr'>端口 631</span></div>"
"<div class='row'><span>打印机状态</span><span id='p_state'>读取中...</span></div>"
"<div class='row'><span>型号</span><span id='p_model'>-</span></div>"
"<div class='row'><span>USB ID / 协议</span><span id='p_id'>-</span></div>"
"<div class='row'><span>指令集 (CMD)</span><span id='p_cmd'>-</span></div>"
"<div class='row'><span>网络地址</span><span id='w_addr'>-</span></div>"
"<div class='row'><span>IPP 免驱统计</span><span id='i_stat'>-</span></div>"
"<div class='row'><span>TCP 9100 统计</span><span id='s_stat'>-</span></div>"
"<div class='row'><span>系统状态</span><span id='sys_stat'>-</span></div>"
"<button class='pri' onclick='testPage()'>打印测试页</button>"
"<a class='btn sec' href='/setup.ps1'>下载 Windows 一键脚本</a>"
"<a class='btn sec' href='/setup.sh'>下载 macOS/Linux 脚本</a>"
"<button class='sec' onclick='rebootDev()'>重启设备</button>"
"<div id='action_msg' class='msg'></div></div>"
"<div class='card'><h2>Wi-Fi 配网</h2>"
"<button class='sec' onclick='scanWifi()'>扫描附近 Wi-Fi</button>"
"<label>选择或输入 SSID</label>"
"<select id='ssid_list' onchange=\"if(this.value)document.getElementById('ssid').value=this.value\"><option value=''>-- 点击扫描或手动输入 --</option></select>"
"<input id='ssid' placeholder='Wi-Fi 名称'>"
"<label>Wi-Fi 密码</label><input id='pass' type='password' placeholder='无密码可留空'>"
"<label>mDNS 主机名 (访问地址为 主机名.local)</label><input id='host' placeholder='printer'>"
"<button class='pri' onclick='saveWifi()'>保存并重启连接</button>"
"<button class='dan' onclick='resetWifi()'>重置配网</button>"
"<div id='wifi_msg' class='msg'></div></div>"
"</div><script>"
"async function refresh(){"
"try{const r=await fetch('/api/status');const d=await r.json();"
"const ps=document.getElementById('p_state');"
"ps.textContent=d.printer.connected?'已连接':'未检测到打印机';"
"ps.className=d.printer.connected?'ok':'bad';"
"document.getElementById('p_model').textContent=d.printer.connected?(d.printer.mfg+' '+d.printer.model):'-';"
"document.getElementById('p_id').textContent=d.printer.connected?(d.printer.vid+':'+d.printer.pid+' (proto '+d.printer.proto+')'):'-';"
"document.getElementById('p_cmd').textContent=d.printer.cmd||'-';"
"document.getElementById('w_addr').textContent=d.wifi.ip+' ('+d.wifi.host+'.local:9100)';"
"document.getElementById('ipp_addr').textContent='ipp://'+d.wifi.ip+':631/ipp/print';"
"document.getElementById('i_stat').textContent=d.ipp.jobs+' 任务 / '+d.ipp.pages+' 页 / 队列 '+d.ipp.queued+' ('+Math.round(d.ipp.qbytes/1024)+'KB)'+(d.ipp.active?' · 打印中':'')+(d.ipp.err?' ['+d.ipp.err+']':'');"
"document.getElementById('s_stat').textContent=d.stats.jobs+' 个任务 / '+d.stats.bytes+' 字节'+(d.stats.active?' (打印中)':'');"
"document.getElementById('sys_stat').textContent='SRAM '+Math.round(d.sys.heap/1024)+'KB · PSRAM '+Math.round(d.sys.psram/1024)+'KB · RSSI '+d.wifi.rssi+'dBm · '+d.sys.uptime+'s';"
"if(!document.getElementById('host').value)document.getElementById('host').value=d.wifi.host;"
"if(!document.getElementById('ssid').value&&d.wifi.ssid)document.getElementById('ssid').value=d.wifi.ssid;"
"}catch(e){}}"
"async function scanWifi(){"
"const m=document.getElementById('wifi_msg');m.textContent='扫描中...';"
"try{let r=await fetch('/api/scan');let d=await r.json();"
"for(let i=0;i<20&&d.scanning;i++){"
"await new Promise(ok=>setTimeout(ok,700));"
"r=await fetch('/api/scan?poll=1');d=await r.json();}"
"if(d.err){m.textContent='扫描失败: '+d.err;return;}"
"const list=d.items||[];"
"const sel=document.getElementById('ssid_list');sel.innerHTML=\"<option value=''>-- 请选择 --</option>\";"
"list.forEach(x=>{const o=document.createElement('option');o.value=x.ssid;o.textContent=x.ssid+' ('+x.rssi+' dBm)';sel.appendChild(o);});"
"m.textContent=d.scanning?'扫描超时，请重试':('已找到 '+list.length+' 个网络');}"
"catch(e){m.textContent='扫描失败，请重试 ('+(e.message||e)+')';}}"
"async function saveWifi(){"
"const ssid=document.getElementById('ssid').value.trim();"
"const pass=document.getElementById('pass').value;"
"const host=document.getElementById('host').value.trim()||'printer';"
"if(!ssid){alert('请输入 Wi-Fi 名称');return;}"
"const body='ssid='+encodeURIComponent(ssid)+'&pass='+encodeURIComponent(pass)+'&host='+encodeURIComponent(host);"
"const r=await fetch('/api/wifi',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body});"
"document.getElementById('wifi_msg').textContent=await r.text();}"
"async function testPage(){"
"const r=await fetch('/api/testpage',{method:'POST'});"
"document.getElementById('action_msg').textContent=await r.text();}"
"async function rebootDev(){"
"if(!confirm('确定重启 ESP32-S3 吗？'))return;"
"const r=await fetch('/api/reboot',{method:'POST'});"
"document.getElementById('action_msg').textContent=await r.text();}"
"async function resetWifi(){"
"if(!confirm('确定清除 Wi-Fi 配置并重新进入热点配网模式吗？'))return;"
"const r=await fetch('/api/reset',{method:'POST'});"
"document.getElementById('wifi_msg').textContent=await r.text();}"
"refresh();setInterval(refresh,3000);"
"</script></body></html>";

static void delayed_reboot_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
}

static void json_escape(const char *src, char *dst, size_t dst_size)
{
    size_t j = 0;
    for (size_t i = 0; src && src[i] != '\0' && j + 2 < dst_size; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c == '"' || c == '\\') {
            dst[j++] = '\\';
            dst[j++] = (char)c;
        } else if (c >= 0x20 && c != 0x7f) {
            dst[j++] = (char)c;
        }
    }
    dst[j] = '\0';
}

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void url_decode(const char *src, char *dst, size_t dst_size)
{
    size_t j = 0;
    for (size_t i = 0; src[i] != '\0' && j + 1 < dst_size; i++) {
        if (src[i] == '+') {
            dst[j++] = ' ';
        } else if (src[i] == '%' && src[i + 1] && src[i + 2]) {
            int hi = hex_val(src[i + 1]);
            int lo = hex_val(src[i + 2]);
            if (hi >= 0 && lo >= 0) {
                dst[j++] = (char)((hi << 4) | lo);
                i += 2;
            } else {
                dst[j++] = src[i];
            }
        } else {
            dst[j++] = src[i];
        }
    }
    dst[j] = '\0';
}

static bool get_form_field(const char *body, const char *key, char *out, size_t out_size)
{
    out[0] = '\0';
    size_t key_len = strlen(key);
    const char *p = body;
    while (p && *p) {
        const char *amp = strchr(p, '&');
        size_t part_len = amp ? (size_t)(amp - p) : strlen(p);
        if (part_len > key_len && strncmp(p, key, key_len) == 0 && p[key_len] == '=') {
            char enc[128];
            size_t val_len = part_len - key_len - 1;
            if (val_len >= sizeof(enc)) {
                val_len = sizeof(enc) - 1;
            }
            memcpy(enc, p + key_len + 1, val_len);
            enc[val_len] = '\0';
            url_decode(enc, out, out_size);
            return true;
        }
        p = amp ? (amp + 1) : NULL;
    }
    return false;
}

static void make_safe_queue_name(const char *mfg, const char *model, char *out, size_t out_size)
{
    char combined[96];
    snprintf(combined, sizeof(combined), "%s_%s", mfg, model);
    size_t j = 0;
    for (size_t i = 0; combined[i] != '\0' && j + 1 < out_size; i++) {
        char c = combined[i];
        if (isalnum((unsigned char)c) || c == '_' || c == '-') {
            out[j++] = c;
        } else if (c == ' ' || c == '.') {
            if (j > 0 && out[j - 1] != '_') {
                out[j++] = '_';
            }
        }
    }
    out[j] = '\0';
    if (j == 0) {
        strncpy(out, "ESP32_USB_Printer", out_size - 1);
        out[out_size - 1] = '\0';
    }
}

static esp_err_t index_get_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, INDEX_HTML, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t status_get_handler(httpd_req_t *req)
{
    wifi_status_t wifi;
    usb_printer_info_t printer;
    tcp_print_stats_t stats;
    ipp_stats_t ipp;
    wifi_manager_get_status(&wifi);
    usb_printer_get_info(&printer);
    tcp_print_server_get_stats(&stats);
    ipp_server_get_stats(&ipp);

    int rssi = 0;
    wifi_ap_record_t ap_info;
    if (wifi.sta_connected && esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
        rssi = ap_info.rssi;
    }
    uint32_t free_heap = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    uint32_t free_psram = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    uint32_t uptime = (uint32_t)(xTaskGetTickCount() / configTICK_RATE_HZ);

    char mfg[96], mdl[96], cmd[192], ssid[64], err_msg[96], ipp_err[96];
    char protos[128];
    printer_caps_t caps;
    printer_proto_detect(&printer, &caps);
    printer_proto_format_summary(&caps, protos, sizeof(protos));
    json_escape(printer.manufacturer, mfg, sizeof(mfg));
    json_escape(printer.model, mdl, sizeof(mdl));
    json_escape(printer.command_set, cmd, sizeof(cmd));
    json_escape(wifi.ssid, ssid, sizeof(ssid));
    json_escape(stats.last_error, err_msg, sizeof(err_msg));
    json_escape(ipp.last_error, ipp_err, sizeof(ipp_err));

    char json[1152];
    int len = snprintf(json, sizeof(json),
                       "{\"wifi\":{\"ap\":%s,\"connected\":%s,\"ssid\":\"%s\",\"ip\":\"%s\",\"host\":\"%s\",\"rssi\":%d},"
                       "\"printer\":{\"connected\":%s,\"vid\":\"%04X\",\"pid\":\"%04X\",\"proto\":%u,"
                       "\"mfg\":\"%s\",\"model\":\"%s\",\"cmd\":\"%s\",\"backend\":\"%s\",\"protos\":\"%s\"},"
                       "\"stats\":{\"active\":%s,\"jobs\":%lu,\"bytes\":%llu,\"err\":\"%s\"},"
                       "\"ipp\":{\"active\":%s,\"jobs\":%lu,\"pages\":%lu,\"queued\":%lu,\"qbytes\":%llu,\"bytes\":%llu,\"err\":\"%s\"},"
                       "\"sys\":{\"heap\":%lu,\"psram\":%lu,\"uptime\":%lu}}",
                       wifi.ap_mode ? "true" : "false",
                       wifi.sta_connected ? "true" : "false",
                       ssid, wifi.ip, wifi.hostname, rssi,
                       printer.connected ? "true" : "false",
                       printer.vid, printer.pid, printer.protocol,
                       mfg, mdl, cmd,
                       printer_proto_backend_name(caps.raster_backend),
                       protos,
                       stats.job_active ? "true" : "false",
                       (unsigned long)stats.total_jobs,
                       (unsigned long long)stats.total_bytes,
                       err_msg,
                       ipp.job_active ? "true" : "false",
                       (unsigned long)ipp.total_jobs,
                       (unsigned long)ipp.total_pages,
                       (unsigned long)ipp.queued_jobs,
                       (unsigned long long)ipp.queued_bytes,
                       (unsigned long long)ipp.total_bytes,
                       ipp_err,
                       (unsigned long)free_heap,
                       (unsigned long)free_psram,
                       (unsigned long)uptime);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, json, len);
}

static esp_err_t scan_get_handler(httpd_req_t *req)
{
    char query[32] = {0};
    bool is_poll = false;
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char poll_val[8] = {0};
        if (httpd_query_key_value(query, "poll", poll_val, sizeof(poll_val)) == ESP_OK &&
            strcmp(poll_val, "1") == 0) {
            is_poll = true;
        }
    }

    if (!is_poll) {
        wifi_manager_start_scan();
    }

    wifi_scan_item_t *items = calloc(16, sizeof(wifi_scan_item_t));
    char *resp = malloc(2048);
    if (!items || !resp) {
        free(items);
        free(resp);
        return httpd_resp_send_500(req);
    }

    uint16_t count = 0;
    bool scanning = false;
    char err_msg[48] = {0};
    char esc_err[80] = {0};
    wifi_manager_get_scan_results(items, 16, &count, &scanning, err_msg, sizeof(err_msg));
    json_escape(err_msg, esc_err, sizeof(esc_err));

    size_t pos = (size_t)snprintf(resp, 2048, "{\"scanning\":%s,\"err\":\"%s\",\"items\":[",
                                  scanning ? "true" : "false", esc_err);
    int emitted = 0;
    for (uint16_t i = 0; i < count; i++) {
        if (items[i].ssid[0] == '\0') {
            continue;
        }
        char esc[80];
        json_escape(items[i].ssid, esc, sizeof(esc));
        int n = snprintf(resp + pos, 2048 - pos, "%s{\"ssid\":\"%s\",\"rssi\":%d}",
                         emitted ? "," : "", esc, items[i].rssi);
        if (n <= 0 || pos + (size_t)n + 4 >= 2048) {
            break;
        }
        pos += (size_t)n;
        emitted++;
    }
    resp[pos++] = ']';
    resp[pos++] = '}';
    resp[pos] = '\0';
    free(items);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t ret = httpd_resp_send(req, resp, (ssize_t)pos);
    free(resp);
    return ret;
}

static esp_err_t wifi_post_handler(httpd_req_t *req)
{
    char body[384];
    int total = req->content_len;
    if (total <= 0 || total >= (int)sizeof(body)) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "参数长度无效");
    }
    int received = httpd_req_recv(req, body, total);
    if (received <= 0) {
        return httpd_resp_send_500(req);
    }
    body[received] = '\0';

    char ssid[33], pass[65], host[33];
    get_form_field(body, "ssid", ssid, sizeof(ssid));
    get_form_field(body, "pass", pass, sizeof(pass));
    get_form_field(body, "host", host, sizeof(host));

    esp_err_t err = wifi_manager_save_config(ssid, pass, host);
    if (err != ESP_OK) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        return httpd_resp_sendstr(req, "保存失败");
    }

    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_sendstr(req, "已保存，ESP32 正在重启并连接 Wi-Fi...");
    xTaskCreate(delayed_reboot_task, "reboot", 2048, NULL, 1, NULL);
    return ESP_OK;
}

static esp_err_t testpage_post_handler(httpd_req_t *req)
{
    wifi_status_t wifi;
    wifi_manager_get_status(&wifi);
    esp_err_t err = usb_printer_print_test_page(wifi.hostname, wifi.ip);
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    if (err == ESP_OK) {
        return httpd_resp_sendstr(req, "测试页已发送到打印机！");
    }
    if (err == ESP_ERR_INVALID_STATE) {
        return httpd_resp_sendstr(req, "当前未检测到已连接的 USB 打印机");
    }
    return httpd_resp_sendstr(req, "发送失败，请查看串口日志");
}

static esp_err_t reset_post_handler(httpd_req_t *req)
{
    wifi_manager_clear_config();
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_sendstr(req, "已清除 Wi-Fi 配置，正在重启进入热点配网模式...");
    xTaskCreate(delayed_reboot_task, "reboot", 2048, NULL, 1, NULL);
    return ESP_OK;
}

static esp_err_t reboot_post_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_sendstr(req, "正在重启 ESP32-S3...");
    xTaskCreate(delayed_reboot_task, "reboot", 2048, NULL, 1, NULL);
    return ESP_OK;
}

static esp_err_t setup_ps1_handler(httpd_req_t *req)
{
    wifi_status_t wifi;
    usb_printer_info_t printer;
    wifi_manager_get_status(&wifi);
    usb_printer_get_info(&printer);

    char name[48];
    make_safe_queue_name(printer.connected ? printer.manufacturer : "ESP32",
                         printer.connected ? printer.model : "USB_Printer",
                         name, sizeof(name));

    char script[1024];
    int len = snprintf(script, sizeof(script),
                       "$ErrorActionPreference = 'Stop'\r\n"
                       "$hostAddr = '%s'\r\n"
                       "$portName = \"IP_${hostAddr}_9100\"\r\n"
                       "$printerName = '%s'\r\n"
                       "Write-Host \"Adding TCP/IP 9100 port -> ${hostAddr}:9100 ...\"\r\n"
                       "if (-not (Get-PrinterPort -Name $portName -ErrorAction SilentlyContinue)) {\r\n"
                       "    Add-PrinterPort -Name $portName -PrinterHostAddress $hostAddr -PortNumber 9100\r\n"
                       "}\r\n"
                       "$driver = Get-PrinterDriver | Select-Object -First 1 -ExpandProperty Name\r\n"
                       "Write-Host \"Tip: Install your printer's Windows driver if needed.\"\r\n"
                       "Write-Host \"Using driver: $driver (you can switch it in Printer Properties).\"\r\n"
                       "if (-not (Get-Printer -Name $printerName -ErrorAction SilentlyContinue)) {\r\n"
                       "    Add-Printer -Name $printerName -DriverName $driver -PortName $portName\r\n"
                       "}\r\n"
                       "Write-Host \"Done! Printer '$printerName' is ready.\"\r\n",
                       wifi.ip[0] ? wifi.ip : "printer.local",
                       name);

    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_set_hdr(req, "Content-Disposition", "attachment; filename=\"setup-printer.ps1\"");
    return httpd_resp_send(req, script, len);
}

static esp_err_t setup_sh_handler(httpd_req_t *req)
{
    wifi_status_t wifi;
    usb_printer_info_t printer;
    wifi_manager_get_status(&wifi);
    usb_printer_get_info(&printer);

    char name[48];
    make_safe_queue_name(printer.connected ? printer.manufacturer : "ESP32",
                         printer.connected ? printer.model : "USB_Printer",
                         name, sizeof(name));

    char script[640];
    int len = snprintf(script, sizeof(script),
                       "#!/usr/bin/env bash\n"
                       "set -euo pipefail\n"
                       "IP=\"%s\"\n"
                       "NAME=\"%s\"\n"
                       "echo \"Adding driverless IPP printer $NAME -> ipp://${IP}:%u/ipp/print ...\"\n"
                       "lpadmin -p \"$NAME\" -E -v \"ipp://${IP}:%u/ipp/print\" -m everywhere\n"
                       "echo \"Done! Check with: lpstat -p $NAME\"\n",
                       wifi.ip[0] ? wifi.ip : "printer.local",
                       name,
                       APP_IPP_PORT,
                       APP_IPP_PORT);

    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_set_hdr(req, "Content-Disposition", "attachment; filename=\"setup-printer.sh\"");
    return httpd_resp_send(req, script, len);
}

static esp_err_t portal_redirect_handler(httpd_req_t *req, httpd_err_code_t err)
{
    (void)err;
    wifi_status_t wifi;
    wifi_manager_get_status(&wifi);
    if (wifi.ap_mode) {
        httpd_resp_set_status(req, "302 Temporary Redirect");
        httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
        return httpd_resp_send(req, NULL, 0);
    }
    httpd_resp_set_status(req, "404 Not Found");
    return httpd_resp_sendstr(req, "Not Found");
}

static esp_err_t wsd_metadata_handler(httpd_req_t *req)
{
    usb_printer_info_t printer;
    wifi_status_t wifi;
    usb_printer_get_info(&printer);
    wifi_manager_get_status(&wifi);

    char uuid[48];
    wsd_service_get_uuid(uuid, sizeof(uuid));
    const char *mfg = printer.connected && printer.manufacturer[0] ? printer.manufacturer : "ESP32-S3";
    const char *mdl = printer.connected && printer.model[0] ? printer.model : "Wireless Print Server";

    char xml[1280];
    int len = snprintf(xml, sizeof(xml),
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
        "<soap:Envelope xmlns:soap=\"http://www.w3.org/2003/05/soap-envelope\" "
        "xmlns:wsdp=\"http://schemas.xmlsoap.org/ws/2006/02/devprof\" "
        "xmlns:wprt=\"http://schemas.microsoft.com/windows/2006/08/wdp/print\" "
        "xmlns:wsa=\"http://schemas.xmlsoap.org/ws/2004/08/addressing\">"
        "<soap:Body>"
        "<wsdp:ThisModel>"
        "<wsdp:Manufacturer>%s</wsdp:Manufacturer>"
        "<wsdp:ModelName>%s</wsdp:ModelName>"
        "</wsdp:ThisModel>"
        "<wsdp:ThisDevice>"
        "<wsdp:FriendlyName>%s %s (ESP32)</wsdp:FriendlyName>"
        "<wsdp:FirmwareVersion>1.1</wsdp:FirmwareVersion>"
        "<wsdp:SerialNumber>%s</wsdp:SerialNumber>"
        "</wsdp:ThisDevice>"
        "<wsdp:Relationship type=\"http://schemas.xmlsoap.org/ws/2006/02/devprof/host\">"
        "<wsdp:Hosted>"
        "<wsa:EndpointReference><wsa:Address>ipp://%s:%u/ipp/print</wsa:Address></wsa:EndpointReference>"
        "<wsdp:Types>wprt:PrintDeviceType</wsdp:Types>"
        "<wsdp:ServiceId>uri:%s/print</wsdp:ServiceId>"
        "</wsdp:Hosted>"
        "</wsdp:Relationship>"
        "</soap:Body></soap:Envelope>",
        mfg, mdl, mfg, mdl, uuid,
        wifi.ip[0] ? wifi.ip : "printer.local",
        (unsigned)APP_IPP_PORT, uuid);

    httpd_resp_set_type(req, "application/soap+xml; charset=utf-8");
    return httpd_resp_send(req, xml, len);
}

esp_err_t web_server_start(uint16_t port)
{
    if (s_server) {
        return ESP_OK;
    }

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = port;
    config.stack_size = 8192;
    config.max_uri_handlers = 16;
    config.lru_purge_enable = true;

    esp_err_t err = httpd_start(&s_server, &config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed: %s", esp_err_to_name(err));
        return err;
    }

    const httpd_uri_t uris[] = {
        {.uri = "/", .method = HTTP_GET, .handler = index_get_handler},
        {.uri = "/api/status", .method = HTTP_GET, .handler = status_get_handler},
        {.uri = "/api/scan", .method = HTTP_GET, .handler = scan_get_handler},
        {.uri = "/api/wifi", .method = HTTP_POST, .handler = wifi_post_handler},
        {.uri = "/api/testpage", .method = HTTP_POST, .handler = testpage_post_handler},
        {.uri = "/api/reset", .method = HTTP_POST, .handler = reset_post_handler},
        {.uri = "/api/reboot", .method = HTTP_POST, .handler = reboot_post_handler},
        {.uri = "/setup.ps1", .method = HTTP_GET, .handler = setup_ps1_handler},
        {.uri = "/setup.sh", .method = HTTP_GET, .handler = setup_sh_handler},
        {.uri = "/wsd", .method = HTTP_GET, .handler = wsd_metadata_handler},
        {.uri = "/wsd", .method = HTTP_POST, .handler = wsd_metadata_handler},
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        httpd_register_uri_handler(s_server, &uris[i]);
    }

    httpd_register_err_handler(s_server, HTTPD_404_NOT_FOUND, portal_redirect_handler);
    ESP_LOGI(TAG, "Web server started on port %u", port);
    return ESP_OK;
}
