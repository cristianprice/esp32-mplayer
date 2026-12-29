#pragma once
/*
 * Serial debug console on the USB-Serial/JTAG port (the flashing port, also where the log goes). Reads one
 * command per line, so playback and Bluetooth can be driven and checked from a PC without touching the
 * screen. Type "help" for the list. Only built in when DIAG_CONSOLE is set (console.c).
 */

/* Starts the console task (does nothing when DIAG_CONSOLE is 0). Call once, after audio and Bluetooth. */
void console_start(void);
