/* Keeps the PS2's received frames off a cache line they must not share (ps2sdk issue #980).
 *
 * The IOP DMAs each received frame into the payload of a pbuf from lwIP's PBUF_POOL, while the EE writes
 * the next pbuf's header in its data cache; when that dirty line is written back it overwrites whatever
 * part of the frame reached into it. ps2sdk's lwIP 2.2.1 build aligns the pool to 16 bytes, not to the
 * EE's 64-byte cache line, and does not check TCP checksums: the last bytes of a full-size frame (26 with
 * one layout) were corrupted now and then. lwIP advertises its TCP MSS from the interface MTU, so an MTU
 * that keeps every frame short of the next pbuf header's cache line avoids it. With the pool laid out on
 * cache lines (patches/ps2sdk-ps2ip-cache-line.patch) that is the full 1500, and nothing changes.
 *
 * Compiled by tools/build-ps2ip.sh with lwIP's own headers and the flags libps2ip was built with, into
 * libps2ip.a: ps2sdk's public tcpip.h declares struct netif with other offsets than the library's. */
#include "lwip/netif.h"
#include "lwip/pbuf.h"
#include "lwip/memp.h"
#include "lwip/priv/memp_priv.h"

#define EE_CACHE_LINE 64
#define ETH_HEADER 14

/* the largest MTU whose frames end before the cache line of the next pool pbuf's header */
static int safe_mtu(void)
{
	const struct memp_desc *pool = memp_pools[MEMP_PBUF_POOL];
	uintptr_t first = (uintptr_t)LWIP_MEM_ALIGN(pool->base);       /* as memp_init_pool() lays it out */
	uintptr_t payload = first + LWIP_MEM_ALIGN_SIZE(sizeof(struct pbuf)); /* as pbuf_alloc(PBUF_RAW) */
	uintptr_t next_header = first + pool->size;
	uintptr_t line = next_header & ~(uintptr_t)(EE_CACHE_LINE - 1);
	int mtu = (int)(line - payload) - ETH_HEADER;

	return mtu < 1500 ? mtu : 1500;
}

/* Sets the interface's MTU (call once the interface is up, before any connection). Returns it, or -1. */
int ps2ip_set_safe_mtu(const char *ifname)
{
	struct netif *netif = netif_find(ifname);

	if (!netif)
		return -1;
	netif->mtu = (u16_t)safe_mtu();
	return netif->mtu;
}
