/* lwIP options for mr_vpn: one stack in the process, driven from the VPN
 * engine's single thread (NO_SYS), with every tunnel a netif of its own.
 * Connections are bound to their tunnel's netif, so two VPNs may use the
 * same addresses. */
#ifndef MR_VPN_LWIPOPTS_H
#define MR_VPN_LWIPOPTS_H

#define NO_SYS                          1
#define SYS_LIGHTWEIGHT_PROT            0
#define LWIP_SOCKET                     0
#define LWIP_NETCONN                    0
#define LWIP_TIMERS                     1

/* The heap, not pools: a few tunnels and connections, sized as they come. */
#define MEM_LIBC_MALLOC                 1
#define MEMP_MEM_MALLOC                 1
#define MEM_ALIGNMENT                   8
#define MEM_SIZE                        (4 * 1024 * 1024)
#define PBUF_POOL_SIZE                  256

#define LWIP_IPV4                       1
#define LWIP_IPV6                       1
#define LWIP_IPV6_MLD                   0
#define LWIP_IPV6_AUTOCONFIG            0
#define LWIP_IPV6_DHCP6                 0
#define LWIP_ICMP                       1
#define LWIP_RAW                        0
#define LWIP_UDP                        1
#define LWIP_TCP                        1
#define LWIP_DNS                        0  /* per tunnel: dns.c in mr_vpn */
#define LWIP_IGMP                       0
#define IP_REASSEMBLY                   1
#define IP_FRAG                         1
#define IPV6_FRAG_COPYHEADER            1

/* L2 tunnels (SoftEther, OpenVPN tap). */
#define LWIP_ARP                        1
#define LWIP_ETHERNET                   1
#define LWIP_DHCP                       1
#define LWIP_DHCP_DOES_ACD_CHECK        0
/* No lwIP DNS: the DHCP DNS servers go to the tunnel's own resolver
 * (softether.c). */
#define DHCP_ADD_EXTRA_REQUEST_OPTIONS  , 6
struct netif;
struct pbuf;
void mr_vpn_dhcp_option(struct netif *netif, unsigned char message_type, unsigned char option, unsigned char length,
                        struct pbuf *packet, unsigned short offset);
#define LWIP_HOOK_DHCP_PARSE_OPTION(netif, dhcp, state, msg, msg_type, option, len, pbuf, offset) \
    mr_vpn_dhcp_option((netif), (msg_type), (option), (len), (pbuf), (offset))
#define LWIP_ACD                        0
#define LWIP_AUTOIP                     0
#define ETHARP_SUPPORT_STATIC_ENTRIES   0

#define LWIP_SINGLE_NETIF               0
#define LWIP_NETIF_STATUS_CALLBACK      1
#define LWIP_NETIF_LINK_CALLBACK        1
#define LWIP_NETIF_HOSTNAME             1
#define LWIP_NUM_NETIF_CLIENT_DATA      1

/* TCP sized for a remote desktop's bursts over a VPN with latency. */
#define TCP_MSS                         1360
#define LWIP_WND_SCALE                  1
#define TCP_RCV_SCALE                   3
#define TCP_WND                         (256 * 1024)
#define TCP_SND_BUF                     (256 * 1024)
#define TCP_SND_QUEUELEN                ((4 * TCP_SND_BUF) / TCP_MSS)
#define TCP_SNDLOWAT                    (32 * 1024)
#define TCP_QUEUE_OOSEQ                 1
#define LWIP_TCP_SACK_OUT               1
#define LWIP_TCP_KEEPALIVE              1
#define TCP_LISTEN_BACKLOG              0
#define LWIP_TCP_TIMESTAMPS             0
#define MEMP_NUM_TCP_PCB                64
#define MEMP_NUM_TCP_SEG                (TCP_SND_QUEUELEN * 4)
#define MEMP_NUM_UDP_PCB                32

#define LWIP_STATS                      0
#define LWIP_STATS_DISPLAY              0
#define LWIP_PROVIDE_ERRNO              0
#define LWIP_ERRNO_STDINCLUDE           1
#define LWIP_TIMEVAL_PRIVATE            0
#define LWIP_CHKSUM_ALGORITHM           3
#define LWIP_DONT_PROVIDE_BYTEORDER_FUNCTIONS 1

#ifdef MR_VPN_LWIP_DEBUG
#define LWIP_DEBUG                      1
#define TCP_DEBUG                       LWIP_DBG_ON
#define NETIF_DEBUG                     LWIP_DBG_ON
#define DHCP_DEBUG                      LWIP_DBG_ON
#endif

#endif
