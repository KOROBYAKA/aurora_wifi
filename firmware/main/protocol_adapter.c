#include "protocol_adapter.h"

#include <errno.h>
#include <inttypes.h>
#include <unistd.h>

#include "client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "networking.h"
#include "ptp.h"
#include "test_generator.h"

#define NS_PER_US UINT64_C(1000)
#define RX_BUDGET 8

static const char *TAG = "protocol_sta";
static const client_event_type_t timer_events[] = {
    [CLIENT_TIMER_RETRY] = CLIENT_EVENT_RETRY_TIMEOUT,
    [CLIENT_TIMER_START] = CLIENT_EVENT_START_TIME_REACHED,
    [CLIENT_TIMER_END] = CLIENT_EVENT_TEST_TIMEOUT,
};

typedef struct {
    esp_timer_handle_t handle;
    uint64_t deadline_ns;
    bool active;
} timer_slot_t;

/* The protocol task owns all mutable state. Other tasks may only wake it. */
static struct {
    client_t client;
    TaskHandle_t task;
    int socket_fd;
    uint32_t server_ipv4;
    uint8_t sta_tag;
    bool network_pending;
    bool ptp_pending;
    bool generator_pending;
    bool failed;
    timer_slot_t timers[sizeof(timer_events) / sizeof(timer_events[0])];
} adapter = {.socket_fd = -1};

static uint64_t monotonic_now_ns(void *context)
{
    (void)context;
    return (uint64_t)esp_timer_get_time() * NS_PER_US;
}

static bool synchronized_now_ns(void *context, int64_t *now_ns)
{
    (void)context;
    return ptp_now_ns(now_ns);
}

static bool network_init(void *context)
{
    (void)context;
    adapter.network_pending = true;
    return true;
}

static bool send_control(void *context, client_endpoint_t server, const uint8_t *bytes, size_t size)
{
    (void)context;
    if (adapter.failed) {
        return false;
    }
    if (udp_submit_before(adapter.socket_fd, server.ipv4, server.port, bytes, size, UINT64_MAX)) {
        return true;
    }
    ESP_LOGW(TAG, "Control UDP submission failed (errno=%d)", errno);
    return false; // Retry policy is owned by the client.
}

static bool start_ptp(void *context)
{
    (void)context;
    if (adapter.failed) {
        return false;
    }
    const esp_err_t err = ptp_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "PTP start failed: %s", esp_err_to_name(err));
        return false;
    }
    adapter.ptp_pending = true;
    ESP_LOGI(TAG, "Registration acknowledged; waiting for PTP");
    return true;
}

static void refresh_ptp(void *context)
{
    (void)context;
    const esp_err_t err = ptp_resync();
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "PTP refresh skipped: %s", esp_err_to_name(err));
    }
}

static void timer_wakeup(void *arg)
{
    xTaskNotifyGive((TaskHandle_t)arg);
}

static bool disarm(timer_slot_t *slot)
{
    slot->active = false;
    if (slot->handle == NULL) {
        return true;
    }
    const esp_err_t err = esp_timer_stop(slot->handle);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "Protocol timer cancel failed: %s", esp_err_to_name(err));
        return false;
    }
    return true;
}

static bool timer_arm(void *context, client_timer_t timer, uint64_t deadline_ns)
{
    (void)context;
    if (adapter.failed) {
        return false;
    }
    timer_slot_t *slot = &adapter.timers[timer];
    if (!disarm(slot)) {
        return false;
    }
    const uint64_t deadline_us = deadline_ns / NS_PER_US + (deadline_ns % NS_PER_US != 0);
    if (deadline_us > (uint64_t)esp_timer_get_time()) {
        const esp_err_t err = esp_timer_start_once_at(slot->handle, deadline_us);
        if (err != ESP_OK && (err != ESP_ERR_INVALID_ARG || deadline_us > (uint64_t)esp_timer_get_time())) {
            ESP_LOGE(TAG, "Protocol timer %d arm failed: %s", (int)timer, esp_err_to_name(err));
            return false;
        }
    }
    slot->deadline_ns = deadline_ns;
    slot->active = true;
    return true;
}

static void timer_cancel(void *context, client_timer_t timer)
{
    (void)context;
    if (!disarm(&adapter.timers[timer])) {
        adapter.failed = true;
    }
}

static client_configure_result_t prepare_generator(void *context, const protocol_start_test_t *cfg)
{
    const client_configure_result_t result = test_generator_configure(context, cfg);
    if (result == CLIENT_CONFIG_UNSUPPORTED) {
        ESP_LOGW(TAG, "Unsupported generator parameters: %u Hz, %u B", (unsigned)cfg->packet_rate_hz,
                 (unsigned)cfg->packet_size_bytes);
    } else if (result == CLIENT_CONFIG_FAILED) {
        ESP_LOGE(TAG, "Generator preparation failed");
    }
    return result;
}

static bool start_generator(void *context, const protocol_start_test_t *cfg, uint64_t deadline_ns)
{
    if (!test_generator_start(context, cfg, deadline_ns)) {
        ESP_LOGE(TAG, "Generator start failed");
        return false;
    }
    return true;
}

static bool stop_generator(void *context)
{
    if (adapter.failed) {
        return false;
    }
    if (!test_generator_stop(context)) {
        ESP_LOGE(TAG, "Generator finalization request failed");
        return false;
    }
    adapter.generator_pending = true;
    return true;
}

static bool reset_services(void *context)
{
    (void)context;
    adapter.network_pending = false;
    adapter.ptp_pending = false;
    adapter.generator_pending = false;
    bool ok = true;
    for (size_t i = 0; i < sizeof(adapter.timers) / sizeof(adapter.timers[0]); ++i) {
        if (!disarm(&adapter.timers[i])) {
            ok = false;
        }
    }
    const bool generator_stopped = test_generator_reset();
    if (!generator_stopped) {
        ESP_LOGE(TAG, "Generator did not quiesce; keeping its socket open");
    }
    const esp_err_t err = ptp_stop();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "PTP stop failed: %s", esp_err_to_name(err));
        ok = false;
    }
    if (generator_stopped && adapter.socket_fd >= 0) {
        // Drop buffered datagrams from the abandoned lifecycle without waiting for RX to go idle.
        if (close(adapter.socket_fd) != 0) {
            ESP_LOGE(TAG, "Measurement socket close failed: errno=%d", errno);
            ok = false;
        } else {
            adapter.socket_fd = -1;
        }
    }
    return ok && generator_stopped;
}

static const char *state_name(client_protocol_state_t state)
{
    static const char *const names[] = {
        [CLIENT_PROTOCOL_IDLE] = "IDLE", [CLIENT_PROTOCOL_REGISTERING] = "REGISTERING",
        [CLIENT_PROTOCOL_SYNCHRONIZING] = "SYNCHRONIZING", [CLIENT_PROTOCOL_READY] = "READY",
        [CLIENT_PROTOCOL_ARMED] = "ARMED", [CLIENT_PROTOCOL_RUNNING] = "RUNNING",
        [CLIENT_PROTOCOL_FINISHED] = "FINISHED",
    };
    return names[state];
}

static void dispatch(const client_event_t *event)
{
    const client_protocol_state_t previous = client_get_protocol_state(&adapter.client);
    const client_status_t status = client_handle_event(&adapter.client, event);
    if (status != CLIENT_OK || adapter.failed) {
        ESP_LOGE(TAG, "Protocol failed handling event %d in %s", (int)event->type, state_name(previous));
        adapter.failed = true;
        return;
    }
    const client_protocol_state_t current = client_get_protocol_state(&adapter.client);
    if (event->type == CLIENT_EVENT_RX_MESSAGE && event->data.rx.message.type == PROTOCOL_REINIT) {
        ESP_LOGI(TAG, "REINIT complete; restarting registration");
    }
    if (previous != current) {
        ESP_LOGI(TAG, "State: %s -> %s", state_name(previous), state_name(current));
        if (current == CLIENT_PROTOCOL_ARMED) {
            const protocol_start_test_t *cfg = &event->data.rx.message.body.start_test;
            ESP_LOGI(TAG, "Accepted test: start=%" PRId64 " ns, %u s, %u Hz, %u B, tag=%u",
                     cfg->start_time_ns, (unsigned)cfg->duration_s, (unsigned)cfg->packet_rate_hz,
                     (unsigned)cfg->packet_size_bytes, (unsigned)adapter.sta_tag);
        } else if (previous == CLIENT_PROTOCOL_FINISHED && current == CLIENT_PROTOCOL_READY) {
            ESP_LOGI(TAG, "Experiment complete; TEST_DONE acknowledged");
        }
    }
}

static void service_timers(void)
{
    const size_t count = sizeof(adapter.timers) / sizeof(adapter.timers[0]);
    while (!adapter.failed) {
        const uint64_t now = monotonic_now_ns(NULL);
        size_t due = count;
        for (size_t i = 0; i < count; ++i) {
            const timer_slot_t *slot = &adapter.timers[i];
            if (slot->active && slot->deadline_ns <= now &&
                (due == count || slot->deadline_ns < adapter.timers[due].deadline_ns)) {
                due = i;
            }
        }
        if (due == count) {
            return;
        }
        // Callbacks queue no timer events: old notifications only cause this deadline check.
        if (!disarm(&adapter.timers[due])) {
            adapter.failed = true;
            return;
        }
        const client_event_t event = {.type = timer_events[due]};
        dispatch(&event);
    }
}

static void service_local_events(void)
{
    uint32_t local_ip;
    if (adapter.network_pending && wifi_sta_ipv4(&local_ip)) {
        adapter.socket_fd = init_udp_socket(PROTOCOL_STA_PORT);
        const client_endpoint_t server = {adapter.server_ipv4, PROTOCOL_SERVER_PORT};
        if (adapter.socket_fd < 0 || !test_generator_attach(adapter.socket_fd, server, adapter.sta_tag, adapter.task)) {
            ESP_LOGE(TAG, "Could not prepare the shared measurement socket");
            adapter.failed = true;
            return;
        }
        adapter.network_pending = false;
        ESP_LOGI(TAG, "Measurement socket ready on UDP %u", (unsigned)PROTOCOL_STA_PORT);
        const client_event_t event = {.type = CLIENT_EVENT_NETWORK_READY};
        dispatch(&event);
    }
    if (!adapter.failed && adapter.ptp_pending && ptp_is_synchronized()) {
        adapter.ptp_pending = false;
        ESP_LOGI(TAG, "Initial PTP synchronization complete");
        const client_event_t event = {.type = CLIENT_EVENT_PTP_READY};
        dispatch(&event);
    }
    client_event_t event;
    if (!adapter.failed && adapter.generator_pending && test_generator_take_event(&event)) {
        adapter.generator_pending = false;
        ESP_LOGI(TAG, "Generator finished: generated=%" PRIu64 ", submitted=%" PRIu64,
                 event.data.final_counters.generated, event.data.final_counters.submitted);
        dispatch(&event);
    }
}

/* True when a datagram was consumed, even if it wasn't valid. */
static bool receive_control(void)
{
    // START_TEST is the largest server-to-STA control message.
    uint8_t bytes[PROTOCOL_START_TEST_SIZE];
    struct sockaddr_in source = {0};
    struct iovec buffer = {.iov_base = bytes, .iov_len = sizeof(bytes)};
    struct msghdr datagram = {
        .msg_name = &source, .msg_namelen = sizeof(source), .msg_iov = &buffer, .msg_iovlen = 1,
    };
    const ssize_t size = recvmsg(adapter.socket_fd, &datagram, MSG_DONTWAIT);
    if (size < 0) {
        if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            ESP_LOGE(TAG, "Measurement recvmsg failed: errno=%d", errno);
            adapter.failed = true;
        }
        return false;
    }
    if ((datagram.msg_flags & MSG_TRUNC) || (size_t)size > sizeof(bytes) ||
        datagram.msg_namelen < sizeof(source) || source.sin_family != AF_INET ||
        ntohl(source.sin_addr.s_addr) != adapter.server_ipv4 || ntohs(source.sin_port) != PROTOCOL_SERVER_PORT) {
        return true;
    }
    client_event_t event = {
        .type = CLIENT_EVENT_RX_MESSAGE,
        .data.rx.source = {adapter.server_ipv4, PROTOCOL_SERVER_PORT},
    };
    if (protocol_decode(bytes, (size_t)size, &event.data.rx.message)) {
        dispatch(&event);
    }
    return true;
}

static void protocol_task(void *arg)
{
    (void)arg;
    adapter.task = xTaskGetCurrentTaskHandle();
    const esp_timer_create_args_t timer_args = {
        .callback = timer_wakeup, .arg = adapter.task, .dispatch_method = ESP_TIMER_TASK,
        .name = "client_deadline",
    };
    for (size_t i = 0; i < sizeof(adapter.timers) / sizeof(adapter.timers[0]); ++i) {
        const esp_err_t err = esp_timer_create(&timer_args, &adapter.timers[i].handle);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Protocol timer creation failed: %s", esp_err_to_name(err));
            adapter.failed = true;
            break;
        }
    }
    const client_ops_t ops = {
        .network_init = network_init, .send_control = send_control,
        .ptp_start = start_ptp, .ptp_resync = refresh_ptp,
        .monotonic_now_ns = monotonic_now_ns, .synchronized_now_ns = synchronized_now_ns,
        .timer_arm = timer_arm, .timer_cancel = timer_cancel,
        .generator_configure = prepare_generator, .generator_start = start_generator,
        .generator_stop = stop_generator, .reset_services = reset_services,
    };
    if (!adapter.failed && client_init(&adapter.client, &ops, adapter.server_ipv4) != CLIENT_OK) {
        ESP_LOGE(TAG, "Protocol client initialization failed");
        adapter.failed = true;
    }
    while (!adapter.failed) {
        service_timers();
        if (!adapter.failed) {
            service_local_events();
        }
        unsigned received = 0;
        while (!adapter.failed && adapter.socket_fd >= 0 && received < RX_BUDGET && receive_control()) {
            ++received;
        }
        if (!adapter.failed && received < RX_BUDGET) {
            // lwIP RX and Wi-Fi/PTP readiness have no task notification. A bounded wait
            // checks them again, while protocol timers and the generator can wake us early.
            ulTaskNotifyTake(pdTRUE, 1);
        }
    }

    const bool stopped = reset_services(NULL);
    bool timers_stopped = true;
    for (size_t i = 0; i < sizeof(adapter.timers) / sizeof(adapter.timers[0]); ++i) {
        const esp_timer_handle_t timer = adapter.timers[i].handle;
        if (timer != NULL) {
            esp_err_t err = esp_timer_stop_blocking(timer, portMAX_DELAY);
            if (err == ESP_OK) {
                err = esp_timer_delete(timer);
            }
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "Protocol timer teardown failed: %s", esp_err_to_name(err));
                timers_stopped = false;
            }
        }
    }
    ESP_LOGE(TAG, "Protocol stopped; restart the device to start a new lifecycle");
    if (!stopped || !timers_stopped) {
        // Do not delete the task handle while a service might still notify it.
        for (;;) {
            vTaskDelay(portMAX_DELAY);
        }
    }
    vTaskDelete(NULL);
}

esp_err_t protocol_adapter_start(const char *server_ip, uint8_t sta_tag)
{
    static bool started;
    if (started) {
        return ESP_ERR_INVALID_STATE;
    }
    struct in_addr address;
    if (server_ip == NULL || inet_pton(AF_INET, server_ip, &address) != 1) {
        ESP_LOGE(TAG, "Configure net_config.server_ip with the measurement server's IPv4 address");
        return ESP_ERR_INVALID_ARG;
    }
    const uint32_t ipv4 = ntohl(address.s_addr);
    if ((ipv4 >> 24) == 0 || (ipv4 >> 24) >= 224) {
        ESP_LOGE(TAG, "Measurement server address must be unicast");
        return ESP_ERR_INVALID_ARG;
    }
    adapter.server_ipv4 = ipv4;
    adapter.sta_tag = sta_tag;
    if (xTaskCreate(protocol_task, "protocol_sta", 4096, NULL, 5, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    started = true;
    return ESP_OK;
}
