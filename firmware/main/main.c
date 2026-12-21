#include "esp_err.h"
#include "config.h"
#include "networking.h"
#include "protocol_adapter.h"
#include "ptp.h"
#include "test_generator.h"

void app_main(void)
{
    if (!wifi_init_sta()) {
        return;
    }

    ESP_ERROR_CHECK(ptp_init());
    ESP_ERROR_CHECK(test_generator_init());
    ESP_ERROR_CHECK_WITHOUT_ABORT(protocol_adapter_start(net_config.server_ip, net_config.sta_tag));
}
