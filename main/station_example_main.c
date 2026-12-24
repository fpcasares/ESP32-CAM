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

static const char *TAG = "p4_captive_wifi";

#define NVS_NAMESPACE          "wifi_cfg"
#define NVS_KEY_SSID           "ssid"
#define NVS_KEY_PASS           "pass"
#define NVS_KEY_AP_SSID        "ap_ssid"

#define DEFAULT_AP_SSID        "ESP32-P4-Setup"
#define AP_PASS                "" /* Open AP for captive portal; set >=8 chars for WPA2 */
#define AP_CHANNEL             6
#define AP_MAX_CONN            4

#define BOOT_RESET_GPIO        GPIO_NUM_0 /* Active-low button (BOOT / IO0) */
#define RESET_HOLD_MS          3000       /* Hold 3s to clear NVS and reopen portal */

#define STA_MAX_RETRY          5
#define STA_CONNECT_TIMEOUT_MS 20000
#define MAX_SCAN_APS           64

#define WIFI_CONNECTED_BIT     BIT0
#define WIFI_FAIL_BIT          BIT1

typedef enum {
    STATE_TRY_STA = 0,
    STATE_PORTAL,
} app_state_t;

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

/* ---------- Safe string / NVS helpers ---------- */

static void copy_str(char *dst, size_t dst_size, const char *src)
{
    if (dst_size == 0) {
        return;
    }
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t n = strlen(src);
    if (n >= dst_size) {
        n = dst_size - 1;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static esp_err_t load_credentials(char *ssid, size_t ssid_len, char *pass, size_t pass_len)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle);
    if (err != ESP_OK) {
        return err;
    }

    size_t s_len = ssid_len;
    size_t p_len = pass_len;
    err = nvs_get_str(handle, NVS_KEY_SSID, ssid, &s_len);
    if (err == ESP_OK) {
        esp_err_t p_err = nvs_get_str(handle, NVS_KEY_PASS, pass, &p_len);
        if (p_err == ESP_ERR_NVS_NOT_FOUND) {
            pass[0] = '\0';
        } else if (p_err != ESP_OK) {
            err = p_err;
        }
    }
    nvs_close(handle);
    return (err == ESP_OK && ssid[0] != '\0') ? ESP_OK : ESP_ERR_NOT_FOUND;
}

static esp_err_t save_credentials(const char *ssid, const char *pass)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_str(handle, NVS_KEY_SSID, ssid);
    if (err == ESP_OK) {
        err = nvs_set_str(handle, NVS_KEY_PASS, pass ? pass : "");
    }
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

static void clear_credentials(void)
{
    nvs_handle_t handle;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle) == ESP_OK) {
        nvs_erase_key(handle, NVS_KEY_SSID);
        nvs_erase_key(handle, NVS_KEY_PASS);
        nvs_commit(handle);
        nvs_close(handle);
    }
}

static void load_ap_ssid(void)
{
    copy_str(s_ap_ssid, sizeof(s_ap_ssid), DEFAULT_AP_SSID);
    nvs_handle_t handle;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle) == ESP_OK) {
        char buf[33] = {0};
        size_t len = sizeof(buf);
        if (nvs_get_str(handle, NVS_KEY_AP_SSID, buf, &len) == ESP_OK && buf[0] != '\0') {
            copy_str(s_ap_ssid, sizeof(s_ap_ssid), buf);
        }
        nvs_close(handle);
    }
}

static esp_err_t save_ap_ssid(const char *ap_ssid)
{
    if (!ap_ssid || ap_ssid[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_str(handle, NVS_KEY_AP_SSID, ap_ssid);
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    if (err == ESP_OK) {
        copy_str(s_ap_ssid, sizeof(s_ap_ssid), ap_ssid);
    }
    return err;
}

/* ---------- GPIO Reset Button ---------- */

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
        if (*held_ms >= RESET_HOLD_MS) {
            *held_ms = 0;
            return true;
        }
    } else {
        *held_ms = 0;
    }
    return false;
}

/* ---------- URL / HTML helpers ---------- */

static void url_decode(char *dst, const char *src, size_t dst_size)
{
    size_t di = 0;
    for (size_t si = 0; src[si] != '\0' && di + 1 < dst_size; si++) {
        if (src[si] == '+') {
            dst[di++] = ' ';
        } else if (src[si] == '%' && isxdigit((unsigned char)src[si + 1]) &&
                   isxdigit((unsigned char)src[si + 2])) {
            char hex[3] = { src[si + 1], src[si + 2], '\0' };
            dst[di++] = (char)strtol(hex, NULL, 16);
            si += 2;
        } else {
            dst[di++] = src[si];
        }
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
            if (val_len >= sizeof(raw)) {
                val_len = sizeof(raw) - 1;
            }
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
    if (used + 1 >= dst_size) {
        return;
    }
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
        if (len + rlen >= dst_size) {
            break;
        }
        memcpy(dst + len, rep, rlen);
        len += rlen;
        dst[len] = '\0';
    }
}

/* ---------- Captive DNS Server (UDP 53 -> 192.168.4.1) ---------- */

static void dns_server_task(void *arg)
{
    (void)arg;
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGE(TAG, "DNS socket failed");
        s_dns_running = false;
        s_dns_task = NULL;
        vTaskDelete(NULL);
        return;
    }
    s_dns_sock = sock;

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(53),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        ESP_LOGE(TAG, "DNS bind failed");
        close(sock);
        s_dns_sock = -1;
        s_dns_running = false;
        s_dns_task = NULL;
        vTaskDelete(NULL);
        return;
    }

    struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    uint8_t buf[512];
    while (s_dns_running) {
        struct sockaddr_in client;
        socklen_t client_len = sizeof(client);
        int len = recvfrom(sock, buf, sizeof(buf) - 16, 0,
                           (struct sockaddr *)&client, &client_len);
        if (!s_dns_running || len < 12) {
            continue;
        }

        buf[2] = 0x81;
        buf[3] = 0x80;
        buf[6] = 0x00;
        buf[7] = 0x01;

        int q_end = 12;
        while (q_end < len && buf[q_end] != 0) {
            q_end += buf[q_end] + 1;
        }
        q_end += 5;
        if (q_end + 16 > (int)sizeof(buf)) {
            continue;
        }

        uint8_t *ans = buf + q_end;
        ans[0] = 0xC0; ans[1] = 0x0C;
        ans[2] = 0x00; ans[3] = 0x01;
        ans[4] = 0x00; ans[5] = 0x01;
        ans[6] = 0x00; ans[7] = 0x00; ans[8] = 0x00; ans[9] = 0x3C;
        ans[10] = 0x00; ans[11] = 0x04;
        ans[12] = 192; ans[13] = 168; ans[14] = 4; ans[15] = 1;

        sendto(sock, buf, (size_t)(q_end + 16), 0, (struct sockaddr *)&client, client_len);
    }

    if (s_dns_sock >= 0) {
        close(s_dns_sock);
        s_dns_sock = -1;
    }
    s_dns_task = NULL;
    vTaskDelete(NULL);
}

static void start_dns_server(void)
{
    if (s_dns_running) {
        return;
    }
    s_dns_running = true;
    xTaskCreate(dns_server_task, "dns_captive", 4096, NULL, 5, &s_dns_task);
}

static void stop_dns_server(void)
{
    s_dns_running = false;
    if (s_dns_sock >= 0) {
        shutdown(s_dns_sock, SHUT_RDWR);
    }
    while (s_dns_task != NULL) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

/* ---------- Wi-Fi Event Handler ---------- */

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    (void)arg;
    if (event_base == WIFI_EVENT) {
        switch (event_id) {
            case WIFI_EVENT_STA_START:
                if (s_sta_active) {
                    esp_wifi_connect();
                }
                break;
            case WIFI_EVENT_STA_DISCONNECTED:
                s_sta_connected = false;
                xEventGroupClearBits(s_wifi_events, WIFI_CONNECTED_BIT);
                if (!s_sta_active) {
                    break;
                }
                if (s_retry_count < STA_MAX_RETRY) {
                    s_retry_count++;
                    ESP_LOGW(TAG, "STA retry %d/%d", s_retry_count, STA_MAX_RETRY);
                    esp_wifi_connect();
                } else {
                    xEventGroupSetBits(s_wifi_events, WIFI_FAIL_BIT);
                }
                break;
            case WIFI_EVENT_AP_STACONNECTED: {
                wifi_event_ap_staconnected_t *ev = (wifi_event_ap_staconnected_t *)event_data;
                ESP_LOGI(TAG, "Client joined AP, AID=%d", ev->aid);
                break;
            }
            default:
                break;
        }
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)event_data;
        snprintf(s_sta_ip, sizeof(s_sta_ip), IPSTR, IP2STR(&ev->ip_info.ip));
        s_sta_connected = true;
        ESP_LOGI(TAG, "Got IP: %s", s_sta_ip);
        s_retry_count = 0;
        xEventGroupSetBits(s_wifi_events, WIFI_CONNECTED_BIT);
    }
}

/* ---------- Multi-Page HTML Web Server ---------- */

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

/* GET / -> welcome.html */
static esp_err_t welcome_get_handler(httpd_req_t *req)
{
    char status_line[180];
    if (s_sta_connected) {
        snprintf(status_line, sizeof(status_line),
                 "Mode: Station (STA) &middot; IP: %s", s_sta_ip);
    } else {
        snprintf(status_line, sizeof(status_line),
                 "Mode: AP Portal (%s) &middot; IP: 192.168.4.1", s_ap_ssid);
    }

    const size_t html_cap = 2048;
    char *html = calloc(1, html_cap);
    if (!html) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    snprintf(html, html_cap,
             "<!DOCTYPE html><html><head><meta name='viewport' content='width=device-width,initial-scale=1'>"
             "<title>ESP32-P4 Welcome</title>"
             "<style>body{font-family:sans-serif;max-width:480px;margin:2rem auto;padding:0 1rem}"
             ".card{display:block;border:1px solid #ccc;border-radius:8px;padding:1rem;margin:1rem 0;"
             "text-decoration:none;color:#111}"
             ".card:hover{background:#f5f5f5}.meta{color:#555;font-size:.9rem}</style></head><body>"
             "<h2>ESP32-P4 Control Panel</h2><p class='meta'>%s</p>"
             "<a class='card' href='/rtsp'><strong>1) Create RTSP Server</strong><br>"
             "<span class='meta'>Placeholder — to be implemented later</span></a>"
             "<a class='card' href='/wifi'><strong>2) Manage Wi-Fi Networks</strong><br>"
             "<span class='meta'>Configure AP name, select SSID, erase credentials</span></a>"
             "</body></html>",
             status_line);

    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, html, HTTPD_RESP_USE_STRLEN);
    free(html);
    return ESP_OK;
}

/* GET /rtsp -> rtsp.html */
static esp_err_t rtsp_get_handler(httpd_req_t *req)
{
    static const char *rtsp_html =
        "<!DOCTYPE html><html><head><meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<title>RTSP Server</title>"
        "<style>body{font-family:sans-serif;max-width:480px;margin:2rem auto;padding:0 1rem}"
        ".box{background:#f8f9fa;border:1px solid #ddd;border-radius:8px;padding:1rem;margin:1rem 0}"
        "a{display:inline-block;margin-top:.75rem}</style></head><body>"
        "<h2>RTSP Server</h2>"
        "<div class='box'><p><strong>Status:</strong> Not implemented yet.</p>"
        "<p>Camera/MIPI-CSI RTSP streaming will be hooked up here in a future step.</p></div>"
        "<a href='/'>&larr; Back to Main Menu</a>"
        "</body></html>";

    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, rtsp_html, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

static bool ssid_already_listed(const wifi_ap_record_t *list, uint16_t count, const uint8_t *ssid)
{
    for (uint16_t i = 0; i < count; i++) {
        if (strcmp((const char *)list[i].ssid, (const char *)ssid) == 0) {
            return true;
        }
    }
    return false;
}

/* GET /wifi -> wifi_manage.html */
static esp_err_t wifi_get_handler(httpd_req_t *req)
{
    char saved_ssid[65] = {0};
    char dummy_pass[65] = {0};
    bool has_creds = (load_credentials(saved_ssid, sizeof(saved_ssid),
                                      dummy_pass, sizeof(dummy_pass)) == ESP_OK);
    memset(dummy_pass, 0, sizeof(dummy_pass));

    const size_t html_cap = 24576;
    char *html = calloc(1, html_cap);
    if (!html) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    str_append(html, html_cap,
               "<!DOCTYPE html><html><head><meta name='viewport' content='width=device-width,initial-scale=1'>"
               "<title>Manage Wi-Fi Networks</title>"
               "<style>body{font-family:sans-serif;max-width:480px;margin:2rem auto;padding:0 1rem}"
               "select,input,button{width:100%;padding:.7rem;margin:.4rem 0;box-sizing:border-box}"
               ".sec{border:1px solid #ddd;border-radius:8px;padding:1rem;margin:1rem 0}"
               ".danger{background:#b91c1c;color:#fff;border:0;cursor:pointer}"
               ".nav{margin-top:1rem}</style></head><body>"
               "<h2>Manage Wi-Fi Networks</h2>");

    /* Section 1: Stored SSID only (password intentionally omitted) */
    str_append(html, html_cap, "<div class='sec'><h3>Stored Credentials</h3>");
    if (has_creds) {
        str_append(html, html_cap, "<p><strong>Saved SSID:</strong> ");
        html_escape_append(html, html_cap, saved_ssid);
        str_append(html, html_cap, "<br><small>Password hidden for security.</small></p>"
                   "<form method='POST' action='/clear'>"
                   "<button type='submit' class='danger'>Erase Credentials &amp; Restart Cycle</button>"
                   "</form>");
    } else {
        str_append(html, html_cap, "<p>No STA credentials stored.</p>");
    }
    str_append(html, html_cap, "</div>");

    /* Section 2: Change AP Name */
    str_append(html, html_cap,
               "<div class='sec'><h3>Access Point (AP) Name</h3>"
               "<form method='POST' action='/ap_name'>"
               "<label>AP SSID (used on next portal cycle)</label>"
               "<input name='ap_ssid' maxlength='32' value='");
    html_escape_append(html, html_cap, s_ap_ssid);
    str_append(html, html_cap, "'>"
               "<button type='submit'>Save AP Name</button>"
               "</form></div>");

    /* Section 3: Select / Enter STA Wi-Fi */
    str_append(html, html_cap,
               "<div class='sec'><h3>Connect to Wi-Fi Network</h3>"
               "<form method='POST' action='/save'>"
               "<label>Scanned Networks (2.4 GHz)</label><select name='ssid'>");

    uint16_t unique_count = 0;
    for (uint16_t i = 0; i < s_scan_count && unique_count < MAX_SCAN_APS; i++) {
        if (s_scan_list[i].ssid[0] == '\0') {
            continue;
        }
        if (ssid_already_listed(s_unique_aps, unique_count, s_scan_list[i].ssid)) {
            continue;
        }
        s_unique_aps[unique_count++] = s_scan_list[i];
    }

    for (uint16_t i = 0; i < unique_count; i++) {
        char ssid_buf[33] = {0};
        memcpy(ssid_buf, s_unique_aps[i].ssid, sizeof(s_unique_aps[i].ssid));
        str_append(html, html_cap, "<option value='");
        html_escape_append(html, html_cap, ssid_buf);
        str_append(html, html_cap, "'>");
        html_escape_append(html, html_cap, ssid_buf);

        char rssi_str[40];
        snprintf(rssi_str, sizeof(rssi_str), " (%d dBm)</option>", s_unique_aps[i].rssi);
        str_append(html, html_cap, rssi_str);
    }

    str_append(html, html_cap,
               "</select>"
               "<label>Or enter SSID manually</label><input name='ssid_custom' placeholder='Optional'>"
               "<label>Password</label><input type='password' name='pass' placeholder='Wi-Fi password'>"
               "<button type='submit'>Save &amp; Connect</button>"
               "</form></div>");

    str_append(html, html_cap, "<div class='nav'><a href='/'>&larr; Back to Main Menu</a></div></body></html>");

    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, html, HTTPD_RESP_USE_STRLEN);
    free(html);
    return ESP_OK;
}

static void deferred_apply_cb(void *arg)
{
    (void)arg;
    s_apply_pending = true;
}

static esp_err_t ap_name_post_handler(httpd_req_t *req)
{
    char buf[160] = {0};
    int total = req->content_len;
    if (total <= 0 || total >= (int)sizeof(buf)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid payload");
        return ESP_FAIL;
    }

    int received = 0;
    while (received < total) {
        int r = httpd_req_recv(req, buf + received, total - received);
        if (r <= 0) {
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Recv failed");
            return ESP_FAIL;
        }
        received += r;
    }

    char new_ap[33] = {0};
    if (!form_get_value(buf, "ap_ssid", new_ap, sizeof(new_ap)) || new_ap[0] == '\0') {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "AP name required");
        return ESP_FAIL;
    }

    if (save_ap_ssid(new_ap) != ESP_OK) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req,
                    "<!DOCTYPE html><html><body><h3>AP Name Saved</h3>"
                    "<p>It will be used the next time the board enters AP portal mode.</p>"
                    "<p><a href='/wifi'>&larr; Back to Wi-Fi Manager</a> | "
                    "<a href='/'>Main Menu</a></p></body></html>",
                    HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

static esp_err_t save_post_handler(httpd_req_t *req)
{
    char buf[512] = {0};
    int total = req->content_len;
    if (total <= 0 || total >= (int)sizeof(buf)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid payload");
        return ESP_FAIL;
    }

    int received = 0;
    while (received < total) {
        int r = httpd_req_recv(req, buf + received, total - received);
        if (r <= 0) {
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Recv failed");
            return ESP_FAIL;
        }
        received += r;
    }

    char ssid_sel[65] = {0};
    char ssid_custom[65] = {0};
    char pass[65] = {0};

    form_get_value(buf, "ssid", ssid_sel, sizeof(ssid_sel));
    form_get_value(buf, "ssid_custom", ssid_custom, sizeof(ssid_custom));
    form_get_value(buf, "pass", pass, sizeof(pass));

    const char *final_ssid = (ssid_custom[0] != '\0') ? ssid_custom : ssid_sel;
    if (final_ssid[0] == '\0') {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "SSID required");
        return ESP_FAIL;
    }

    if (save_credentials(final_ssid, pass) != ESP_OK) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    memset(pass, 0, sizeof(pass));

    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req,
                    "<!DOCTYPE html><html><body><h3>Saved!</h3>"
                    "<p>Switching to Station mode to connect...</p>"
                    "<p><a href='/'>Main Menu</a></p></body></html>",
                    HTTPD_RESP_USE_STRLEN);

    if (!s_apply_timer) {
        esp_timer_create_args_t args = {
            .callback = deferred_apply_cb,
            .name = "apply_wifi",
        };
        if (esp_timer_create(&args, &s_apply_timer) != ESP_OK) {
            s_apply_pending = true;
            return ESP_OK;
        }
    }
    esp_timer_stop(s_apply_timer);
    esp_timer_start_once(s_apply_timer, 1500000);
    return ESP_OK;
}

static esp_err_t clear_post_handler(httpd_req_t *req)
{
    clear_credentials();
    s_clear_pending = true;

    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req,
                    "<!DOCTYPE html><html><body><h3>Credentials Erased</h3>"
                    "<p>Restarting provisioning cycle in AP mode...</p>"
                    "<p><a href='/'>Main Menu</a></p></body></html>",
                    HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

static void start_http_server(void)
{
    if (s_httpd) {
        return;
    }
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.stack_size = 12288;
    cfg.max_uri_handlers = 16;
    cfg.lru_purge_enable = true;

    if (httpd_start(&s_httpd, &cfg) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start HTTP server");
        return;
    }

    httpd_uri_t welcome = { .uri = "/", .method = HTTP_GET, .handler = welcome_get_handler };
    httpd_uri_t rtsp    = { .uri = "/rtsp", .method = HTTP_GET, .handler = rtsp_get_handler };
    httpd_uri_t wifi    = { .uri = "/wifi", .method = HTTP_GET, .handler = wifi_get_handler };
    httpd_uri_t ap_name = { .uri = "/ap_name", .method = HTTP_POST, .handler = ap_name_post_handler };
    httpd_uri_t save    = { .uri = "/save", .method = HTTP_POST, .handler = save_post_handler };
    httpd_uri_t clear   = { .uri = "/clear", .method = HTTP_POST, .handler = clear_post_handler };

    httpd_register_uri_handler(s_httpd, &welcome);
    httpd_register_uri_handler(s_httpd, &rtsp);
    httpd_register_uri_handler(s_httpd, &wifi);
    httpd_register_uri_handler(s_httpd, &ap_name);
    httpd_register_uri_handler(s_httpd, &save);
    httpd_register_uri_handler(s_httpd, &clear);

    const char *probes[] = {
        "/generate_204",
        "/hotspot-detect.html",
        "/library/test/success.html",
        "/fwlink",
        "/ncsi.txt",
        "/connecttest.txt",
    };
    for (size_t i = 0; i < sizeof(probes) / sizeof(probes[0]); i++) {
        httpd_uri_t u = { .uri = probes[i], .method = HTTP_GET, .handler = captive_redirect_handler };
        httpd_register_uri_handler(s_httpd, &u);
    }
    ESP_LOGI(TAG, "HTTP server started");
}

static void stop_http_server(void)
{
    if (s_httpd) {
        httpd_stop(s_httpd);
        s_httpd = NULL;
        ESP_LOGI(TAG, "HTTP server stopped");
    }
}

/* ---------- Mode Switching & esp_hosted Scan ---------- */

static void scan_networks(void)
{
    wifi_scan_config_t scan_cfg = {
        .ssid = NULL,
        .bssid = NULL,
        .channel = 0,
        .show_hidden = true,
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
        .scan_time.active = {
            .min = 120,
            .max = 300,
        },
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
    ESP_LOGI(TAG, "Scanned %u raw APs", s_scan_count);
}

static void enter_portal_mode(void)
{
    load_ap_ssid();
    ESP_LOGI(TAG, "Entering AP + Captive Portal mode (AP SSID: %s)", s_ap_ssid);
    s_sta_active = false;
    s_sta_connected = false;
    copy_str(s_sta_ip, sizeof(s_sta_ip), "0.0.0.0");
    s_apply_pending = false;
    s_clear_pending = false;

    if (s_ap_netif) {
        ESP_LOGD(TAG, "AP netif ready");
    }

    esp_wifi_stop();
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));

    wifi_config_t ap_cfg = {0};
    copy_str((char *)ap_cfg.ap.ssid, sizeof(ap_cfg.ap.ssid), s_ap_ssid);
    ap_cfg.ap.ssid_len = (uint8_t)strlen(s_ap_ssid);
    ap_cfg.ap.channel = AP_CHANNEL;
    ap_cfg.ap.max_connection = AP_MAX_CONN;
    if (strlen(AP_PASS) >= 8) {
        copy_str((char *)ap_cfg.ap.password, sizeof(ap_cfg.ap.password), AP_PASS);
        ap_cfg.ap.authmode = WIFI_AUTH_WPA2_PSK;
    } else {
        ap_cfg.ap.authmode = WIFI_AUTH_OPEN;
    }

    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_cfg));
    ESP_ERROR_CHECK(esp_wifi_start());

    scan_networks();
    start_dns_server();
    start_http_server();
}

static bool try_sta_connect(const char *ssid, const char *pass)
{
    stop_dns_server();
    stop_http_server();

    ESP_LOGI(TAG, "Switching to STA mode, connecting to '%s'", ssid);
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
        s_wifi_events,
        WIFI_CONNECTED_BIT | WIFI_FAIL_BIT,
        pdFALSE,
        pdFALSE,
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

    load_ap_ssid();
    init_reset_button();

    s_wifi_events = xEventGroupCreate();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    s_sta_netif = esp_netif_create_default_wifi_sta();
    s_ap_netif = esp_netif_create_default_wifi_ap();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, NULL));

    char ssid[65] = {0};
    char pass[65] = {0};
    app_state_t state = (load_credentials(ssid, sizeof(ssid), pass, sizeof(pass)) == ESP_OK)
                            ? STATE_TRY_STA
                            : STATE_PORTAL;

    while (true) {
        if (state == STATE_TRY_STA) {
            if (try_sta_connect(ssid, pass)) {
                ESP_LOGI(TAG, "Connected to %s (IP %s)", ssid, s_sta_ip);
                start_http_server();

                int held_ms = 0;
                while (true) {
                    if (s_clear_pending) {
                        ESP_LOGW(TAG, "Credentials erased via web UI; restarting portal cycle");
                        s_sta_active = false;
                        s_sta_connected = false;
                        stop_http_server();
                        esp_wifi_disconnect();
                        ssid[0] = '\0';
                        pass[0] = '\0';
                        state = STATE_PORTAL;
                        break;
                    }

                    EventBits_t bits = xEventGroupWaitBits(
                        s_wifi_events, WIFI_FAIL_BIT, pdTRUE, pdFALSE, pdMS_TO_TICKS(200));
                    if (bits & WIFI_FAIL_BIT) {
                        ESP_LOGW(TAG, "Connection lost; restarting captive portal cycle");
                        s_sta_active = false;
                        s_sta_connected = false;
                        stop_http_server();
                        clear_credentials();
                        state = STATE_PORTAL;
                        break;
                    }

                    if (reset_button_held(&held_ms)) {
                        ESP_LOGW(TAG, "Reset button held; clearing NVS and reopening portal");
                        s_sta_active = false;
                        s_sta_connected = false;
                        stop_http_server();
                        esp_wifi_disconnect();
                        clear_credentials();
                        state = STATE_PORTAL;
                        break;
                    }
                }
            } else {
                ESP_LOGW(TAG, "Failed to connect to %s; restarting captive portal cycle", ssid);
                clear_credentials();
                state = STATE_PORTAL;
            }
        } else {
            enter_portal_mode();
            while (!s_apply_pending && !s_clear_pending) {
                vTaskDelay(pdMS_TO_TICKS(200));
            }
            if (s_clear_pending) {
                ssid[0] = '\0';
                pass[0] = '\0';
                state = STATE_PORTAL;
            } else if (load_credentials(ssid, sizeof(ssid), pass, sizeof(pass)) == ESP_OK) {
                state = STATE_TRY_STA;
            }
        }
    }
}