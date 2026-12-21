/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __LINUX_SOC_SAMSUNG_SEC_LOG_H
#define __LINUX_SOC_SAMSUNG_SEC_LOG_H

#include <linux/types.h>

#if IS_ENABLED(CONFIG_SAMSUNG_SEC_LOG_CONSOLE)
phys_addr_t sec_log_scratch(size_t *len);
#else
static inline phys_addr_t sec_log_scratch(size_t *len) { return 0; }
#endif

#endif
