/* cp-app: crash report and USB cleanup for fatal signals.
 * SPDX-License-Identifier: GPL-3.0-only
 */
#ifndef CP_APP_CRASH_H
#define CP_APP_CRASH_H

#ifdef __cplusplus
extern "C" {
#endif

/* Report SIGBUS/SIGSEGV/SIGILL/SIGFPE/SIGABRT on stdout, end USB transfers
 * still held by io-usb, then die from the same signal. */
void cp_crash_install(void);

#ifdef __cplusplus
}
#endif

#endif
