#include "captive_dns.h"

#include <string.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

static const char *TAG = "CAPTIVE_DNS";

#define DNS_PORT        53
#define DNS_MAX_PKT     512

static uint32_t s_ap_ip_nbo = 0;

static void dns_server_task(void *arg) {
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGE(TAG, "Failed to create UDP socket");
        vTaskDelete(NULL);
        return;
    }

    struct sockaddr_in bind_addr = {
        .sin_family      = AF_INET,
        .sin_port        = htons(DNS_PORT),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };

    if (bind(sock, (struct sockaddr *)&bind_addr, sizeof(bind_addr)) < 0) {
        ESP_LOGE(TAG, "Failed to bind UDP port %d", DNS_PORT);
        close(sock);
        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "Captive DNS server listening on UDP port %d", DNS_PORT);

    uint8_t rx_buf[DNS_MAX_PKT];
    uint8_t tx_buf[DNS_MAX_PKT];

    while (1) {
        struct sockaddr_in client_addr;
        socklen_t addr_len = sizeof(client_addr);
        int len = recvfrom(sock, rx_buf, sizeof(rx_buf), 0,
                           (struct sockaddr *)&client_addr, &addr_len);
        if (len < 12 || len > (DNS_MAX_PKT - 16)) {
            continue;
        }

        memcpy(tx_buf, rx_buf, len);

        /* Standard DNS response header: QR=1, AA=1, RD=1, RA=1, RCODE=0 */
        tx_buf[2] = 0x81;
        tx_buf[3] = 0x80;
        /* QDCOUNT = 1, ANCOUNT = 1, NSCOUNT = 0, ARCOUNT = 0 */
        tx_buf[4] = 0x00; tx_buf[5] = 0x01;
        tx_buf[6] = 0x00; tx_buf[7] = 0x01;
        tx_buf[8] = 0x00; tx_buf[9] = 0x00;
        tx_buf[10] = 0x00; tx_buf[11] = 0x00;

        /* Skip over Question section (QNAME + QTYPE + QCLASS) */
        int pos = 12;
        while (pos < len && tx_buf[pos] != 0) {
            pos += tx_buf[pos] + 1;
        }
        pos += 5; /* 1 null byte + 2 QTYPE + 2 QCLASS */
        if (pos > len || pos + 16 > DNS_MAX_PKT) {
            continue;
        }

        /* Append Answer Record pointing to QNAME at offset 12 (0xC00C) */
        tx_buf[pos++] = 0xC0; tx_buf[pos++] = 0x0C; /* Pointer to query name */
        tx_buf[pos++] = 0x00; tx_buf[pos++] = 0x01; /* TYPE = A */
        tx_buf[pos++] = 0x00; tx_buf[pos++] = 0x01; /* CLASS = IN */
        tx_buf[pos++] = 0x00; tx_buf[pos++] = 0x00; /* TTL = 60s */
        tx_buf[pos++] = 0x00; tx_buf[pos++] = 0x3C;
        tx_buf[pos++] = 0x00; tx_buf[pos++] = 0x04; /* RDLENGTH = 4 */
        memcpy(&tx_buf[pos], &s_ap_ip_nbo, 4);
        pos += 4;

        sendto(sock, tx_buf, pos, 0, (struct sockaddr *)&client_addr, addr_len);
    }
}

esp_err_t captive_dns_start(uint32_t ap_ip_nbo) {
    s_ap_ip_nbo = ap_ip_nbo;
    BaseType_t ok = xTaskCreate(dns_server_task, "captive_dns", 3072, NULL, 4, NULL);
    return (ok == pdPASS) ? ESP_OK : ESP_FAIL;
}
