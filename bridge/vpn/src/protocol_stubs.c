/* Until the protocols are written: refuse cleanly. */
#include "vpn_internal.h"

static int refuse(mr_vpn_tunnel *tunnel) {
    mr_vpn_tunnel_fail(tunnel, MR_VPN_FAILURE_UNSUPPORTED, "not yet");
    return -1;
}
static void no_fds(mr_vpn_tunnel *tunnel, mr_vpn_poll_set *set) { (void)tunnel; (void)set; }
static int64_t never(mr_vpn_tunnel *tunnel) { (void)tunnel; return MR_VPN_FOREVER; }
static void no_time(mr_vpn_tunnel *tunnel, int64_t now) { (void)tunnel; (void)now; }

#ifndef MR_VPN_HAVE_OPENVPN
const mr_vpn_protocol_ops mr_vpn_openvpn_ops = {"openvpn", refuse, no_fds, never, no_time, NULL, NULL, NULL};
#endif
#ifndef MR_VPN_HAVE_SOFTETHER
const mr_vpn_protocol_ops mr_vpn_softether_ops = {"softether", refuse, no_fds, never, no_time, NULL, NULL, NULL};
#endif
