#include "ptp_clock.h"
#include "ptp.h"

#include "esp_timer.h"
#include "freertos/FreeRTOS.h"

#define NS_PER_US INT64_C(1000)

static portMUX_TYPE clock_lock = portMUX_INITIALIZER_UNLOCKED;
static struct {
    int64_t ptp_ref_ns;
    int64_t local_ref_us;
    bool synchronized;
} ptp_clock;

void ptp_clock_reset(void)
{
    portENTER_CRITICAL(&clock_lock);
    ptp_clock.synchronized = false;
    portEXIT_CRITICAL(&clock_lock);
}

bool ptp_clock_set_offset(int64_t offset_ns)
{
    const int64_t local_us = esp_timer_get_time();
    if (local_us < 0 || local_us > INT64_MAX / NS_PER_US) {
        return false;
    }
    const int64_t local_ns = local_us * NS_PER_US;
    if (offset_ns > INT64_MAX - local_ns) {
        return false;
    }

    portENTER_CRITICAL(&clock_lock);
    ptp_clock.ptp_ref_ns = local_ns + offset_ns;
    ptp_clock.local_ref_us = local_us;
    ptp_clock.synchronized = true;
    portEXIT_CRITICAL(&clock_lock);
    return true;
}

bool ptp_is_synchronized(void)
{
    portENTER_CRITICAL(&clock_lock);
    const bool ready = ptp_clock.synchronized;
    portEXIT_CRITICAL(&clock_lock);
    return ready;
}

bool ptp_now_ns(int64_t *now_ns)
{
    if (now_ns == NULL) {
        return false;
    }
    portENTER_CRITICAL(&clock_lock);
    const bool ready = ptp_clock.synchronized;
    const int64_t ptp_ref_ns = ptp_clock.ptp_ref_ns;
    const int64_t local_ref_us = ptp_clock.local_ref_us;
    portEXIT_CRITICAL(&clock_lock);
    if (!ready) {
        return false;
    }
    const int64_t local_us = esp_timer_get_time();
    if (local_us < local_ref_us || local_us - local_ref_us > INT64_MAX / NS_PER_US) {
        return false;
    }
    const int64_t elapsed_ns = (local_us - local_ref_us) * NS_PER_US;
    if (ptp_ref_ns > INT64_MAX - elapsed_ns) {
        return false;
    }
    *now_ns = ptp_ref_ns + elapsed_ns;
    return true;
}
