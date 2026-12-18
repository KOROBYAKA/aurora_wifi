#include "ptp.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <unistd.h>

#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

#include "config.h"
#include "networking.h"
#include "ptp_clock.h"
#include "ptp_codec.h"
#include "ptp_exchange.h"

#define INITIAL_SAMPLES 5U
#define RECEIVE_WAIT_US 50000
#define NETWORK_RETRY_MS 250

static const char *TAG = "ptp";
static portMUX_TYPE task_lock = portMUX_INITIALIZER_UNLOCKED;
static SemaphoreHandle_t stopped;
static bool running;
static bool stop_requested;
static bool refresh_requested;
static ptp_port_identity_t local_port;
/* Keep sequence numbers across socket reopens and explicit restarts. */
static uint16_t next_sequence;

typedef struct {
    ptp_exchange_t exchange;
    bool have_master;
    ptp_port_identity_t master;
    uint32_t master_ip;
    unsigned initial_samples;
    ptp_sample_t best;
} ptp_session_t;

static bool stopping(void)
{
    portENTER_CRITICAL(&task_lock);
    const bool stop = stop_requested;
    portEXIT_CRITICAL(&task_lock);
    return stop;
}

/* Keep the request set while an asynchronous Delay_Req is in flight. */
static bool refresh_is_requested(void)
{
    portENTER_CRITICAL(&task_lock);
    const bool requested = refresh_requested;
    portEXIT_CRITICAL(&task_lock);
    return requested;
}

static void clear_refresh_request(void)
{
    portENTER_CRITICAL(&task_lock);
    refresh_requested = false;
    portEXIT_CRITICAL(&task_lock);
}

static int open_ptp_socket(uint16_t port, uint32_t local_ip, struct in_addr multicast)
{
    const int fd = init_udp_socket(port);
    if (fd < 0) {
        return -1;
    }
    const struct in_addr interface = {.s_addr = local_ip};
    const struct ip_mreq membership = {.imr_multiaddr = multicast, .imr_interface = interface};
    if (fcntl(fd, F_SETFL, O_NONBLOCK) < 0 ||
        setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &membership, sizeof(membership)) < 0 ||
        setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &interface, sizeof(interface)) < 0) {
        ESP_LOGW(TAG, "Could not configure PTP UDP port %u: errno %d", (unsigned)port, errno);
        close(fd);
        return -1;
    }
    return fd;
}

static bool send_delay_request(ptp_session_t *session, int fd, const struct sockaddr_in *group)
{
    if (!ptp_exchange_begin(&session->exchange, esp_timer_get_time(), next_sequence)) {
        return false;
    }
    const uint16_t sequence = next_sequence++;
    uint8_t bytes[PTP_DELAY_REQ_SIZE];
    const size_t size = ptp_encode_delay_req(bytes, sizeof(bytes), PTP_DOMAIN, &local_port, sequence);
    if (size == 0) {
        ESP_LOGE(TAG, "Could not encode Delay_Req");
        ptp_exchange_cancel(&session->exchange);
        return false;
    }
    const int64_t t3_us = esp_timer_get_time();
    if (sendto(fd, bytes, size, 0, (const struct sockaddr *)group, sizeof(*group)) != (ssize_t)size) {
        ESP_LOGW(TAG, "Delay_Req %u send failed: errno %d", (unsigned)sequence, errno);
        ptp_exchange_cancel(&session->exchange);
        return false;
    }
    ptp_exchange_sent(&session->exchange, t3_us);
    ESP_LOGD(TAG, "Delay_Req %u (Sync %u, t3=%" PRId64 " us)", (unsigned)sequence,
             (unsigned)session->exchange.pending_exchange.sync.sequence_id, t3_us);
    return true;
}

static void accept_sample(ptp_session_t *session, const ptp_pending_exchange_t *request,
                          const ptp_message_t *response, const ptp_sample_t *sample)
{
    ESP_LOGD(TAG, "Delay_Resp %u: t1=%" PRId64 " ns t2=%" PRId64 " us t3=%" PRId64
             " us t4=%" PRId64 " ns; offset=%" PRId64 " ns delay=%" PRId64 " ns",
             (unsigned)sample->sequence_id, request->sync.t1_ns, request->sync.received_us,
             request->sent_us, response->timestamp_ns, sample->offset_ns, sample->delay_ns);
    if (!session->have_master) {
        session->have_master = true;
        session->master = response->source;
        session->master_ip = request->sync.source_ip;
        ESP_LOGI(TAG, "Selected PTP master %s", inet_ntoa((struct in_addr){.s_addr = session->master_ip}));
    }

    const bool refresh = ptp_is_synchronized();
    if (!refresh) {
        if (session->initial_samples == 0 || sample->delay_ns < session->best.delay_ns) {
            session->best = *sample;
        }
        if (++session->initial_samples < INITIAL_SAMPLES) {
            ESP_LOGD(TAG, "Initial synchronization: %u/%u samples", session->initial_samples, INITIAL_SAMPLES);
            return;
        }
        sample = &session->best;
    }
    if (ptp_clock_set_offset(sample->offset_ns)) {
        ESP_LOGI(TAG, "%s: offset=%" PRId64 " ns, mean path delay=%" PRId64 " ns",
                 refresh ? "Clock refreshed" : "Clock synchronized", sample->offset_ns, sample->delay_ns);
    } else {
        ESP_LOGW(TAG, "PTP offset cannot be represented in the clock mapping");
        session->initial_samples = 0;
    }
}

static bool receive_ptp(ptp_session_t *session, int fd, bool event_port)
{
    uint8_t bytes[1500];
    struct sockaddr_in source = {0};
    struct iovec buffer = {.iov_base = bytes, .iov_len = sizeof(bytes)};
    struct msghdr datagram = {
        .msg_name = &source, .msg_namelen = sizeof(source), .msg_iov = &buffer, .msg_iovlen = 1,
    };
    const ssize_t size = recvmsg(fd, &datagram, 0);
    const int receive_errno = errno;
    const int64_t received_us = esp_timer_get_time();
    if (size < 0) {
        if (receive_errno == EAGAIN || receive_errno == EWOULDBLOCK || receive_errno == EINTR) {
            return true;
        }
        ESP_LOGW(TAG, "Receive on PTP socket failed: errno %d", receive_errno);
        return false;
    }
    if ((datagram.msg_flags & MSG_TRUNC) || datagram.msg_namelen < sizeof(source) ||
        source.sin_family != AF_INET || ntohs(source.sin_port) != (event_port ? PTP_EVENT_PORT : PTP_GENERAL_PORT)) {
        return true;
    }
    ptp_message_t message;
    if (!ptp_decode(bytes, (size_t)size, PTP_DOMAIN, &message) ||
        event_port != (message.type == PTP_SYNC) || ptp_port_equal(&message.source, &local_port)) {
        return true;
    }
    const uint32_t source_ip = source.sin_addr.s_addr;
    if (session->have_master &&
        (session->master_ip != source_ip || !ptp_port_equal(&session->master, &message.source))) {
        return true;
    }

    if (message.type == PTP_DELAY_RESP) {
        const ptp_pending_exchange_t request = session->exchange.pending_exchange;
        ptp_sample_t sample;
        const bool refreshing = refresh_is_requested();
        const bool valid = ptp_exchange_response(&session->exchange, &message, source_ip,
                                                 &local_port, received_us, &sample);
        if (valid) {
            accept_sample(session, &request, &message, &sample);
        } else {
            ESP_LOGD(TAG, "Ignored Delay_Resp %u: unmatched, late or invalid sample",
                     (unsigned)message.sequence_id);
        }
        if (refreshing && request.active && !session->exchange.pending_exchange.active) {
            clear_refresh_request();
        }
    } else {
        ptp_observe_sync(&session->exchange, &message, source_ip, received_us);
    }
    return true;
}

static void run_session(int event_fd, int general_fd, uint32_t local_ip,
                        const struct sockaddr_in *group)
{
    ptp_session_t session = {0};
    const int nfds = (event_fd > general_fd ? event_fd : general_fd) + 1;
    const TickType_t network_check_ticks = pdMS_TO_TICKS(NETWORK_RETRY_MS);
    TickType_t checked_at = xTaskGetTickCount();

    while (!stopping()) {
        const TickType_t tick = xTaskGetTickCount();
        if (tick - checked_at >= network_check_ticks) {
            uint32_t current_ip;
            if (!wifi_sta_ipv4(&current_ip) || current_ip != local_ip) {
                ESP_LOGI(TAG, "Wi-Fi station address lost or changed");
                break;
            }
            checked_at = tick;
        }
        const uint16_t pending_sequence = session.exchange.pending_exchange.sequence_id;
        if (ptp_exchange_expire(&session.exchange, esp_timer_get_time())) {
            clear_refresh_request();
            ESP_LOGD(TAG, "Delay_Req %u expired", (unsigned)pending_sequence);
        }
        if (!session.exchange.pending_exchange.active) {
            const bool refresh = refresh_is_requested();
            if (refresh || !ptp_is_synchronized()) {
                if (!send_delay_request(&session, event_fd, group) && refresh) {
                    clear_refresh_request();
                }
            }
        }

        fd_set readable;
        FD_ZERO(&readable);
        FD_SET(event_fd, &readable);
        FD_SET(general_fd, &readable);
        struct timeval timeout = {.tv_usec = RECEIVE_WAIT_US};
        const int ready = select(nfds, &readable, NULL, NULL, &timeout);
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            ESP_LOGW(TAG, "PTP select failed: errno %d", errno);
            break;
        }
        if (ready > 0) {
            // Prefer Sync so a queued Follow_Up can match it, and timestamp Sync promptly.
            if ((FD_ISSET(event_fd, &readable) && !receive_ptp(&session, event_fd, true)) ||
                (FD_ISSET(general_fd, &readable) && !receive_ptp(&session, general_fd, false))) {
                break;
            }
        }
    }
}

static void ptp_task(void *arg)
{
    (void)arg;
    const struct sockaddr_in multicast = {
        .sin_family = AF_INET, .sin_port = htons(PTP_EVENT_PORT),
        .sin_addr.s_addr = inet_addr(PTP_MULTICAST_ADDR),
    };
    while (!stopping()) {
        uint32_t local_ip;
        if (wifi_sta_ipv4(&local_ip)) {
            const int event_fd = open_ptp_socket(net_config.ptp_port, local_ip, multicast.sin_addr);
            if (event_fd >= 0) {
                const int general_fd = open_ptp_socket(PTP_GENERAL_PORT, local_ip, multicast.sin_addr);
                if (general_fd >= 0) {
                    ESP_LOGI(TAG, "Listening for two-step E2E PTPv2, domain %u", (unsigned)PTP_DOMAIN);
                    run_session(event_fd, general_fd, local_ip, &multicast);
                    close(general_fd);
                }
                close(event_fd);
            }
            ptp_clock_reset();
            clear_refresh_request();
        }
        if (!stopping()) {
            vTaskDelay(pdMS_TO_TICKS(NETWORK_RETRY_MS));
        }
    }
    ptp_clock_reset();
    xSemaphoreGive(stopped);
    vTaskDelete(NULL);
}

int ptp_init(void)
{
    if (stopped == NULL) {
        stopped = xSemaphoreCreateBinary();
    }
    return stopped ? ESP_OK : ESP_ERR_NO_MEM;
}

int ptp_start(void)
{
    if (stopped == NULL || running) {
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t mac[6];
    const esp_err_t err = esp_wifi_get_mac(WIFI_IF_STA, mac);
    if (err != ESP_OK) {
        return err;
    }
    local_port = (ptp_port_identity_t){
        .clock_id = {mac[0], mac[1], mac[2], 0xff, 0xfe, mac[3], mac[4], mac[5]},
        .port_number = 1,
    };
    ptp_clock_reset();
    portENTER_CRITICAL(&task_lock);
    stop_requested = false;
    refresh_requested = false;
    running = true;
    portEXIT_CRITICAL(&task_lock);

    if (xTaskCreate(ptp_task, "ptp", 6144, NULL, 5, NULL) != pdPASS) {
        portENTER_CRITICAL(&task_lock);
        running = false;
        portEXIT_CRITICAL(&task_lock);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

int ptp_stop(void)
{
    portENTER_CRITICAL(&task_lock);
    const bool was_running = running;
    stop_requested = true;
    portEXIT_CRITICAL(&task_lock);
    if (was_running) {
        xSemaphoreTake(stopped, portMAX_DELAY);
        portENTER_CRITICAL(&task_lock);
        running = false;
        refresh_requested = false;
        portEXIT_CRITICAL(&task_lock);
    }
    return ESP_OK;
}

int ptp_resync(void)
{
    if (!ptp_is_synchronized()) {
        return ESP_ERR_INVALID_STATE;
    }
    portENTER_CRITICAL(&task_lock);
    const bool accepted = running && !stop_requested && !refresh_requested;
    if (accepted) {
        refresh_requested = true;
    }
    portEXIT_CRITICAL(&task_lock);
    return accepted ? ESP_OK : ESP_ERR_INVALID_STATE;
}
