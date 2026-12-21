#include "test_generator.h"

#include <stdlib.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/semphr.h"
#include "networking.h"
#include "ptp.h"
#include "test_data_run.h"

#define NS_PER_US UINT64_C(1000)
#define LOCK_WAIT_MS 100

static const char *TAG = "test_generator";

/* Except for worker/timer handles (fixed after initialization), all fields are
 * protected by lock. A step holds it through at most one UDP submission. */
static struct {
    SemaphoreHandle_t lock;
    TaskHandle_t worker;
    TaskHandle_t owner;
    esp_timer_handle_t timer;
    int socket_fd;
    client_endpoint_t server;
    uint8_t tag;
    uint8_t *buffer;
    protocol_start_test_t prepared;
    test_data_run_t run;
    bool started;
    bool running;
    bool finish_requested;
    bool completed;
    bool event_pending;
} generator = {.socket_fd = -1};

static bool take_lock(void)
{
    return generator.lock != NULL && xSemaphoreTake(generator.lock, pdMS_TO_TICKS(LOCK_WAIT_MS)) == pdTRUE;
}

static uint64_t monotonic_ns(void *context)
{
    (void)context;
    return (uint64_t)esp_timer_get_time() * NS_PER_US;
}

static bool timestamp_ns(void *context, int64_t *value)
{
    (void)context;
    return ptp_now_ns(value);
}

static bool submit(void *context, const uint8_t *bytes, size_t size)
{
    (void)context;
    return udp_submit_before(generator.socket_fd, generator.server.ipv4, generator.server.port,
                             bytes, size, generator.run.end_ns);
}

static void timer_elapsed(void *context)
{
    (void)context;
    xTaskNotifyGive(generator.worker);
}

static void arm_wakeup(uint64_t deadline_ns)
{
    // Round up to the timer's microsecond resolution, never waking early by rounding.
    const uint64_t deadline_us = deadline_ns / NS_PER_US + (deadline_ns % NS_PER_US != 0);
    if (deadline_us > (uint64_t)esp_timer_get_time()) {
        const esp_err_t err = esp_timer_start_once_at(generator.timer, deadline_us);
        if (err == ESP_OK) {
            return;
        }
        if (err != ESP_ERR_INVALID_ARG || deadline_us > (uint64_t)esp_timer_get_time()) {
            ESP_LOGE(TAG, "Could not arm packet timer: %s", esp_err_to_name(err));
            generator.running = false;
            return;
        }
    }
    // The alarm became due before it could be armed. Re-check the window in the worker.
    xTaskNotifyGive(generator.worker);
}

static void worker_task(void *context)
{
    (void)context;
    const test_data_io_t io = {.monotonic_ns = monotonic_ns, .timestamp_ns = timestamp_ns,
                               .submit = submit};
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        xSemaphoreTake(generator.lock, portMAX_DELAY);
        // A notification can also be from start/stop, or a stale timer callback.
        esp_timer_stop(generator.timer);
        if (generator.finish_requested) {
            generator.running = false;
            generator.finish_requested = false;
            generator.completed = true;
            generator.event_pending = true;
            free(generator.buffer);
            generator.buffer = NULL;
            if (generator.owner != NULL) {
                xTaskNotifyGive(generator.owner);
            }
        } else if (generator.running) {
            const test_data_step_t result = test_data_run_step(&generator.run, &io, generator.buffer,
                                                               generator.prepared.packet_size_bytes);
            if (result == TEST_DATA_WAITING || result == TEST_DATA_PROGRESS) {
                arm_wakeup(generator.run.next_ns);
            } else {
                generator.running = false;
                if (result == TEST_DATA_ERROR) {
                    ESP_LOGE(TAG, "Packet generation stopped: invalid packet or sequence limit");
                }
            }
        }
        xSemaphoreGive(generator.lock);
    }
}

esp_err_t test_generator_init(void)
{
    if (generator.lock != NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    generator.lock = xSemaphoreCreateMutex();
    if (generator.lock == NULL) {
        return ESP_ERR_NO_MEM;
    }
    const esp_timer_create_args_t timer_args = {
        .callback = timer_elapsed, .dispatch_method = ESP_TIMER_TASK, .name = "test_data",
    };
    esp_err_t err = esp_timer_create(&timer_args, &generator.timer);
    if (err == ESP_OK) {
        if (xTaskCreate(worker_task, "test_data", 4096, NULL, 6, &generator.worker) == pdPASS) {
            return ESP_OK;
        }
        esp_timer_delete(generator.timer);
        generator.timer = NULL;
        err = ESP_ERR_NO_MEM;
    }
    vSemaphoreDelete(generator.lock);
    generator.lock = NULL;
    return err;
}

bool test_generator_attach(int socket_fd, client_endpoint_t server, uint8_t tag, TaskHandle_t owner)
{
    if (socket_fd < 0 || server.ipv4 == 0 || server.port != PROTOCOL_SERVER_PORT || !take_lock()) {
        return false;
    }
    const bool idle = generator.buffer == NULL && !generator.finish_requested && !generator.completed;
    if (idle) {
        generator.socket_fd = socket_fd;
        generator.server = server;
        generator.tag = tag;
        generator.owner = owner;
    }
    xSemaphoreGive(generator.lock);
    return idle;
}

client_configure_result_t test_generator_configure(void *context, const protocol_start_test_t *config)
{
    (void)context;
    if (!test_data_config_supported(config)) {
        return CLIENT_CONFIG_UNSUPPORTED;
    }
    if (!take_lock()) {
        return CLIENT_CONFIG_FAILED;
    }
    client_configure_result_t result = CLIENT_CONFIG_FAILED;
    if (generator.socket_fd >= 0 && generator.buffer == NULL && !generator.completed) {
        generator.buffer = malloc(config->packet_size_bytes);
        if (generator.buffer != NULL) {
            generator.prepared = *config;
            generator.run = (test_data_run_t){0};
            result = CLIENT_CONFIGURED;
        }
    }
    xSemaphoreGive(generator.lock);
    return result;
}

bool test_generator_start(void *context, const protocol_start_test_t *config, uint64_t end_deadline_ns)
{
    (void)context;
    if (config == NULL || !take_lock()) {
        return false;
    }
    const protocol_start_test_t *prepared = &generator.prepared;
    const bool start = generator.buffer != NULL && !generator.started && !generator.finish_requested &&
        config->start_time_ns == prepared->start_time_ns && config->packet_rate_hz == prepared->packet_rate_hz &&
        config->duration_s == prepared->duration_s && config->packet_size_bytes == prepared->packet_size_bytes &&
        test_data_run_start(&generator.run, prepared, generator.tag, end_deadline_ns);
    if (start) {
        generator.started = true;
        generator.running = true;
        xTaskNotifyGive(generator.worker);
    }
    xSemaphoreGive(generator.lock);
    return start;
}

bool test_generator_stop(void *context)
{
    (void)context;
    if (!take_lock()) {
        return false;
    }
    const bool prepared = generator.buffer != NULL || generator.completed;
    if (prepared && !generator.completed && !generator.finish_requested) {
        generator.finish_requested = true;
        xTaskNotifyGive(generator.worker);
    }
    xSemaphoreGive(generator.lock);
    return prepared;
}

bool test_generator_take_event(client_event_t *event)
{
    if (event == NULL || !take_lock()) {
        return false;
    }
    const bool pending = generator.event_pending;
    if (pending) {
        *event = (client_event_t){.type = CLIENT_EVENT_GENERATOR_DONE,
                                  .data.final_counters = generator.run.counters};
        generator.event_pending = false;
    }
    xSemaphoreGive(generator.lock);
    return pending;
}

bool test_generator_reset(void)
{
    if (!take_lock()) {
        return false;
    }
    esp_timer_stop(generator.timer);
    generator.started = false;
    generator.running = false;
    generator.finish_requested = false;
    generator.completed = false;
    generator.event_pending = false;
    generator.run = (test_data_run_t){0};
    generator.prepared = (protocol_start_test_t){0};
    free(generator.buffer);
    generator.buffer = NULL;
    xSemaphoreGive(generator.lock);
    return true;
}
