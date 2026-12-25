/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _PANEL_SAMSUNG_S6E3HA1_H
#define _PANEL_SAMSUNG_S6E3HA1_H

#include <linux/types.h>

#define S6E3HA1_MTP_LEN		87	/* C8h */
#define S6E3HA1_LEVELS		63	/* 2 ... 300 nit, then 400 nit (HBM) */
#define S6E3HA1_HBM_LEVEL	(S6E3HA1_LEVELS - 1)
#define S6E3HA1_CA_LEN		33	/* CAh gamma parameters */

/* everything the panel needs for one brightness level */
struct s6e3ha1_level {
	u16 nits;
	u8 ca[S6E3HA1_CA_LEN];	/* gamma */
	u8 aor[2];		/* B2h: AMOLED off ratio (AID) */
	u8 elvss;		/* B6h 2nd parameter, ACL off */
	u8 elvss_acl;		/* the same with ACL on */
};

int s6e3ha1_dimming_build(const u8 *mtp, struct s6e3ha1_level *levels);

#endif
