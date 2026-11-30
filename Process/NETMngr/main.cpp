/**
* BSD 2-Clause License
*
* Copyright (c) 2023-2024, Manas Kamal Choudhury
* All rights reserved.
*
* Redistribution and use in source and binary forms, with or without
* modification, are permitted provided that the following conditions are met:
*
* 1. Redistributions of source code must retain the above copyright notice, this
*    list of conditions and the following disclaimer.
*
* 2. Redistributions in binary form must reproduce the above copyright notice,
*    this list of conditions and the following disclaimer in the documentation
*    and/or other materials provided with the distribution.
*
* THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
* AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
* IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
* DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE
* FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
* DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
* SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
* CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
* OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
* OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
*
**/

#include <stdint.h>
#include <_xeneva.h>
#include <stdio.h>
#include <sys/_keproc.h>
#include <sys/_kefile.h>
#include <sys/iocodes.h>
#include <string.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/_ketime.h>
#include <sys/ctrlsettings.h>

/*
 * ===========================================================================
 * TODO: Interact with multiple Network Interfaces installed in the system
 * and obtain IP addresses for each interfaces, currently the system have only
 * driver for e1000 based cards, so we are manually opening it and obtaining
 * IP address for it and adding it to the kernel route table
 * ===========================================================================
 */

#define htonl(l)                                                                                   \
	((((l) & 0xFF) << 24) | (((l) & 0xFF00) << 8) | (((l) & 0xFF0000) >> 8) |                      \
	 (((l) & 0xFF000000) >> 24))
#define htons(s) ((((s) & 0xFF) << 8) | (((s) & 0xFF00) >> 8))
#define ntohl(l) htonl((l))
#define ntohs(s) htons((s))

#pragma pack(push, 1)
__declspec(align(2)) typedef struct _ethernet_ {
	uint8_t dest[6];
	uint8_t src[6];
	uint16_t typeLen;
	uint8_t payload[];
} Ethernet;
#pragma pack(pop)

#pragma pack(push, 1)
__declspec(align(2)) typedef struct _ipv4pack_ {
	uint8_t version_ihl;
	uint8_t dscp_ecn;
	uint16_t length;
	uint16_t ident;
	uint16_t flags_fragment;
	uint8_t ttl;
	uint8_t protocol;
	uint16_t checksum;
	uint32_t source;
	uint32_t destination;
	uint8_t payload[];
} IPV4;
#pragma pack(pop)

#pragma pack(push, 1)
__declspec(align(2)) typedef struct _udp_pack_ {
	uint16_t sourcePort;
	uint16_t destinationPort;
	uint16_t length;
	uint16_t checksum;
	uint8_t payload[];
} UDPPack;
#pragma pack(pop)

#pragma pack(push, 1)
_declspec(align(2)) typedef struct _dhcp_pack_ {
	uint8_t op;
	uint8_t htype;
	uint8_t hlen;
	uint8_t hops;
	uint32_t xid;
	uint16_t secs;
	uint16_t flags;
	uint32_t ciaddr;
	uint32_t yiaddr;
	uint32_t siaddr;
	uint32_t giaddr;
	uint8_t chaddr[16];
	uint8_t sname[64];
	uint8_t file[128];
	uint32_t magic;
	uint8_t options[];
} DHCPPack;

#define IPV4_PROT_UDP 17
#define DHCP_MAGIC	  0x63825363

uint16_t calculate_ipv4_checksum(IPV4* p) {
	uint32_t sum = 0;
	uint16_t* s = (uint16_t*)p;
	for (int i = 0; i < 10; ++i)
		sum += ntohs(s[i]);

	if (sum > 0xFFFF)
		sum = (sum >> 16) + (sum & 0xFFFF);

	return ~(sum & 0xFFFF) & 0xFFFF;
}

uint32_t xid = 0x1337;
uint8_t mac[6];

/* For testing Purpose, impplemented DHCP discovery message */
Ethernet* fillDHCP(uint8_t* payload, size_t payload_sz) {
	DHCPPack* dpack = (DHCPPack*)malloc(sizeof(DHCPPack));
	memset(dpack, 0, sizeof(DHCPPack));
	dpack->op = 1;
	dpack->htype = 1;
	dpack->hlen = 6;
	dpack->hops = 0;
	dpack->xid = htonl(xid);
	dpack->secs = 0;
	dpack->flags = 0;
	dpack->ciaddr = 0;
	dpack->yiaddr = 0;
	dpack->siaddr = 0;
	dpack->giaddr = 0;
	dpack->chaddr[0] = mac[0];
	dpack->chaddr[1] = mac[1];
	dpack->chaddr[2] = mac[2];
	dpack->chaddr[3] = mac[3];
	dpack->chaddr[4] = mac[4];
	dpack->chaddr[5] = mac[5];
	dpack->magic = htonl(DHCP_MAGIC);

	UDPPack* udp = (UDPPack*)malloc(sizeof(UDPPack) + sizeof(DHCPPack) + payload_sz);
	memset(udp, 0, sizeof(UDPPack) + sizeof(DHCPPack) + payload_sz);
	udp->sourcePort = htons(68);
	udp->destinationPort = htons(67);
	udp->length = htons((sizeof(UDPPack) + sizeof(DHCPPack) + payload_sz));
	udp->checksum = 0;
	memcpy(udp->payload, dpack, sizeof(DHCPPack));
	memcpy(udp->payload + sizeof(DHCPPack), payload, payload_sz);
	free(dpack);

	IPV4* ip = (IPV4*)malloc(sizeof(IPV4) + sizeof(UDPPack) + sizeof(DHCPPack) + payload_sz);
	ip->version_ihl = ((0x4 << 4) | (0x5 << 0));
	ip->dscp_ecn = 0;
	ip->length = htons(sizeof(IPV4) + sizeof(UDPPack) + sizeof(DHCPPack) + payload_sz);
	ip->ident = htons(1);
	ip->flags_fragment = 0;
	ip->ttl = 0x40;
	ip->protocol = IPV4_PROT_UDP;
	ip->checksum = 0;
	ip->source = htonl(0);
	ip->destination = htonl(0xFFFFFFFF);
	ip->checksum = htons(calculate_ipv4_checksum(ip));
	memcpy(ip->payload, udp, sizeof(UDPPack) + sizeof(DHCPPack) + payload_sz);
	free(udp);
	Ethernet* eth = (Ethernet*)malloc(sizeof(Ethernet) + sizeof(DHCPPack) + sizeof(UDPPack) +
									  sizeof(IPV4) + payload_sz);

	eth->dest[0] = 0xFF;
	eth->dest[1] = 0xFF;
	eth->dest[2] = 0xFF;
	eth->dest[3] = 0xFF;
	eth->dest[4] = 0xFF;
	eth->dest[5] = 0xFF;
	eth->src[0] = mac[0];
	eth->src[1] = mac[1];
	eth->src[2] = mac[2];
	eth->src[3] = mac[3];
	eth->src[4] = mac[4];
	eth->src[5] = mac[5];
	eth->typeLen = htons(0x0800);
	memcpy(eth->payload, ip, sizeof(IPV4) + sizeof(UDPPack) + sizeof(DHCPPack) + payload_sz);
	free(ip);
	return eth;
}

/*
 * ClearDHCP -- clear up previously allocated
 * dhcp packet
 */
void ClearDHCP(Ethernet* eth) {
	free(eth);
}

ssize_t socket_receive(int sockfd, void* buf, size_t len, int flags) {
	iovec _io;
	_io.iov_base = (void*)buf;
	_io.iov_len = len;

	msghdr _hdr;
	_hdr.msg_name = NULL;
	_hdr.msg_namelen = 0;
	_hdr.msg_iov = &_io;
	_hdr.msg_iovlen = 1;
	_hdr.msg_control = NULL;
	_hdr.msg_controllen = 0;
	_hdr.msg_flags = 0;
	return receive(sockfd, &_hdr, flags);
}
ssize_t socket_send(int sockfd, const void* buf, size_t len, int flags) {
	iovec _io;
	_io.iov_base = (void*)buf;
	_io.iov_len = len;

	msghdr _hdr;
	_hdr.msg_name = NULL;
	_hdr.msg_namelen = 0;
	_hdr.msg_iov = &_io;
	_hdr.msg_iovlen = 1;
	_hdr.msg_control = NULL;
	_hdr.msg_controllen = 0;
	_hdr.msg_flags = 0;

	return send(sockfd, &_hdr, flags);
}
ssize_t socket_sendto(
	int sockfd, const void* buf, size_t len, int flags, sockaddr* dest_addr, socklen_t addrlen) {
	iovec io;
	io.iov_base = (void*)buf;
	io.iov_len = len;

	msghdr hdr;
	hdr.msg_name = (void*)dest_addr;
	hdr.msg_namelen = addrlen;
	hdr.msg_iov = &io;
	hdr.msg_iovlen = 1;
	hdr.msg_control = NULL;
	hdr.msg_controllen = 0;
	hdr.msg_flags = 0;
	return send(sockfd, &hdr, flags);
}
void ip_ntoa(uint32_t src_addr, char* out) {
	snprintf(out,
			 16,
			 "%d.%d.%d.%d ",
			 (src_addr & 0xFF000000) >> 24,
			 (src_addr & 0xFF0000) >> 16,
			 (src_addr & 0xFF00) >> 8,
			 (src_addr & 0xFF));
}

/*
* main -- main entry
*/
/* DHCP options are padded to this: 236 fixed + 4 magic + 60 = the 300
 * byte BOOTP minimum some servers insist on */
#define DHCP_OPT_LEN 60
#define DHCP_RESEND_POLLS 30 /* x 100 ms */
#define DHCP_MAX_SENDS 6

static uint32_t dhcp_offered;
static uint32_t dhcp_server;

/* option 53 (message type) of a received packet, 0 if absent */
static uint8_t dhcp_msg_type(DHCPPack* dhcp, int optlen, uint32_t* server) {
	uint8_t* opt = dhcp->options;
	uint8_t type = 0;
	int i = 0;
	while (i < optlen && opt[i] != 255) {
		if (opt[i] == 0) {
			i++;
			continue;
		}
		if (i + 1 >= optlen)
			break;
		uint8_t t = opt[i], l = opt[i + 1];
		if (i + 2 + l > optlen)
			break;
		if (t == 53 && l >= 1)
			type = opt[i + 2];
		if (t == 54 && l == 4 && server)
			memcpy(server, &opt[i + 2], 4);
		i += 2 + l;
	}
	return type;
}

/* stage 1: DISCOVER; stage 2: REQUEST for the offered address */
static void dhcp_send(int sock_fd, int stage) {
	uint8_t payload[DHCP_OPT_LEN];
	int n = 0;
	memset(payload, 0, sizeof(payload));
	payload[n++] = 53;
	payload[n++] = 1;
	payload[n++] = stage == 1 ? 1 : 3;
	if (stage == 2) {
		payload[n++] = 50; /* requested address */
		payload[n++] = 4;
		memcpy(&payload[n], &dhcp_offered, 4);
		n += 4;
		if (dhcp_server) {
			payload[n++] = 54; /* server identifier (RFC 2131 SELECTING) */
			payload[n++] = 4;
			memcpy(&payload[n], &dhcp_server, 4);
			n += 4;
		}
	}
	payload[n++] = 55; /* parameters: subnet, router, DNS */
	payload[n++] = 3;
	payload[n++] = 1;
	payload[n++] = 3;
	payload[n++] = 6;
	payload[n++] = 255;
	Ethernet* eth = fillDHCP(payload, DHCP_OPT_LEN);
	uint32_t totalsz = sizeof(Ethernet) + sizeof(IPV4) + sizeof(UDPPack) + sizeof(DHCPPack) + DHCP_OPT_LEN;
	socket_send(sock_fd, eth, totalsz, 0);
	ClearDHCP(eth);
}

/**
 * @brief ControlNetworkParseAddress -- dotted IPv4 text to the NIC (wire)
 * byte order used by NET_SET_IPV4_ADDRESS
 * @return true for a valid address
 */
static bool ControlNetworkParseAddress(const char* text, uint32_t* out) {
	uint32_t part[4];
	int n = 0;
	const char* p = text;
	if (!p || !*p)
		return false;
	while (n < 4) {
		if (*p < '0' || *p > '9')
			return false;
		uint32_t v = 0;
		while (*p >= '0' && *p <= '9') {
			v = v * 10 + (uint32_t)(*p++ - '0');
			if (v > 255)
				return false;
		}
		part[n++] = v;
		if (n < 4) {
			if (*p != '.')
				return false;
			p++;
		}
	}
	if (*p)
		return false;
	*out = part[3] << 24 | part[2] << 16 | part[1] << 8 | part[0];
	return true;
}

/**
 * @brief ControlNetworkFormatAddress -- NIC byte order address to dotted text
 */
static void ControlNetworkFormatAddress(uint32_t addr, char* out, int cap) {
	snprintf(out, (size_t)cap, "%u.%u.%u.%u", addr & 0xFF, (addr >> 8) & 0xFF, (addr >> 16) & 0xFF, addr >> 24);
}

/**
 * @brief ControlNetworkApplyDns -- DNS servers chosen in Control replace the
 * ones from DHCP when the DNS mode is manual
 */
static void ControlNetworkApplyDns(int sock_fd) {
	const char* mode = ControlSettingsGet("net.dns.mode", "auto");
	if (strcmp(mode, "manual") != 0)
		return;
	char body[160];
	int len = 0;
	const char* keys[2] = { "net.dns.server1", "net.dns.server2" };
	for (int i = 0; i < 2; i++) {
		uint32_t addr = 0;
		if (!ControlNetworkParseAddress(ControlSettingsGet(keys[i], ""), &addr))
			continue;
		XEDNSEntry dns;
		dns.index = i + 1;
		dns.address = addr;
		_KeFileIoControl(sock_fd, SOCK_ADD_DNS_SERVER, &dns);
		char text[16];
		ControlNetworkFormatAddress(addr, text, sizeof(text));
		len += snprintf(body + len, sizeof(body) - (size_t)len, "nameserver %s\n", text);
	}
	if (!len)
		return;
	FILE* rf = fopen("/resolv.cnf", "w+");
	if (rf) {
		fwrite(body, 1, (size_t)len, rf);
		fclose(rf);
	}
	_KePrint("[netmngr]: manual DNS servers applied\r\n");
}

/**
 * @brief ControlNetworkApplySaved -- a static address saved in Control for
 * this interface replaces DHCP
 * @return true when the interface was configured statically
 */
static bool ControlNetworkApplySaved(int nic, int sock_fd, const char* ifname, XERouteEntry* rtentry) {
	char key[CONTROL_SETTINGS_KEY_MAX];
	snprintf(key, sizeof(key), "net.%s.mode", ifname);
	if (strcmp(ControlSettingsGet(key, "dhcp"), "static") != 0)
		return false;
	uint32_t addr = 0, mask = 0, gateway = 0;
	snprintf(key, sizeof(key), "net.%s.address", ifname);
	if (!ControlNetworkParseAddress(ControlSettingsGet(key, ""), &addr))
		return false;
	snprintf(key, sizeof(key), "net.%s.netmask", ifname);
	if (!ControlNetworkParseAddress(ControlSettingsGet(key, ""), &mask))
		mask = 0x00FFFFFF;
	snprintf(key, sizeof(key), "net.%s.gateway", ifname);
	ControlNetworkParseAddress(ControlSettingsGet(key, ""), &gateway);

	/* the connected route of the previous address goes away first */
	uint32_t oldAddr = 0, oldMask = 0;
	_KeFileIoControl(nic, NET_GET_IPV4_ADDRESS, &oldAddr);
	_KeFileIoControl(nic, NET_GET_SUBNET_MASK, &oldMask);
	if (oldAddr && oldMask && ((oldAddr & oldMask) != (addr & mask) || oldMask != mask)) {
		rtentry->dest = oldAddr & oldMask;
		rtentry->netmask = oldMask;
		_KeFileIoControl(sock_fd, SOCK_ROUTE_TABLE_DELETE, rtentry);
	}

	_KeFileIoControl(nic, NET_SET_IPV4_ADDRESS, &addr);
	_KeFileIoControl(nic, NET_SET_SUBNET_MASK, &mask);
	_KeFileIoControl(nic, NET_SET_GATEWAY_ADDRESS, &gateway);

	rtentry->dest = addr & mask;
	rtentry->netmask = mask;
	rtentry->ifaddress = addr;
	rtentry->gateway = 0;
	rtentry->flags = RTF_UP | RTF_CONNECTED;
	_KeFileIoControl(sock_fd, SOCK_ROUTE_TABLE_ADD, rtentry);
	if (gateway) {
		rtentry->dest = 0;
		rtentry->netmask = 0;
		rtentry->ifaddress = addr;
		rtentry->gateway = gateway;
		rtentry->flags = RTF_UP | RTF_GATEWAY;
		_KeFileIoControl(sock_fd, SOCK_ROUTE_TABLE_ADD, rtentry);
	}
	char text[16];
	ControlNetworkFormatAddress(addr, text, sizeof(text));
	_KePrint("[netmngr]: %s static address %s\r\n", ifname, text);
	return true;
}

/*
 * netmngr [ifname] -- DHCP for one interface. Without an argument it
 * configures virtio-net and stays resident (the QEMU flow, unchanged);
 * with one (netmngr wlan0, started after a Wi-Fi connect) it exits when
 * the lease is in or the server never answered
 */
int main(int argc, char* argv[]) {
	char ifname[16];
	char devpath[40];
	bool per_if = false;
	strcpy(ifname, "virtio-net");
	/* loaders differ in whether argv[0] is the program path: take the
	 * first argument that looks like an interface name */
	for (int i = 0; i < argc; i++) {
		const char* a = argv[i];
		size_t n = a ? strlen(a) : 0;
		if (!n || a[0] == '/' || a[0] == '-' || (n > 4 && !strcmp(a + n - 4, ".exe")) || n >= sizeof(ifname))
			continue;
		if (!strcmp(a, "netmngr"))
			continue;
		strcpy(ifname, a);
		per_if = true;
		break;
	}
	snprintf(devpath, sizeof(devpath), "/dev/net/%s", ifname);

	printf("\nNetwork Manager Started ...\n");
	_KePrint("[netmngr]: DHCP on %s \r\n", ifname);
	int nic = _KeOpenFile(devpath, FILE_OPEN_READ_ONLY);
	if (nic < 0) {
		printf("netmngr: %s is not open\n", devpath);
		_KePrint("[netmngr]: %s is not open \r\n", devpath);
		return 1;
	}
	_KeFileIoControl(nic, NET_GET_HARDWARE_ADDRESS, mac);

	int sock_fd = socket(AF_RAW, SOCK_RAW, 0);
	socket_setopt(sock_fd, SOL_SOCKET, SO_BINDTODEVICE, ifname, strlen(ifname) + 1);

	XERouteEntry* rtentry = (XERouteEntry*)malloc(sizeof(XERouteEntry));
	memset(rtentry, 0, sizeof(XERouteEntry));
	rtentry->ifname = (char*)malloc(16);
	strcpy(rtentry->ifname, ifname);

	/* a static address saved in Control skips DHCP */
	if (ControlNetworkApplySaved(nic, sock_fd, ifname, rtentry)) {
		ControlNetworkApplyDns(sock_fd);
		free(rtentry->ifname);
		free(rtentry);
		if (per_if) {
			_KeCloseFile(sock_fd);
			_KeCloseFile(nic);
			return 0;
		}
		while (1)
			_KeProcessSleep(5000);
	}

	/*
	 * virtnet.dll sets QEMU usernet addresses on the NIC; seed connected
	 * + default now so external traffic works even if DHCP RX is delayed.
	 */
	{
		uint32_t ifaddr = 0, gateway = 0, subnet = 0;
		_KeFileIoControl(nic, NET_GET_IPV4_ADDRESS, &ifaddr);
		_KeFileIoControl(nic, NET_GET_GATEWAY_ADDRESS, &gateway);
		_KeFileIoControl(nic, NET_GET_SUBNET_MASK, &subnet);
		if (ifaddr && subnet) {
			rtentry->dest = ifaddr & subnet;
			rtentry->netmask = subnet;
			rtentry->ifaddress = ifaddr;
			rtentry->gateway = 0;
			rtentry->flags = RTF_UP | RTF_CONNECTED;
			_KeFileIoControl(sock_fd, SOCK_ROUTE_TABLE_ADD, rtentry);
			_KePrint("[netmngr]: seeded connected route\r\n");
		}
		if (gateway) {
			rtentry->dest = 0;
			rtentry->netmask = 0;
			rtentry->ifaddress = ifaddr;
			rtentry->gateway = gateway;
			rtentry->flags = RTF_UP | RTF_GATEWAY;
			_KeFileIoControl(sock_fd, SOCK_ROUTE_TABLE_ADD, rtentry);
			_KePrint("[netmngr]: seeded default route via gateway\r\n");
		}
	}

	uint8_t stage = 1;
	xid = rand() ^ (uint32_t)_KeGetCurrentMS();
	dhcp_offered = 0;
	dhcp_server = 0;
	dhcp_send(sock_fd, stage);
	int sends = 1, quiet = 0;
	bool leased = false;

	uint8_t* buf = (uint8_t*)malloc(4096);

	uint8_t eth_broadcast[6];
	memset(eth_broadcast, 0xFF, 6);

	int timeout = 10000;
	while (timeout--) {
		int size = socket_receive(sock_fd, buf, 4096, 0);
		if (size <= 0) {
			/* 0 = empty queue; negative = transient -- keep polling, and
			 * repeat the last message: a radio link loses frames */
			_KeProcessSleep(100);
			if (++quiet >= DHCP_RESEND_POLLS) {
				quiet = 0;
				if (sends >= DHCP_MAX_SENDS) {
					_KePrint("[netmngr]: no answer from a DHCP server on %s \r\n", ifname);
					break;
				}
				dhcp_send(sock_fd, stage);
				sends++;
			}
			continue;
		}

		Ethernet* eth = (Ethernet*)buf;

		if (memcmp(eth->dest, mac, 6) && memcmp(eth->dest, eth_broadcast, 6))
			continue;
		if (ntohs(eth->typeLen) != 0x0800)
			continue;

		IPV4* ip = (IPV4*)&eth->payload;
		if (ip->protocol != IPV4_PROT_UDP)
			continue;
		UDPPack* udp = (UDPPack*)&ip->payload;
		int udp_port = ntohs(udp->destinationPort);

		if (udp_port != 68)
			continue;

		DHCPPack* dhcp = (DHCPPack*)&udp->payload;

		if (ntohl(dhcp->xid) != xid)
			continue;
		int optlen = size - (int)((uint8_t*)dhcp->options - buf);
		uint32_t server = 0;
		uint8_t type = dhcp_msg_type(dhcp, optlen, &server);

		if (stage == 1) {
			if (type != 2) /* OFFER */
				continue;
			dhcp_offered = dhcp->yiaddr;
			dhcp_server = server;
			_KePrint("DHCP offer received, requesting it \r\n");
			stage = 2;
			dhcp_send(sock_fd, stage);
			sends = 1;
			quiet = 0;
		} else if (stage == 2) {
			if (type == 6) { /* NAK: start over */
				_KePrint("[netmngr]: DHCP NAK, discovering again \r\n");
				stage = 1;
				dhcp_offered = 0;
				dhcp_server = 0;
				dhcp_send(sock_fd, stage);
				sends = 1;
				quiet = 0;
				continue;
			}
			if (type != 5) /* ACK */
				continue;
			char src_ip[16];
			ip_ntoa(ntohl(ip->source), src_ip);
			printf("DHCP Packet received from -> %s \r\n", src_ip);
			_KePrint("DHCP Packet received from -> %s \r\n", src_ip);
			uint32_t yiaddr = dhcp->yiaddr;
			uint32_t subnet = 0;
			uint32_t gateway = 0;
			char yiaddr_ip[16];
			ip_ntoa(ntohl(yiaddr), yiaddr_ip);
			_KeFileIoControl(nic, NET_SET_IPV4_ADDRESS, &yiaddr);
			printf("Interface address -> %s  %x\r\n", yiaddr_ip, yiaddr);
			_KePrint("[netmngr]: %s address %s \r\n", ifname, yiaddr_ip);
			/* check for gateway and subnet */
			uint8_t* opt = dhcp->options;
			uint8_t* opt_end = buf + size;
			while (opt < opt_end && *opt != 255) {
				if (*opt == 0) {
					opt++;
					continue;
				}
				uint8_t opt_type = *opt++;
				uint8_t len = *opt++;
				if (opt + len > opt_end)
					break;
				if (opt_type == 1) {
					/* subnet mask */
					memcpy(&subnet, opt, 4);
					char addr[16];
					ip_ntoa(ntohl(subnet), addr);
					_KeFileIoControl(nic, NET_SET_SUBNET_MASK, &subnet);
					printf("Subnet mask %s %x\n", addr, subnet);
					_KePrint("Subnet mask %s %x \n", addr, subnet);
				} else if (opt_type == 3) {
					/* gateway address — kernel installs 0/0 via ioctl */
					memcpy(&gateway, opt, 4);
					char addr[16];
					ip_ntoa(ntohl(gateway), addr);
					_KeFileIoControl(nic, NET_SET_GATEWAY_ADDRESS, &gateway);
					printf("Gateway : %s %x\n", addr, gateway);
					_KePrint("Gateway : %s - %x \r\n", addr, gateway);
				} else if (opt_type == 6) {
					/* DNS servers (option length is N*4) → kernel + /resolv.cnf.
					 * DHCP option 6 is authoritative; no public resolver is
					 * prepended, so offline/QEMU runs use what the network
					 * actually supplied. */
					int nservers = len / 4;
					int si;
					char resolv_body[256];
					int rlen = 0;
					FILE* rf;
					if (nservers > 3)
						nservers = 3;
					resolv_body[0] = '\0';
					rlen = snprintf(resolv_body,
									sizeof(resolv_body),
									"# Generated by netmngr (DHCP option 6)\n");
					if (rlen < 0)
						rlen = 0;
					for (si = 0; si < nservers; si++) {
						uint32_t ip_data;
						char addr[16];
						XEDNSEntry dns;
						int add;
						memcpy(&ip_data, opt + (si * 4), 4);
						ip_ntoa(ntohl(ip_data), addr);
						dns.index = si + 1;
						dns.address = ip_data;
						_KeFileIoControl(sock_fd, SOCK_ADD_DNS_SERVER, &dns);
						printf("DNS server %s\n", addr);
						_KePrint("DNS server %s \r\n", addr);
						add = snprintf(resolv_body + rlen,
									   sizeof(resolv_body) - (size_t)rlen,
									   "nameserver %s\n",
									   addr);
						if (add > 0)
							rlen += add;
					}
					rf = fopen("/resolv.cnf", "w+");
					if (rf) {
						fwrite(resolv_body, 1, (size_t)rlen, rf);
						fclose(rf);
						_KePrint("[netmngr]: wrote /resolv.cnf\r\n");
					} else {
						_KePrint("[netmngr]: failed to write /resolv.cnf\r\n");
					}
				}
				opt += len;
			}

			/*
			 * Connected + default with RTF_*. Kernel virtio ioctl
			 * already seeds these; still install via SOCK_ROUTE_TABLE_ADD
			 * so dumps work if the driver path did not run.
			 */
			if (subnet) {
				rtentry->dest = yiaddr & subnet;
				rtentry->netmask = subnet;
				rtentry->ifaddress = yiaddr;
				rtentry->gateway = 0;
				rtentry->flags = RTF_UP | RTF_CONNECTED;
				if (_KeFileIoControl(sock_fd, SOCK_ROUTE_TABLE_ADD, rtentry))
					_KePrint("[netmngr]: connected route add failed\r\n");
			}
			if (gateway) {
				rtentry->dest = 0;
				rtentry->netmask = 0;
				rtentry->ifaddress = yiaddr;
				rtentry->gateway = gateway;
				rtentry->flags = RTF_UP | RTF_GATEWAY;
				if (_KeFileIoControl(sock_fd, SOCK_ROUTE_TABLE_ADD, rtentry))
					_KePrint("[netmngr]: default route add failed\r\n");
			}
			{
				int n = _KeFileIoControl(sock_fd, SOCK_ROUTE_TABLE_GETNUMENTRY, 0);
				_KePrint("[netmngr]: route table entries = %d\r\n", n);
			}
			ControlNetworkApplyDns(sock_fd);
			leased = true;
			break;
		}
	}
	free(rtentry->ifname);
	free(rtentry);
	free(buf);

	if (per_if) {
		/* one shot: the Wi-Fi UI starts it again after the next connect */
		_KePrint("[netmngr]: %s %s \r\n", ifname, leased ? "configured" : "not configured");
		_KeCloseFile(sock_fd);
		_KeCloseFile(nic);
		return leased ? 0 : 1;
	}

	/*
	 * Stay resident so later DHCP refresh is possible and --term
	 * ping is not racing a daemon that already exited.
	 */
	_KePrint("[netmngr]: DHCP done (or timed out); daemon idle\r\n");
	while (1) {
		_KeProcessSleep(5000);
	}
}
