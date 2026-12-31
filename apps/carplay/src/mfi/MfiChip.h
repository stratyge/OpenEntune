/* cp-app: MFi authentication chip driver for 13TDANNA-DA01 (/dev/spi0).
 * SPDX-License-Identifier: GPL-3.0-only
 */
#ifndef CP_APP_MFI_CHIP_H
#define CP_APP_MFI_CHIP_H

#ifdef __cplusplus
extern "C" {
#endif

/* Reference-compatible chip API used by iAP2 and AirPlay. */
int acp_open(void);
int acp_cert(const unsigned char **cert, unsigned *n);
int acp_sign(const unsigned char *challenge, unsigned clen,
             unsigned char *sig, unsigned *slen);
int acp_major(void);

/* Self-verification result of the last acp_sign(): 1 = fits cert,
 * 0 = does not fit, -1 = not checked. */
int mfi_last_fit(void);
/* 1 once the chip could not be opened, read or made to sign. */
int mfi_failed(void);
/* Registers 0..3 (versions) and the 4-byte device id. */
int mfi_identity(unsigned char out[8]);
/* Hand the chip back in the power state it was found in. */
void mfi_shutdown(void);

#ifdef __cplusplus
}
#endif

#endif
