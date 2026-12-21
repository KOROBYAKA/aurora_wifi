#ifndef AURORA_TEST_GENERATOR_H
#define AURORA_TEST_GENERATOR_H

#include "client.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

/* Initialize once at boot. The worker and its timer persist across experiments. */
esp_err_t test_generator_init(void);

/* Call from the client adapter's task while idle. The socket remains adapter-owned;
 * it must stay open until a successful reset or until the adapter takes the final event.
 * If owner is non-NULL, its default task notification is used as a completion wakeup.
 */
bool test_generator_attach(int socket_fd, client_endpoint_t server, uint8_t tag, TaskHandle_t owner);

/* Signatures for client_ops_t. context is unused: this firmware runs a single STA. */
client_configure_result_t test_generator_configure(void *context, const protocol_start_test_t *config);
bool test_generator_start(void *context, const protocol_start_test_t *config, uint64_t end_deadline_ns);
bool test_generator_stop(void *context);

/* The adapter dispatches the returned event after the current FSM call returns. */
bool test_generator_take_event(client_event_t *event);

/* Synchronously discard the experiment and undelivered completion (REINIT).
 * If this returns false, do not release or replace the borrowed socket yet.
 */
bool test_generator_reset(void);

#endif
