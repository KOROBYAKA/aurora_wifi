#include <errno.h>
#include <inttypes.h>
#include <unistd.h>

#include "esp_check.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "nvs_flash.h"

#include "config.h"
#include "networking.h"

static const char *TAG = "networking";
static esp_netif_t *sta_netif;
static EventGroupHandle_t sta_events;

#define STA_CONNECTED_BIT BIT0
#define STA_IPV4_BIT BIT1
#define STA_READY_BITS (STA_CONNECTED_BIT | STA_IPV4_BIT)

static void sta_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT) {
        if (id == WIFI_EVENT_STA_CONNECTED) {
            xEventGroupSetBits(sta_events, STA_CONNECTED_BIT);
        } else if (id == WIFI_EVENT_STA_DISCONNECTED || id == WIFI_EVENT_STA_STOP) {
            xEventGroupClearBits(sta_events, STA_READY_BITS);
        }

        if (id == WIFI_EVENT_STA_START || id == WIFI_EVENT_STA_DISCONNECTED) {
            esp_err_t err = esp_wifi_connect();
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "Wi-Fi connect request failed: %s", esp_err_to_name(err));
            }
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *event = data;
        if (event->esp_netif == sta_netif && event->ip_info.ip.addr != 0) {
            xEventGroupSetBits(sta_events, STA_IPV4_BIT);
            ESP_LOGI(TAG, "Station IPv4: " IPSTR, IP2STR(&event->ip_info.ip));
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_LOST_IP) {
        xEventGroupClearBits(sta_events, STA_IPV4_BIT);
    }
}

static esp_err_t wifi_setup_sta(void)
{
    ESP_RETURN_ON_ERROR(nvs_flash_init(), TAG, "Failed to initialize NVS");

    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "Failed to initialize esp-netif");
    ESP_RETURN_ON_ERROR(esp_event_loop_create_default(), TAG, "Failed to create default event loop");
    sta_netif = esp_netif_create_default_wifi_sta();
    sta_events = xEventGroupCreate();
    ESP_RETURN_ON_FALSE(sta_events != NULL, ESP_ERR_NO_MEM, TAG, "Failed to create station event group");

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&cfg), TAG, "Failed to initialize Wi-Fi");
    ESP_RETURN_ON_ERROR(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, sta_event_handler, NULL, NULL), TAG, "Failed to register Wi-Fi handler");
    ESP_RETURN_ON_ERROR(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, sta_event_handler, NULL, NULL), TAG, "Failed to register got-IP handler");
    ESP_RETURN_ON_ERROR(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_LOST_IP, sta_event_handler, NULL, NULL), TAG, "Failed to register lost-IP handler");

    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "Failed to set station mode");
    ESP_RETURN_ON_ERROR(esp_wifi_set_protocol(
        WIFI_IF_STA, WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G | WIFI_PROTOCOL_11N), TAG, "Failed to set Wi-Fi protocols");
    ESP_RETURN_ON_ERROR(esp_wifi_config_11b_rate(WIFI_IF_STA, true), TAG, "Failed to disable 11b rates");
    ESP_RETURN_ON_ERROR(esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW20), TAG, "Failed to set Wi-Fi bandwidth");
    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_STA, &sta_cfg), TAG, "Failed to set station config");
    ESP_RETURN_ON_ERROR(esp_wifi_set_ps(WIFI_PS_NONE), TAG, "Failed to disable Wi-Fi power save");

    // Spread association attempts across STAs so a group boot does not collide
    // on auth/assoc. Random 0..500 ms before we let the driver start and the
    // event handler kick off esp_wifi_connect().
    uint32_t delay_ms = esp_random() % 501;
    ESP_LOGI(TAG, "Pre-connect stagger: %" PRIu32 " ms", delay_ms);
    vTaskDelay(pdMS_TO_TICKS(delay_ms));

    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "Failed to start Wi-Fi");
    return ESP_OK;
}

bool wifi_init_sta(void)
{
    return wifi_setup_sta() == ESP_OK;
}

bool wifi_sta_ipv4(uint32_t *ipv4)
{
    if (ipv4 == NULL || sta_events == NULL ||
        (xEventGroupGetBits(sta_events) & STA_READY_BITS) != STA_READY_BITS) {
        return false;
    }

    esp_netif_ip_info_t info;
    // A down interface can still report its cached address.
    if (!esp_netif_is_netif_up(sta_netif) ||
        esp_netif_get_ip_info(sta_netif, &info) != ESP_OK || info.ip.addr == 0 ||
        (xEventGroupGetBits(sta_events) & STA_READY_BITS) != STA_READY_BITS) {
        return false;
    }

    *ipv4 = info.ip.addr;
    return true;
}

int init_udp_socket(unsigned int sock_num)
{
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGE(TAG, "Failed to create socket: errno %d", errno);
        return -1;
    }

    struct sockaddr_in addr = {
        .sin_addr.s_addr = htonl(INADDR_ANY),
        .sin_family = AF_INET,
        .sin_port = htons(sock_num),
    };
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        ESP_LOGE(TAG, "Failed to bind UDP port %u: errno %d", sock_num, errno);
        close(sock);
        return -1;
    }
    ESP_LOGI(TAG, "Socket bound: %s:%u", inet_ntoa(addr.sin_addr), sock_num);
    return sock;
}

bool udp_submit_before(int socket_fd, uint32_t ipv4, uint16_t port, const uint8_t *data,
                       size_t size, uint64_t deadline_ns)
{
    const struct sockaddr_in destination = {
        .sin_family = AF_INET,
        .sin_addr.s_addr = htonl(ipv4),
        .sin_port = htons(port),
    };
    if ((uint64_t)esp_timer_get_time() * UINT64_C(1000) >= deadline_ns) {
        return false;
    }
    const ssize_t sent = sendto(socket_fd, data, size, MSG_DONTWAIT,
                                (const struct sockaddr *)&destination, sizeof(destination));
    return sent >= 0 && (size_t)sent == size;
}
