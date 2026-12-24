#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "driver/gpio.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "ota_manager.h"
#include "rtsp_server.h"

static const char *TAG = "p4_captive_wifi";

#define NVS_NAMESPACE          "wifi_cfg"
#define NVS_KEY_AP_SSID        "ap_ssid"
#define NVS_KEY_PROFILES       "profiles"
#define NVS_KEY_SCAN_CACHE     "scan_cache"

#define DEFAULT_AP_SSID        "ESP32-P4-Setup"
#define AP_PASS                ""
#define AP_CHANNEL             6
#define AP_MAX_CONN            4

#define BOOT_RESET_GPIO        GPIO_NUM_0
#define RESET_HOLD_MS          3000

#define STA_MAX_RETRY          5
#define STA_CONNECT_TIMEOUT_MS 20000
#define MAX_SCAN_APS           64
#define MAX_SAVED_SSIDS        8
#define MAX_CACHED_SSIDS       24

#define WIFI_CONNECTED_BIT     BIT0
#define WIFI_FAIL_BIT          BIT1

typedef enum {
    STATE_TRY_STA = 0,
    STATE_PORTAL,
} app_state_t;

typedef struct {
    char ssid[33];
    char pass[65];
} wifi_profile_t;

typedef struct {
    char ssid[33];
    int8_t rssi;
} cached_ap_t;

static EventGroupHandle_t s_wifi_events;
static esp_netif_t *s_sta_netif = NULL;
static esp_netif_t *s_ap_netif = NULL;
static httpd_handle_t s_httpd = NULL;
static TaskHandle_t s_dns_task = NULL;
static esp_timer_handle_t s_apply_timer = NULL;

static volatile bool s_dns_running = false;
static volatile bool s_apply_pending = false;
static volatile bool s_clear_pending = false;
static volatile bool s_sta_active = false;
static volatile bool s_sta_connected = false;
static char s_sta_ip[16] = "0.0.0.0";
static char s_ap_ssid[33] = DEFAULT_AP_SSID;
static int s_dns_sock = -1;
static int s_retry_count = 0;

static wifi_ap_record_t s_scan_list[MAX_SCAN_APS];
static wifi_ap_record_t s_unique_aps[MAX_SCAN_APS];
static uint16_t s_scan_count = 0;

static wifi_profile_t s_profiles[MAX_SAVED_SSIDS];
static size_t s_profile_count = 0;

static cached_ap_t s_cached_aps[MAX_CACHED_SSIDS];
static size_t s_cached_ap_count = 0;

static void copy_str(char *dst, size_t dst_size, const char *src)
{
    if (dst_size == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t n = strnlen(src, dst_size - 1);
    memcpy(dst, src, n);
    dst[n] = '\0';
}

/* ---------- NVS Profiles & Scan Cache ---------- */

static void load_profiles_from_nvs(void)
{
    s_profile_count = 0;
    memset(s_profiles, 0, sizeof(s_profiles));

    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) return;

    size_t len = sizeof(s_profiles);
    if (nvs_get_blob(h, NVS_KEY_PROFILES, s_profiles, &len) == ESP_OK) {
        s_profile_count = len / sizeof(wifi_profile_t);
        if (s_profile_count > MAX_SAVED_SSIDS) s_profile_count = MAX_SAVED_SSIDS;
    }
    nvs_close(h);
}

static esp_err_t save_profiles_to_nvs(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;

    err = nvs_set_blob(h, NVS_KEY_PROFILES, s_profiles, s_profile_count * sizeof(wifi_profile_t));
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

static void upsert_profile_front(const char *ssid, const char *pass)
{
    if (!ssid || ssid[0] == '\0') return;

    int existing = -1;
    for (size_t i = 0; i < s_profile_count; i++) {
        if (strcmp(s_profiles[i].ssid, ssid) == 0) {
            existing = (int)i;
            break;
        }
    }

    wifi_profile_t entry = {0};
    copy_str(entry.ssid, sizeof(entry.ssid), ssid);
    copy_str(entry.pass, sizeof(entry.pass), pass ? pass : "");

    if (existing >= 0) {
        for (size_t i = (size_t)existing; i > 0; i--) {
            s_profiles[i] = s_profiles[i - 1];
        }
        s_profiles[0] = entry;
    } else {
        if (s_profile_count < MAX_SAVED_SSIDS) s_profile_count++;
        for (size_t i = s_profile_count - 1; i > 0; i--) {
            s_profiles[i] = s_profiles[i - 1];
        }
        s_profiles[0] = entry;
    }
    save_profiles_to_nvs();
}

static void delete_profiles_by_indices(const bool *remove_mask)
{
    size_t write_idx = 0;
    for (size_t i = 0; i < s_profile_count; i++) {
        if (!remove_mask[i]) {
            if (write_idx != i) s_profiles[write_idx] = s_profiles[i];
            write_idx++;
        }
    }
    memset(&s_profiles[write_idx], 0, (s_profile_count - write_idx) * sizeof(wifi_profile_t));
    s_profile_count = write_idx;
    save_profiles_to_nvs();
}

static void clear_all_profiles(void)
{
    s_profile_count = 0;
    memset(s_profiles, 0, sizeof(s_profiles));
    save_profiles_to_nvs();
}

static void load_scan_cache_from_nvs(void)
{
    s_cached_ap_count = 0;
    memset(s_cached_aps, 0, sizeof(s_cached_aps));

    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) return;

    size_t len = sizeof(s_cached_aps);
    if (nvs_get_blob(h, NVS_KEY_SCAN_CACHE, s_cached_aps, &len) == ESP_OK) {
        s_cached_ap_count = len / sizeof(cached_ap_t);
        if (s_cached_ap_count > MAX_CACHED_SSIDS) s_cached_ap_count = MAX_CACHED_SSIDS;
    }
    nvs_close(h);
}

static void save_scan_cache_before_sta(void)
{
    cached_ap_t tmp[MAX_CACHED_SSIDS] = {0};
    size_t count = 0;

    for (uint16_t i = 0; i < s_scan_count && count < MAX_CACHED_SSIDS; i++) {
        if (s_scan_list[i].ssid[0] == '\0') continue;
        bool dup = false;
        for (size_t j = 0; j < count; j++) {
            if (strcmp(tmp[j].ssid, (const char *)s_scan_list[i].ssid) == 0) {
                dup = true;
                break;
            }
        }
        if (dup) continue;
        copy_str(tmp[count].ssid, sizeof(tmp[count].ssid), (const char *)s_scan_list[i].ssid);
        tmp[count].rssi = s_scan_list[i].rssi;
        count++;
    }

    if (count == 0) return;

    memcpy(s_cached_aps, tmp, count * sizeof(cached_ap_t));
    s_cached_ap_count = count;

    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_blob(h, NVS_KEY_SCAN_CACHE, s_cached_aps, s_cached_ap_count * sizeof(cached_ap_t));
        nvs_commit(h);
        nvs_close(h);
    }
}

static void load_ap_ssid(void)
{
    copy_str(s_ap_ssid, sizeof(s_ap_ssid), DEFAULT_AP_SSID);
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) == ESP_OK) {
        char buf[33] = {0};
        size_t len = sizeof(buf);
        if (nvs_get_str(h, NVS_KEY_AP_SSID, buf, &len) == ESP_OK && buf[0] != '\0') {
            copy_str(s_ap_ssid, sizeof(s_ap_ssid), buf);
        }
        nvs_close(h);
    }
}

static esp_err_t save_ap_ssid(const char *ap_ssid)
{
    if (!ap_ssid || ap_ssid[0] == '\0') return ESP_ERR_INVALID_ARG;
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_str(h, NVS_KEY_AP_SSID, ap_ssid);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    if (err == ESP_OK) copy_str(s_ap_ssid, sizeof(s_ap_ssid), ap_ssid);
    return err;
}

/* ---------- Reset Button & Parsing Helpers ---------- */

static void init_reset_button(void)
{
    gpio_config_t io_conf = {
        .pin_bit_mask = (1ULL << BOOT_RESET_GPIO),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io_conf);
}

static bool reset_button_held(int *held_ms)
{
    if (gpio_get_level(BOOT_RESET_GPIO) == 0) {
        *held_ms += 200;
        if (*held_ms >= RESET_HOLD_MS) { *held_ms = 0; return true; }
    } else {
        *held_ms = 0;
    }
    return false;
}

static void url_decode(char *dst, const char *src, size_t dst_size)
{
    size_t di = 0;
    for (size_t si = 0; src[si] != '\0' && di + 1 < dst_size; si++) {
        if (src[si] == '+') dst[di++] = ' ';
        else if (src[si] == '%' && isxdigit((unsigned char)src[si + 1]) &&
                 isxdigit((unsigned char)src[si + 2])) {
            char hex[3] = { src[si + 1], src[si + 2], '\0' };
            dst[di++] = (char)strtol(hex, NULL, 16);
            si += 2;
        } else dst[di++] = src[si];
    }
    dst[di] = '\0';
}

static bool form_get_value(const char *body, const char *key, char *out, size_t out_size)
{
    size_t key_len = strlen(key);
    const char *p = body;
    while (p && *p) {
        const char *amp = strchr(p, '&');
        size_t seg_len = amp ? (size_t)(amp - p) : strlen(p);
        if (seg_len > key_len + 1 && strncmp(p, key, key_len) == 0 && p[key_len] == '=') {
            char raw[256];
            size_t val_len = seg_len - (key_len + 1);
            if (val_len >= sizeof(raw)) val_len = sizeof(raw) - 1;
            memcpy(raw, p + key_len + 1, val_len);
            raw[val_len] = '\0';
            url_decode(out, raw, out_size);
            return true;
        }
        p = amp ? amp + 1 : NULL;
    }
    return false;
}

static void str_append(char *dst, size_t dst_size, const char *src)
{
    size_t used = strlen(dst);
    if (used + 1 >= dst_size) return;
    copy_str(dst + used, dst_size - used, src);
}

static void html_escape_append(char *dst, size_t dst_size, const char *src)
{
    size_t len = strlen(dst);
    for (size_t i = 0; src[i] != '\0' && len + 8 < dst_size; i++) {
        const char *rep = NULL;
        switch (src[i]) {
            case '&':  rep = "&amp;"; break;
            case '<':  rep = "&lt;"; break;
            case '>':  rep = "&gt;"; break;
            case '"':  rep = "&quot;"; break;
            case '\'': rep = "&#39;"; break;
            default:   dst[len++] = src[i]; dst[len] = '\0'; continue;
        }
        size_t rlen = strlen(rep);
        if (len + rlen >= dst_size) break;
        memcpy(dst + len, rep, rlen);
        len += rlen;
        dst[len] = '\0';
    }
}

/* ---------- Captive DNS Server ---------- */

static void dns_server_task(void *arg)
{
    (void)arg;
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) { s_dns_running = false; s_dns_task = NULL; vTaskDelete(NULL); return; }
    s_dns_sock = sock;

    struct sockaddr_in addr = { .sin_family = AF_INET, .sin_port = htons(53), .sin_addr.s_addr = htonl(INADDR_ANY) };
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(sock); s_dns_sock = -1; s_dns_running = false; s_dns_task = NULL; vTaskDelete(NULL); return;
    }

    struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    uint8_t buf[512];
    while (s_dns_running) {
        struct sockaddr_in client;
        socklen_t client_len = sizeof(client);
        int len = recvfrom(sock, buf, sizeof(buf) - 16, 0, (struct sockaddr *)&client, &client_len);
        if (!s_dns_running || len < 12) continue;

        buf[2] = 0x81; buf[3] = 0x80; buf[6] = 0x00; buf[7] = 0x01;
        int q_end = 12;
        while (q_end < len && buf[q_end] != 0) q_end += buf[q_end] + 1;
        q_end += 5;
        if (q_end + 16 > (int)sizeof(buf)) continue;

        uint8_t *ans = buf + q_end;
        ans[0] = 0xC0; ans[1] = 0x0C; ans[2] = 0x00; ans[3] = 0x01;
        ans[4] = 0x00; ans[5] = 0x01; ans[6] = 0x00; ans[7] = 0x00;
        ans[8] = 0x00; ans[9] = 0x3C; ans[10] = 0x00; ans[11] = 0x04;
        ans[12] = 192; ans[13] = 168; ans[14] = 4; ans[15] = 1;
        sendto(sock, buf, (size_t)(q_end + 16), 0, (struct sockaddr *)&client, client_len);
    }

    close(sock); s_dns_sock = -1; s_dns_task = NULL; vTaskDelete(NULL);
}

static void start_dns_server(void)
{
    if (s_dns_running) return;
    s_dns_running = true;
    xTaskCreate(dns_server_task, "dns_captive", 4096, NULL, 5, &s_dns_task);
}

static void stop_dns_server(void)
{
    s_dns_running = false;
    if (s_dns_sock >= 0) shutdown(s_dns_sock, SHUT_RDWR);
    while (s_dns_task != NULL) vTaskDelay(pdMS_TO_TICKS(50));
}

/* ---------- Wi-Fi Events ---------- */

static void wifi_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
    (void)arg;
    if (event_base == WIFI_EVENT) {
        if (event_id == WIFI_EVENT_STA_START && s_sta_active) {
            esp_wifi_connect();
        } else if (event_id == WIFI_EVENT_STA_DISCONNECTED) {
            s_sta_connected = false;
            xEventGroupClearBits(s_wifi_events, WIFI_CONNECTED_BIT);
            if (s_sta_active) {
                if (s_retry_count < STA_MAX_RETRY) {
                    s_retry_count++;
                    esp_wifi_connect();
                } else {
                    xEventGroupSetBits(s_wifi_events, WIFI_FAIL_BIT);
                }
            }
        }
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)event_data;
        snprintf(s_sta_ip, sizeof(s_sta_ip), IPSTR, IP2STR(&ev->ip_info.ip));
        s_sta_connected = true;
        s_retry_count = 0;
        xEventGroupSetBits(s_wifi_events, WIFI_CONNECTED_BIT);
    }
}

/* ---------- HTTP Handlers ---------- */

static esp_err_t captive_redirect_handler(httpd_req_t *req)
{
    if (s_sta_connected) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Not found in STA mode");
        return ESP_OK;
    }
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
    httpd_resp_send(req, "Redirecting...", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

static esp_err_t welcome_get_handler(httpd_req_t *req)
{
    const char *ip = s_sta_connected ? s_sta_ip : "192.168.4.1";
    char html[2304];
    snprintf(html, sizeof(html),
             "<!DOCTYPE html><html><head><meta name='viewport' content='width=device-width,initial-scale=1'>"
             "<title>ESP32-P4 Control Panel</title>"
             "<style>body{font-family:sans-serif;max-width:560px;margin:2rem auto;padding:0 1rem}"
             ".card{display:block;border:1px solid #ccc;border-radius:8px;padding:1rem;margin:1rem 0;"
             "text-decoration:none;color:#111}.card:hover{background:#f5f5f5}</style></head><body>"
             "<h2>ESP32-P4 Control Panel</h2><p>IP: %s &middot; RTSP: %s (%ux%u@%u)</p>"
             "<a class='card' href='/rtsp'><strong>1) RTSP Server &amp; Preview</strong><br>"
             "<small>Select resolution/FPS, start/stop RTSP, view live preview</small></a>"
             "<a class='card' href='/wifi'><strong>2) Manage Wi-Fi Networks</strong><br>"
             "<small>Save/delete multiple SSIDs, cached scan list, AP name</small></a>"
             "<a class='card' href='/ota'><strong>3) OTA Firmware Update</strong><br>"
             "<small>Upload .bin over Wi-Fi or Ethernet</small></a></body></html>",
             ip, rtsp_server_is_running() ? "Running" : "Stopped",
             rtsp_server_get_width(), rtsp_server_get_height(), rtsp_server_get_fps());
    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, html, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

static esp_err_t rtsp_get_handler(httpd_req_t *req)
{
    const char *ip = s_sta_connected ? s_sta_ip : "192.168.4.1";
    bool running = rtsp_server_is_running();
    uint16_t w = rtsp_server_get_width();
    uint16_t h = rtsp_server_get_height();
    uint8_t fps = rtsp_server_get_fps();

    const size_t html_cap = 6144;
    char *html = calloc(1, html_cap);
    if (!html) { httpd_resp_send_500(req); return ESP_FAIL; }

    snprintf(html, html_cap,
             "<!DOCTYPE html><html><head><meta name='viewport' content='width=device-width,initial-scale=1'>"
             "<title>RTSP Server</title>"
             "<style>body{font-family:sans-serif;max-width:640px;margin:2rem auto;padding:0 1rem}"
             "select,button{padding:.65rem;margin:.35rem 0;box-sizing:border-box}"
             "canvas,img{width:100%%;max-height:340px;background:#111;border-radius:8px;display:block}"
             ".row{display:flex;gap:.5rem}.row>*{flex:1}</style></head><body>"
             "<h2>RTSP Server (HW H.264)</h2>"
             "<p>Status: <strong>%s</strong> &middot; URL: <code>rtsp://%s:%u/stream</code></p>"
             "<form method='POST' action='/rtsp/start'><div class='row'>"
             "<select name='res'>"
             "<option value='1280x720'%s>1280x720 (720p)</option>"
             "<option value='1920x1080'%s>1920x1080 (1080p)</option>"
             "<option value='640x480'%s>640x480 (VGA)</option>"
             "</select>"
             "<select name='fps'>"
             "<option value='15'%s>15 FPS</option>"
             "<option value='20'%s>20 FPS</option>"
             "<option value='30'%s>30 FPS</option>"
             "</select></div>"
             "<button type='submit'>%s</button></form>"
             "%s"
             "<h3>Embedded Visualization Screen</h3>"
             "<img id='snap' alt='Snapshot preview' style='display:none'>"
             "<canvas id='hud' width='640' height='360'></canvas>"
             "<script>"
             "const c=document.getElementById('hud'),ctx=c.getContext('2d'),img=document.getElementById('snap');"
             "const running=%s,resLabel='%ux%u@%ufps',url='rtsp://%s:%u/stream';"
             "let frame=0;"
             "function drawHud(msg){ctx.fillStyle='#111';ctx.fillRect(0,0,c.width,c.height);"
             "ctx.fillStyle='#e5e7eb';ctx.font='18px monospace';ctx.fillText(msg,24,48);"
             "ctx.fillStyle='#9ca3af';ctx.font='14px monospace';ctx.fillText(url,24,80);"
             "ctx.fillText('Browser <video> cannot open raw RTSP/UDP directly; use ffplay/VLC.',24,330)}"
             "async function poll(){frame++;"
             "try{const r=await fetch('/snapshot?t='+Date.now(),{cache:'no-store'});"
             "if(r.ok){const b=await r.blob();img.src=URL.createObjectURL(b);img.style.display='block';c.style.display='none';return;}}"
             "catch(e){}"
             "drawHud((running?'STREAMING ':'IDLE ')+resLabel+' #'+frame)}"
             "setInterval(poll,1000);poll();"
             "</script>"
             "<p><a href='/'>&larr; Back to Main Menu</a></p></body></html>",
             running ? "Running" : "Stopped", ip, rtsp_server_get_port(),
             (w == 1280 && h == 720) ? " selected" : "",
             (w == 1920 && h == 1080) ? " selected" : "",
             (w == 640 && h == 480) ? " selected" : "",
             fps == 15 ? " selected" : "", fps == 20 ? " selected" : "", fps == 30 ? " selected" : "",
             running ? "Apply & Restart RTSP" : "Start RTSP Server",
             running ? "<form method='POST' action='/rtsp/stop'><button type='submit'>Stop RTSP Server</button></form>" : "",
             running ? "true" : "false", w, h, fps, ip, rtsp_server_get_port());

    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, html, HTTPD_RESP_USE_STRLEN);
    free(html);
    return ESP_OK;
}

static esp_err_t snapshot_get_handler(httpd_req_t *req)
{
    uint8_t *jpg = NULL;
    size_t len = rtsp_server_copy_latest_jpeg(&jpg);
    if (!jpg || len == 0) {
        free(jpg);
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "No JPEG frame available");
        return ESP_OK;
    }
    httpd_resp_set_type(req, "image/jpeg");
    httpd_resp_send(req, (const char *)jpg, len);
    free(jpg);
    return ESP_OK;
}

static esp_err_t rtsp_start_post_handler(httpd_req_t *req)
{
    char buf[160] = {0};
    int total = req->content_len, received = 0;
    while (received < total && received < (int)sizeof(buf) - 1) {
        int r = httpd_req_recv(req, buf + received, (size_t)((int)sizeof(buf) - 1 - received));
        if (r <= 0) break;
        received += r;
    }
    buf[received] = '\0';

    char res_str[24] = "1280x720";
    char fps_str[8] = "20";
    form_get_value(buf, "res", res_str, sizeof(res_str));
    form_get_value(buf, "fps", fps_str, sizeof(fps_str));

    uint16_t w = 1280, h = 720;
    if (strcmp(res_str, "1920x1080") == 0) { w = 1920; h = 1080; }
    else if (strcmp(res_str, "640x480") == 0) { w = 640; h = 480; }

    int fps = atoi(fps_str);
    if (fps < 5 || fps > 30) fps = 20;

    rtsp_server_stop();
    rtsp_server_config_t cfg = {
        .rtsp_port = 8554,
        .width = w,
        .height = h,
        .fps = (uint8_t)fps,
        .bitrate_bps = (w >= 1920) ? 3000000 : 2000000,
        .bind_ip = s_sta_connected ? s_sta_ip : "192.168.4.1",
    };
    rtsp_server_start(&cfg);

    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "/rtsp");
    httpd_resp_send(req, "OK", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

static esp_err_t rtsp_stop_post_handler(httpd_req_t *req)
{
    rtsp_server_stop();
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "/rtsp");
    httpd_resp_send(req, "Stopped", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

static esp_err_t wifi_get_handler(httpd_req_t *req)
{
    const size_t html_cap = 28672;
    char *html = calloc(1, html_cap);
    if (!html) { httpd_resp_send_500(req); return ESP_FAIL; }

    str_append(html, html_cap,
               "<!DOCTYPE html><html><head><meta name='viewport' content='width=device-width,initial-scale=1'>"
               "<title>Manage Wi-Fi</title>"
               "<style>body{font-family:sans-serif;max-width:560px;margin:2rem auto;padding:0 1rem}"
               "select,input,button{width:100%;padding:.65rem;margin:.35rem 0;box-sizing:border-box}"
               ".sec{border:1px solid #ddd;border-radius:8px;padding:1rem;margin:1rem 0}"
               ".item{display:flex;align-items:center;gap:.5rem;margin:.35rem 0}"
               ".item input{width:auto;margin:0}.danger{background:#b91c1c;color:#fff;border:0}</style></head><body>"
               "<h2>Manage Wi-Fi Networks</h2><div class='sec'><h3>Saved SSIDs (Passwords Hidden)</h3>");
    if (s_profile_count > 0) {
        str_append(html, html_cap, "<form method='POST' action='/wifi/delete'>");
        for (size_t i = 0; i < s_profile_count; i++) {
            char line[128];
            snprintf(line, sizeof(line), "<label class='item'><input type='checkbox' name='del' value='%zu'>", i);
            str_append(html, html_cap, line);
            html_escape_append(html, html_cap, s_profiles[i].ssid);
            str_append(html, html_cap, "</label>");
        }
        str_append(html, html_cap,
                   "<button type='submit' class='danger'>Delete Selected SSIDs</button></form>"
                   "<form method='POST' action='/clear'>"
                   "<button type='submit' class='danger'>Erase All &amp; Restart Cycle</button></form>");
    } else {
        str_append(html, html_cap, "<p>No SSIDs saved yet.</p>");
    }

    str_append(html, html_cap, "</div><div class='sec'><h3>AP Name</h3><form method='POST' action='/ap_name'>"
               "<input name='ap_ssid' maxlength='32' value='");
    html_escape_append(html, html_cap, s_ap_ssid);
    str_append(html, html_cap, "'><button type='submit'>Save AP Name</button></form></div>"
               "<div class='sec'><h3>Add / Save SSID</h3><form method='POST' action='/save'><select name='ssid'>");

    if (s_scan_count > 0) {
        uint16_t unique_count = 0;
        for (uint16_t i = 0; i < s_scan_count && unique_count < MAX_SCAN_APS; i++) {
            if (s_scan_list[i].ssid[0] == '\0') continue;
            bool dup = false;
            for (uint16_t j = 0; j < unique_count; j++) {
                if (strcmp((const char *)s_unique_aps[j].ssid, (const char *)s_scan_list[i].ssid) == 0) {
                    dup = true; break;
                }
            }
            if (dup) continue;
            s_unique_aps[unique_count++] = s_scan_list[i];
            char b[33] = {0};
            memcpy(b, s_scan_list[i].ssid, sizeof(s_scan_list[i].ssid));
            str_append(html, html_cap, "<option value='");
            html_escape_append(html, html_cap, b);
            str_append(html, html_cap, "'>");
            html_escape_append(html, html_cap, b);
            char r[48];
            snprintf(r, sizeof(r), " (%d dBm, live)</option>", s_scan_list[i].rssi);
            str_append(html, html_cap, r);
        }
    } else {
        for (size_t i = 0; i < s_cached_ap_count; i++) {
            str_append(html, html_cap, "<option value='");
            html_escape_append(html, html_cap, s_cached_aps[i].ssid);
            str_append(html, html_cap, "'>");
            html_escape_append(html, html_cap, s_cached_aps[i].ssid);
            char r[48];
            snprintf(r, sizeof(r), " (%d dBm, cached)</option>", s_cached_aps[i].rssi);
            str_append(html, html_cap, r);
        }
    }

    str_append(html, html_cap,
               "</select><input name='ssid_custom' placeholder='Manual SSID (optional)'>"
               "<input type='password' name='pass' placeholder='Wi-Fi password'>"
               "<button type='submit'>Save &amp; Connect</button></form></div>"
               "<p><a href='/'>&larr; Back to Main Menu</a></p></body></html>");

    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, html, HTTPD_RESP_USE_STRLEN);
    free(html);
    return ESP_OK;
}

static esp_err_t ota_get_handler(httpd_req_t *req)
{
    ota_status_t st = {0};
    ota_manager_get_status(&st);

    char html[1792];
    snprintf(html, sizeof(html),
             "<!DOCTYPE html><html><head><meta name='viewport' content='width=device-width,initial-scale=1'>"
             "<title>OTA Update</title>"
             "<style>body{font-family:sans-serif;max-width:520px;margin:2rem auto;padding:0 1rem}"
             "button{width:100%%;padding:.75rem;margin:.5rem 0}</style></head><body>"
             "<h2>OTA Firmware Update (Wi-Fi / Ethernet)</h2>"
             "<p>Active slot: <strong>%s</strong> &middot; Last written: %u bytes</p>"
             "<input type='file' id='bin' accept='.bin'>"
             "<button id='btn' onclick='upload()'>Upload &amp; Flash</button>"
             "<p id='msg'></p>"
             "<script>async function upload(){"
             "const f=document.getElementById('bin').files[0];"
             "if(!f){msg.textContent='Select a .bin file first.';return;}"
             "btn.disabled=true;msg.textContent='Uploading...';"
             "const r=await fetch('/ota/upload',{method:'POST',body:f});"
             "msg.textContent=await r.text();btn.disabled=false;}</script>"
             "<p><a href='/'>&larr; Back to Main Menu</a></p></body></html>",
             st.running_partition, (unsigned)st.bytes_written);
    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, html, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

static void deferred_apply_cb(void *arg) { (void)arg; s_apply_pending = true; }

static esp_err_t wifi_delete_post_handler(httpd_req_t *req)
{
    char buf[512] = {0};
    int total = req->content_len, received = 0;
    while (received < total && received < (int)sizeof(buf) - 1) {
        int r = httpd_req_recv(req, buf + received, (size_t)((int)sizeof(buf) - 1 - received));
        if (r <= 0) break;
        received += r;
    }
    buf[received] = '\0';

    bool mask[MAX_SAVED_SSIDS] = {false};
    const char *p = buf;
    while (p && *p) {
        const char *amp = strchr(p, '&');
        size_t seg_len = amp ? (size_t)(amp - p) : strlen(p);
        if (seg_len > 4 && strncmp(p, "del=", 4) == 0) {
            int idx = atoi(p + 4);
            if (idx >= 0 && idx < (int)s_profile_count) mask[idx] = true;
        }
        p = amp ? amp + 1 : NULL;
    }
    delete_profiles_by_indices(mask);
    if (s_profile_count == 0) s_clear_pending = true;

    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "/wifi");
    httpd_resp_send(req, "Deleted", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

static esp_err_t ap_name_post_handler(httpd_req_t *req)
{
    char buf[160] = {0};
    int total = req->content_len, received = 0;
    while (received < total && received < (int)sizeof(buf) - 1) {
        int r = httpd_req_recv(req, buf + received, (size_t)((int)sizeof(buf) - 1 - received));
        if (r <= 0) break;
        received += r;
    }
    buf[received] = '\0';

    char new_ap[33] = {0};
    if (form_get_value(buf, "ap_ssid", new_ap, sizeof(new_ap)) && new_ap[0] != '\0') {
        save_ap_ssid(new_ap);
    }
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "/wifi");
    httpd_resp_send(req, "Saved", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

static esp_err_t save_post_handler(httpd_req_t *req)
{
    char buf[512] = {0};
    int total = req->content_len, received = 0;
    while (received < total && received < (int)sizeof(buf) - 1) {
        int r = httpd_req_recv(req, buf + received, (size_t)((int)sizeof(buf) - 1 - received));
        if (r <= 0) break;
        received += r;
    }
    buf[received] = '\0';

    char ssid_sel[65] = {0}, ssid_custom[65] = {0}, pass[65] = {0};
    form_get_value(buf, "ssid", ssid_sel, sizeof(ssid_sel));
    form_get_value(buf, "ssid_custom", ssid_custom, sizeof(ssid_custom));
    form_get_value(buf, "pass", pass, sizeof(pass));

    const char *final_ssid = (ssid_custom[0] != '\0') ? ssid_custom : ssid_sel;
    if (final_ssid[0] == '\0') {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "SSID required");
        return ESP_FAIL;
    }
    upsert_profile_front(final_ssid, pass);
    memset(pass, 0, sizeof(pass));

    httpd_resp_send(req, "<!DOCTYPE html><html><body><h3>Saved. Switching to STA...</h3></body></html>", HTTPD_RESP_USE_STRLEN);
    if (!s_apply_timer) {
        esp_timer_create_args_t args = { .callback = deferred_apply_cb, .name = "apply_wifi" };
        if (esp_timer_create(&args, &s_apply_timer) != ESP_OK) { s_apply_pending = true; return ESP_OK; }
    }
    esp_timer_stop(s_apply_timer);
    esp_timer_start_once(s_apply_timer, 1500000);
    return ESP_OK;
}

static esp_err_t clear_post_handler(httpd_req_t *req)
{
    clear_all_profiles();
    s_clear_pending = true;
    httpd_resp_send(req, "<!DOCTYPE html><html><body><h3>Cleared. Reopening portal...</h3></body></html>", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

static void start_http_server(void)
{
    if (s_httpd) return;
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.stack_size = 12288;
    cfg.max_uri_handlers = 22;
    cfg.lru_purge_enable = true;

    if (httpd_start(&s_httpd, &cfg) != ESP_OK) return;

    httpd_uri_t routes[] = {
        { .uri = "/",            .method = HTTP_GET,  .handler = welcome_get_handler },
        { .uri = "/rtsp",        .method = HTTP_GET,  .handler = rtsp_get_handler },
        { .uri = "/snapshot",    .method = HTTP_GET,  .handler = snapshot_get_handler },
        { .uri = "/rtsp/start",  .method = HTTP_POST, .handler = rtsp_start_post_handler },
        { .uri = "/rtsp/stop",   .method = HTTP_POST, .handler = rtsp_stop_post_handler },
        { .uri = "/wifi",        .method = HTTP_GET,  .handler = wifi_get_handler },
        { .uri = "/wifi/delete", .method = HTTP_POST, .handler = wifi_delete_post_handler },
        { .uri = "/ap_name",     .method = HTTP_POST, .handler = ap_name_post_handler },
        { .uri = "/save",        .method = HTTP_POST, .handler = save_post_handler },
        { .uri = "/clear",       .method = HTTP_POST, .handler = clear_post_handler },
        { .uri = "/ota",         .method = HTTP_GET,  .handler = ota_get_handler },
        { .uri = "/ota/upload",  .method = HTTP_POST, .handler = ota_upload_post_handler },
    };
    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); i++) {
        httpd_register_uri_handler(s_httpd, &routes[i]);
    }

    const char *probes[] = { "/generate_204", "/hotspot-detect.html", "/library/test/success.html", "/fwlink", "/ncsi.txt", "/connecttest.txt" };
    for (size_t i = 0; i < sizeof(probes) / sizeof(probes[0]); i++) {
        httpd_uri_t u = { .uri = probes[i], .method = HTTP_GET, .handler = captive_redirect_handler };
        httpd_register_uri_handler(s_httpd, &u);
    }
}

static void stop_http_server(void)
{
    rtsp_server_stop();
    if (s_httpd) { httpd_stop(s_httpd); s_httpd = NULL; }
}

static void scan_networks(void)
{
    wifi_scan_config_t scan_cfg = {
        .show_hidden = true,
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
        .scan_time.active = { .min = 120, .max = 300 },
    };
    s_sta_active = false;
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    esp_wifi_disconnect();

    s_scan_count = MAX_SCAN_APS;
    memset(s_scan_list, 0, sizeof(s_scan_list));
    if (esp_wifi_scan_start(&scan_cfg, true) == ESP_OK) {
        esp_wifi_scan_get_ap_records(&s_scan_count, s_scan_list);
    }
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
}

static void enter_portal_mode(void)
{
    load_ap_ssid();
    s_sta_active = false;
    s_sta_connected = false;
    copy_str(s_sta_ip, sizeof(s_sta_ip), "0.0.0.0");
    s_apply_pending = false;
    s_clear_pending = false;

    esp_wifi_stop();
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));

    wifi_config_t ap_cfg = {0};
    copy_str((char *)ap_cfg.ap.ssid, sizeof(ap_cfg.ap.ssid), s_ap_ssid);
    ap_cfg.ap.ssid_len = (uint8_t)strlen(s_ap_ssid);
    ap_cfg.ap.channel = AP_CHANNEL;
    ap_cfg.ap.max_connection = AP_MAX_CONN;
    ap_cfg.ap.authmode = (strlen(AP_PASS) >= 8) ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    if (ap_cfg.ap.authmode == WIFI_AUTH_WPA2_PSK) {
        copy_str((char *)ap_cfg.ap.password, sizeof(ap_cfg.ap.password), AP_PASS);
    }

    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_cfg));
    ESP_ERROR_CHECK(esp_wifi_start());

    scan_networks();
    start_dns_server();
    start_http_server();
}

static bool try_sta_connect(const char *ssid, const char *pass)
{
    save_scan_cache_before_sta();
    stop_dns_server();
    stop_http_server();

    s_retry_count = 0;
    s_sta_active = true;
    s_sta_connected = false;
    copy_str(s_sta_ip, sizeof(s_sta_ip), "0.0.0.0");
    xEventGroupClearBits(s_wifi_events, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT);

    esp_wifi_stop();
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));

    wifi_config_t sta_cfg = {0};
    copy_str((char *)sta_cfg.sta.ssid, sizeof(sta_cfg.sta.ssid), ssid);
    copy_str((char *)sta_cfg.sta.password, sizeof(sta_cfg.sta.password), pass);
    sta_cfg.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    sta_cfg.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    sta_cfg.sta.threshold.authmode = (pass && pass[0] != '\0') ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;

    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta_cfg));
    ESP_ERROR_CHECK(esp_wifi_start());

    EventBits_t bits = xEventGroupWaitBits(
        s_wifi_events, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT, pdFALSE, pdFALSE,
        pdMS_TO_TICKS(STA_CONNECT_TIMEOUT_MS));

    bool ok = (bits & WIFI_CONNECTED_BIT) != 0;
    if (!ok) {
        s_sta_active = false;
        s_sta_connected = false;
        esp_wifi_disconnect();
    }
    return ok;
}

void app_main(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    ota_manager_init();
    load_ap_ssid();
    load_profiles_from_nvs();
    load_scan_cache_from_nvs();
    init_reset_button();
    s_wifi_events = xEventGroupCreate();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    s_sta_netif = esp_netif_create_default_wifi_sta();
    s_ap_netif = esp_netif_create_default_wifi_ap();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, NULL));

    app_state_t state = (s_profile_count > 0) ? STATE_TRY_STA : STATE_PORTAL;

    while (true) {
        if (state == STATE_TRY_STA) {
            bool connected = false;
            for (size_t i = 0; i < s_profile_count; i++) {
                ESP_LOGI(TAG, "Trying saved SSID %zu/%zu: %s", i + 1, s_profile_count, s_profiles[i].ssid);
                if (try_sta_connect(s_profiles[i].ssid, s_profiles[i].pass)) {
                    connected = true;
                    break;
                }
            }

            if (connected) {
                ESP_LOGI(TAG, "Connected (IP %s)", s_sta_ip);
                start_http_server();

                int held_ms = 0;
                while (true) {
                    if (s_clear_pending) {
                        stop_http_server();
                        s_sta_active = false;
                        s_sta_connected = false;
                        esp_wifi_disconnect();
                        state = STATE_PORTAL;
                        break;
                    }
                    EventBits_t bits = xEventGroupWaitBits(s_wifi_events, WIFI_FAIL_BIT, pdTRUE, pdFALSE, pdMS_TO_TICKS(200));
                    if (bits & WIFI_FAIL_BIT) {
                        stop_http_server();
                        s_sta_active = false;
                        s_sta_connected = false;
                        state = STATE_PORTAL;
                        break;
                    }
                    if (reset_button_held(&held_ms)) {
                        stop_http_server();
                        s_sta_active = false;
                        s_sta_connected = false;
                        esp_wifi_disconnect();
                        clear_all_profiles();
                        state = STATE_PORTAL;
                        break;
                    }
                }
            } else {
                state = STATE_PORTAL;
            }
        } else {
            enter_portal_mode();
            while (!s_apply_pending && !s_clear_pending) {
                vTaskDelay(pdMS_TO_TICKS(200));
            }
            state = (s_clear_pending || s_profile_count == 0) ? STATE_PORTAL : STATE_TRY_STA;
        }
    }
}