/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef P105_BLACKBOX_H
#define P105_BLACKBOX_H

void bb_init(void);		/* after stdio init: scan/erase the log, hook stdio */
void bb_poll(void);		/* call often from the main loop: rate-limited flush */
void bb_flush_now(void);	/* before a reboot */
void __attribute__((noreturn)) bb_panic(const char *fmt, ...);

#endif
