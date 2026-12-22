/* lwIP's platform glue for Apple platforms (and the development host). */
#ifndef MR_VPN_ARCH_CC_H
#define MR_VPN_ARCH_CC_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/time.h>

#define LWIP_RAND() ((u32_t)arc4random())

void mr_vpn_lwip_assert(const char *message, const char *file, int line);

/* Only with MR_VPN_LWIP_DEBUG (lwipopts.h). */
#define LWIP_PLATFORM_DIAG(x) do { printf x; } while (0)
#define LWIP_PLATFORM_ASSERT(x) mr_vpn_lwip_assert((x), __FILE__, __LINE__)

#endif
