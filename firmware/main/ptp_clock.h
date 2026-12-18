#ifndef AURORA_PTP_CLOCK_H
#define AURORA_PTP_CLOCK_H

#include <stdbool.h>
#include <stdint.h>

/* Internal writer API; consumers use ptp.h. */
void ptp_clock_reset(void);
bool ptp_clock_set_offset(int64_t offset_ns);

#endif
