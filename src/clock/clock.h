#pragma once
/* Wall-clock time: time zone setup and SNTP synchronisation over Wi-Fi. */
#include <stdbool.h>

/* Sets the local time zone. Call once at start-up. */
void clock_init(void);

/* Starts (once) the SNTP client. Called when the network gets an IP address. */
void clock_sync_start(void);

/* True once the time has been set from the network (before that the clock shows 1970). */
bool clock_valid(void);
