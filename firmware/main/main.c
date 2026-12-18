#include "esp_err.h"
#include "networking.h"
#include "ptp.h"

void app_main(void)
{
    if (!wifi_init_sta()) {
        return;
    }

    ESP_ERROR_CHECK(ptp_init());
    ESP_ERROR_CHECK(ptp_start());
}
