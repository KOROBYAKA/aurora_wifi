#ifndef AURORA_PTP_H
#define AURORA_PTP_H

#include <stdbool.h>
#include <stdint.h>

/* Call init/start/stop from one lifecycle owner. Returns ESP_OK on success. */
int ptp_init(void);
int ptp_start(void);
int ptp_stop(void);

/* Request an asynchronous refresh; the task skips busy or stale exchanges. */
int ptp_resync(void);

/* Safe to call from other tasks. Timestamps use the master's time domain. */
bool ptp_is_synchronized(void);
bool ptp_now_ns(int64_t *now_ns);

#endif
