/**
* BSD 2-Clause License
*
* Copyright (c) 2026, Manas Kamal Choudhury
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

/*
 * ctrlnetwork.cpp -- Network page: state of every interface, DHCP or a
 * static address for the wired interface, DNS servers.
 *
 * The configuration is stored in the settings store and applied by netmngr,
 * which reads the same keys at boot:
 *
 *   net.<if>.mode      dhcp | static
 *   net.<if>.address   net.<if>.netmask   net.<if>.gateway
 *   net.dns.mode       auto | manual
 *   net.dns.server1    net.dns.server2
 */

#include "ctrl.h"
#include <stdio.h>
#include <string.h>
#include <sys/_kefile.h>
#include <sys/_keproc.h>
#include <sys/iocodes.h>
#include <sys/socket.h>
#include <sys/_kenet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <sys/ctrlsettings.h>

#define NET_MAX_IFACES	 6
#define NET_INFO_ROW	 38
#define NET_REFRESH_MS	 2000

typedef struct _net_iface_ {
	char name[16];
	bool wireless;
	uint8_t mac[6];
	int link;
	uint32_t address;
	uint32_t netmask;
	uint32_t gateway;
} NetIface;

static ControlPage netPage;
static NetIface netIfaces[NET_MAX_IFACES];
static int netIfaceCount;
static int netWired = -1; /* index of the interface the configuration applies to */
static bool netDhcp = true;
static bool netDnsAuto = true;
static uint32_t netDns[2];
static char netMessage[96];
static uint64_t netLastRefresh;

static ChOnOffButton* netDhcpSwitch;
static ControlField* netAddressField;
static ControlField* netMaskField;
static ControlField* netGatewayField;
static ChButton* netApplyButton;
static ChOnOffButton* netDnsSwitch;
static ControlField* netDns1Field;
static ControlField* netDns2Field;
static ChButton* netDnsApplyButton;

/**
 * @brief ControlNetFormat -- NIC byte order address to dotted text
 */
static void ControlNetFormat(uint32_t addr, char* out, int cap) {
	if (!addr) {
		snprintf(out, cap, "Not set");
		return;
	}
	snprintf(out, cap, "%u.%u.%u.%u", addr & 0xFF, (addr >> 8) & 0xFF, (addr >> 16) & 0xFF, addr >> 24);
}

/**
 * @brief ControlNetParse -- dotted text to NIC byte order
 * @return true for a valid address
 */
static bool ControlNetParse(const char* text, uint32_t* out) {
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
 * @brief ControlNetGateway -- router of an interface, from its default route
 */
static uint32_t ControlNetGateway(int sock, const char* ifname, uint32_t ifaddr) {
	int count = _KeFileIoControl(sock, SOCK_ROUTE_TABLE_GETNUMENTRY, 0);
	for (int i = 0; i < count && i < 64; i++) {
		XERouteEntry entry;
		XERouteEntryInfo info;
		char name[32];
		memset(&entry, 0, sizeof(entry));
		memset(name, 0, sizeof(name));
		entry.ifname = name;
		info.index = i;
		info.route_entry = &entry;
		if (_KeFileIoControl(sock, SOCK_ROUTE_TABLE_GETENTRY, &info))
			continue;
		if (entry.dest == 0 && entry.netmask == 0 && entry.gateway &&
			(!strcmp(name, ifname) || (ifaddr && entry.ifaddress == ifaddr)))
			return entry.gateway;
	}
	return 0;
}

/**
 * @brief ControlNetReadDns -- current DNS servers from the kernel
 */
static void ControlNetReadDns() {
	netDns[0] = netDns[1] = 0;
	int sock = socket(AF_INET, SOCK_DGRAM, 0);
	if (sock < 0)
		return;
	for (int i = 0; i < 2; i++) {
		XEDNSEntry e;
		e.index = i + 1;
		e.address = 0;
		if (_KeFileIoControl(sock, SOCK_GET_DNS_SERVER, &e) == 0)
			netDns[i] = e.address;
	}
	_KeCloseFile(sock);
}

/**
 * @brief ControlNetScan -- every network interface and its state. The
 * interface table comes from the kernel snapshot (_KeGetIfAddrs), which
 * needs no access to the network device nodes.
 */
static void ControlNetScan() {
	static XeIfAddrInfo records[XE_IFADDR_MAX];
	netIfaceCount = 0;
	int n = _KeGetIfAddrs(records, XE_IFADDR_MAX);
	int sock = socket(AF_INET, SOCK_DGRAM, 0);
	for (int i = 0; i < n && netIfaceCount < NET_MAX_IFACES; i++) {
		XeIfAddrInfo* r = &records[i];
		r->ifa_name[XE_IFNAME_MAX - 1] = 0;
		if (!r->ifa_name[0] || (r->ifa_flags & IFF_LOOPBACK) || !strcmp(r->ifa_name, "lo"))
			continue;
		/* one adapter can be listed under two names (an alias with the
		 * same hardware address): the name the default route uses is kept */
		static const uint8_t noMac[6] = { 0 };
		bool hasMac = memcmp(r->ifa_mac, noMac, 6) != 0;
		int same = -1;
		for (int j = 0; j < netIfaceCount; j++)
			if (!strcmp(netIfaces[j].name, r->ifa_name) || (hasMac && !memcmp(netIfaces[j].mac, r->ifa_mac, 6)))
				same = j;
		uint32_t gw = sock >= 0 ? ControlNetGateway(sock, r->ifa_name, 0) : 0;
		if (same >= 0) {
			if (gw && netIfaces[same].gateway != gw) {
				snprintf(netIfaces[same].name, sizeof(netIfaces[same].name), "%s", r->ifa_name);
				netIfaces[same].gateway = gw;
			}
			continue;
		}
		NetIface* f = &netIfaces[netIfaceCount++];
		memset(f, 0, sizeof(NetIface));
		snprintf(f->name, sizeof(f->name), "%s", r->ifa_name);
		f->wireless = !strncmp(f->name, "wlan", 4);
		memcpy(f->mac, r->ifa_mac, 6);
		f->link = r->ifa_link;
		f->address = r->ifa_addr4;
		f->netmask = r->ifa_netmask4;
		f->gateway = gw;
	}
	/* a route registered under another name still matches by address */
	for (int i = 0; i < netIfaceCount && sock >= 0; i++)
		if (!netIfaces[i].gateway && netIfaces[i].address)
			netIfaces[i].gateway = ControlNetGateway(sock, "", netIfaces[i].address);
	if (sock >= 0)
		_KeCloseFile(sock);
	netWired = -1;
	for (int i = 0; i < netIfaceCount; i++) {
		if (!netIfaces[i].wireless) {
			netWired = i;
			break;
		}
	}
	ControlNetReadDns();
}

/**
 * @brief ControlNetKey -- settings key for the configured interface
 */
static void ControlNetKey(char* out, int cap, const char* field) {
	snprintf(out, cap, "net.%s.%s", netWired >= 0 ? netIfaces[netWired].name : "eth0", field);
}

/**
 * @brief ControlNetRunManager -- start netmngr for the wired interface, it
 * applies the saved mode (static address or DHCP) and exits
 */
static void ControlNetRunManager() {
	if (netWired < 0)
		return;
	if (!ControlStartNetManager(netIfaces[netWired].name))
		snprintf(netMessage, sizeof(netMessage), "netmngr could not be started");
}

/**
 * @brief ControlNetFillFields -- put the saved or current values in the fields
 */
static void ControlNetFillFields() {
	char key[CONTROL_SETTINGS_KEY_MAX], text[20];
	NetIface* n = netWired >= 0 ? &netIfaces[netWired] : NULL;
	ControlNetKey(key, sizeof(key), "address");
	const char* v = ControlSettingsGet(key, "");
	if (!v[0] && n && n->address) {
		ControlNetFormat(n->address, text, sizeof(text));
		v = text;
	}
	ControlFieldSetText(netAddressField, v);
	ControlNetKey(key, sizeof(key), "netmask");
	v = ControlSettingsGet(key, "");
	if (!v[0] && n && n->netmask) {
		ControlNetFormat(n->netmask, text, sizeof(text));
		v = text;
	}
	ControlFieldSetText(netMaskField, v);
	ControlNetKey(key, sizeof(key), "gateway");
	v = ControlSettingsGet(key, "");
	if (!v[0] && n && n->gateway) {
		ControlNetFormat(n->gateway, text, sizeof(text));
		v = text;
	}
	ControlFieldSetText(netGatewayField, v);
	ControlFieldSetText(netDns1Field, ControlSettingsGet("net.dns.server1", ""));
	ControlFieldSetText(netDns2Field, ControlSettingsGet("net.dns.server2", ""));
}

/**
 * @brief ControlNetDrawInfoRow -- label on the left, value on the right
 */
static void ControlNetDrawInfoRow(ChCanvas* canv, int y, const char* label, const char* value, bool divider) {
	int x = ControlCardX();
	int right = x + ControlCardW(&netPage) - 16;
	if (divider)
		ControlDrawDivider(canv, y);
	ControlDrawText(canv, label, x + 16, y + 24, CONTROL_FONT_BODY - 1, CONTROL_COLOR_TEXT);
	ControlDrawTextRight(canv, value, right, y + 24, CONTROL_FONT_BODY - 1, CONTROL_COLOR_TEXT_DIM);
}

/**
 * @brief ControlNetPlaceField -- a labelled field row, field on the right
 */
static void ControlNetPlaceField(ChCanvas* canv, ControlField* f, int y, const char* label, bool divider) {
	int x = ControlCardX();
	int w = ControlCardW(&netPage);
	if (divider)
		ControlDrawDivider(canv, y);
	ControlDrawText(canv, label, x + 16, y + 29, CONTROL_FONT_BODY, CONTROL_COLOR_TEXT);
	int fw = w / 2;
	if (fw > 240)
		fw = 240;
	f->base.x = x + w - 16 - fw;
	f->base.y = y + (CONTROL_ROW_HEIGHT - f->base.h) / 2;
	f->base.w = fw;
}

/**
 * @brief ControlNetPaint -- everything on the page except the widgets
 */
static int ControlNetPaint(ControlPage* page, ChCanvas* canv) {
	int x = ControlCardX();
	int w = ControlCardW(page);
	int right = x + w - 16;
	int y = ControlDrawPageHeader(canv, page);
	char text[32], title[48];

	if (!netIfaceCount) {
		ControlDrawCard(canv, x, y, w, CONTROL_ROW_HEIGHT);
		ControlDrawRowLabel(canv, y, "No network interface found", NULL);
		y += CONTROL_ROW_HEIGHT + 20;
	}

	/* one card per interface */
	for (int i = 0; i < netIfaceCount; i++) {
		NetIface* n = &netIfaces[i];
		snprintf(title, sizeof(title), "%s (%s)", n->wireless ? "Wi-Fi" : "Ethernet", n->name);
		y = ControlDrawSection(canv, title, y);
		int h = CONTROL_ROW_HEIGHT + NET_INFO_ROW * 4;
		ControlDrawCard(canv, x, y, w, h);
		bool up = n->link != 0 || n->address != 0;
		ControlDrawRowLabel(canv, y, up ? "Connected" : "Disconnected", NULL);
		ControlFillRounded(canv, right - 10, y + 19, 10, 10, 5, up ? CONTROL_COLOR_SUCCESS : 0xFFB8BEC6);
		int ry = y + CONTROL_ROW_HEIGHT;
		ControlNetFormat(n->address, text, sizeof(text));
		ControlNetDrawInfoRow(canv, ry, "IPv4 address", text, true);
		ControlNetFormat(n->netmask, text, sizeof(text));
		ControlNetDrawInfoRow(canv, ry + NET_INFO_ROW, "Subnet mask", text, true);
		ControlNetFormat(n->gateway, text, sizeof(text));
		ControlNetDrawInfoRow(canv, ry + NET_INFO_ROW * 2, "Router", text, true);
		snprintf(text, sizeof(text), "%02x:%02x:%02x:%02x:%02x:%02x", n->mac[0], n->mac[1], n->mac[2], n->mac[3],
				 n->mac[4], n->mac[5]);
		ControlNetDrawInfoRow(canv, ry + NET_INFO_ROW * 3, "Hardware address", text, true);
		y += h + 20;
	}

	/* wired configuration */
	bool wired = netWired >= 0;
	ControlPageShowChild(page, (ChWidget*)netDhcpSwitch, wired);
	ControlPageShowChild(page, (ChWidget*)netAddressField, wired && !netDhcp);
	ControlPageShowChild(page, (ChWidget*)netMaskField, wired && !netDhcp);
	ControlPageShowChild(page, (ChWidget*)netGatewayField, wired && !netDhcp);
	ControlPageShowChild(page, (ChWidget*)netApplyButton, wired && !netDhcp);
	if (wired) {
		snprintf(title, sizeof(title), "Configuration of %s", netIfaces[netWired].name);
		y = ControlDrawSection(canv, title, y);
		int rows = netDhcp ? 1 : 5;
		ControlDrawCard(canv, x, y, w, CONTROL_ROW_HEIGHT * rows);
		ControlDrawRowLabel(canv, y, "Configure automatically",
							netDhcp ? "Address from the network (DHCP)" : "Static address");
		netDhcpSwitch->wid.x = right - netDhcpSwitch->wid.w;
		netDhcpSwitch->wid.y = y + (CONTROL_ROW_HEIGHT - netDhcpSwitch->wid.h) / 2;
		if (!netDhcp) {
			ControlNetPlaceField(canv, netAddressField, y + CONTROL_ROW_HEIGHT, "Address", true);
			ControlNetPlaceField(canv, netMaskField, y + CONTROL_ROW_HEIGHT * 2, "Subnet mask", true);
			ControlNetPlaceField(canv, netGatewayField, y + CONTROL_ROW_HEIGHT * 3, "Router", true);
			ControlDrawDivider(canv, y + CONTROL_ROW_HEIGHT * 4);
			netApplyButton->base.x = right - netApplyButton->base.w;
			netApplyButton->base.y = y + CONTROL_ROW_HEIGHT * 4 + (CONTROL_ROW_HEIGHT - netApplyButton->base.h) / 2;
		}
		y += CONTROL_ROW_HEIGHT * rows + 20;
	}

	/* DNS */
	y = ControlDrawSection(canv, "DNS", y);
	int rows = netDnsAuto ? 1 : 4;
	ControlDrawCard(canv, x, y, w, CONTROL_ROW_HEIGHT * rows);
	char d1[20], d2[20], dnsLine[64];
	ControlNetFormat(netDns[0], d1, sizeof(d1));
	if (netDns[1]) {
		ControlNetFormat(netDns[1], d2, sizeof(d2));
		snprintf(dnsLine, sizeof(dnsLine), "In use: %s, %s", d1, d2);
	} else {
		snprintf(dnsLine, sizeof(dnsLine), "In use: %s", netDns[0] ? d1 : "none");
	}
	ControlDrawRowLabel(canv, y, "Servers from the network", dnsLine);
	netDnsSwitch->wid.x = right - netDnsSwitch->wid.w;
	netDnsSwitch->wid.y = y + (CONTROL_ROW_HEIGHT - netDnsSwitch->wid.h) / 2;
	ControlPageShowChild(page, (ChWidget*)netDns1Field, !netDnsAuto);
	ControlPageShowChild(page, (ChWidget*)netDns2Field, !netDnsAuto);
	ControlPageShowChild(page, (ChWidget*)netDnsApplyButton, !netDnsAuto);
	if (!netDnsAuto) {
		ControlNetPlaceField(canv, netDns1Field, y + CONTROL_ROW_HEIGHT, "Server 1", true);
		ControlNetPlaceField(canv, netDns2Field, y + CONTROL_ROW_HEIGHT * 2, "Server 2", true);
		ControlDrawDivider(canv, y + CONTROL_ROW_HEIGHT * 3);
		netDnsApplyButton->base.x = right - netDnsApplyButton->base.w;
		netDnsApplyButton->base.y = y + CONTROL_ROW_HEIGHT * 3 + (CONTROL_ROW_HEIGHT - netDnsApplyButton->base.h) / 2;
	}
	y += CONTROL_ROW_HEIGHT * rows + 16;

	if (netMessage[0]) {
		ControlDrawText(canv, netMessage, x + 4, y + 14, CONTROL_FONT_SMALL + 1, CONTROL_COLOR_TEXT_DIM);
		y += 24;
	}
	const char* status = ControlSaveStatus();
	if (status[0]) {
		ControlDrawText(canv, status, x + 4, y + 14, CONTROL_FONT_SMALL, CONTROL_COLOR_TEXT_DIM);
		y += 24;
	}
	return y + CONTROL_PAGE_MARGIN;
}

/**
 * @brief ControlNetDhcpAction -- Configure automatically switch
 */
static void ControlNetDhcpAction(ChWidget* wid, ChWindow* win) {
	(void)wid;
	(void)win;
	char key[CONTROL_SETTINGS_KEY_MAX];
	netDhcp = ChOnOffGetValue(netDhcpSwitch) != 0;
	if (netDhcp) {
		ControlNetKey(key, sizeof(key), "mode");
		ControlSettingsSet(key, "dhcp");
		ControlSaveSettings();
		ControlNetRunManager();
		snprintf(netMessage, sizeof(netMessage), "Requesting an address from the network");
	} else {
		ControlNetFillFields();
		netMessage[0] = 0;
	}
	ControlPageRender(&netPage);
}

/**
 * @brief ControlNetApplyAction -- Apply button of the static address
 */
static void ControlNetApplyAction(ChWidget* wid, ChWindow* win) {
	(void)wid;
	(void)win;
	uint32_t addr, mask, gw = 0;
	if (!ControlNetParse(netAddressField->text, &addr)) {
		snprintf(netMessage, sizeof(netMessage), "The address is not a valid IPv4 address");
	} else if (!ControlNetParse(netMaskField->text, &mask)) {
		snprintf(netMessage, sizeof(netMessage), "The subnet mask is not valid");
	} else if (netGatewayField->text[0] && !ControlNetParse(netGatewayField->text, &gw)) {
		snprintf(netMessage, sizeof(netMessage), "The router address is not valid");
	} else {
		char key[CONTROL_SETTINGS_KEY_MAX];
		ControlNetKey(key, sizeof(key), "mode");
		ControlSettingsSet(key, "static");
		ControlNetKey(key, sizeof(key), "address");
		ControlSettingsSet(key, netAddressField->text);
		ControlNetKey(key, sizeof(key), "netmask");
		ControlSettingsSet(key, netMaskField->text);
		ControlNetKey(key, sizeof(key), "gateway");
		ControlSettingsSet(key, netGatewayField->text);
		ControlSaveSettings();
		ControlNetRunManager();
		snprintf(netMessage, sizeof(netMessage), "Static address applied");
		netLastRefresh = ControlNowMs() - NET_REFRESH_MS + 600;
	}
	ControlPageRender(&netPage);
}

/**
 * @brief ControlNetApplyDnsNow -- give the chosen servers to the resolver
 */
static void ControlNetApplyDnsNow(uint32_t s1, uint32_t s2) {
	int sock = socket(AF_INET, SOCK_DGRAM, 0);
	char body[96], t[20];
	int len = 0;
	uint32_t servers[2] = { s1, s2 };
	for (int i = 0; i < 2; i++) {
		if (!servers[i])
			continue;
		if (sock >= 0) {
			XEDNSEntry e;
			e.index = i + 1;
			e.address = servers[i];
			_KeFileIoControl(sock, SOCK_ADD_DNS_SERVER, &e);
		}
		ControlNetFormat(servers[i], t, sizeof(t));
		len += snprintf(body + len, sizeof(body) - (size_t)len, "nameserver %s\n", t);
	}
	if (sock >= 0)
		_KeCloseFile(sock);
	if (len) {
		_KeRemoveFile((char*)"/resolv.cnf");
		int fd = _KeOpenFile((char*)"/resolv.cnf", FILE_OPEN_WRITE | FILE_OPEN_CREAT);
		if (fd >= 0) {
			_KeWriteFile(fd, body, (size_t)len);
			_KeCloseFile(fd);
		}
	}
}

/**
 * @brief ControlNetDnsAction -- DNS servers from the network switch
 */
static void ControlNetDnsAction(ChWidget* wid, ChWindow* win) {
	(void)wid;
	(void)win;
	netDnsAuto = ChOnOffGetValue(netDnsSwitch) != 0;
	if (netDnsAuto) {
		ControlSettingsSet("net.dns.mode", "auto");
		ControlSaveSettings();
		snprintf(netMessage, sizeof(netMessage), "Servers from the network are used from the next address lease");
	} else {
		ControlNetFillFields();
		netMessage[0] = 0;
	}
	ControlPageRender(&netPage);
}

/**
 * @brief ControlNetDnsApplyAction -- Apply button of the DNS servers
 */
static void ControlNetDnsApplyAction(ChWidget* wid, ChWindow* win) {
	(void)wid;
	(void)win;
	uint32_t s1 = 0, s2 = 0;
	if (!ControlNetParse(netDns1Field->text, &s1)) {
		snprintf(netMessage, sizeof(netMessage), "Server 1 is not a valid IPv4 address");
	} else if (netDns2Field->text[0] && !ControlNetParse(netDns2Field->text, &s2)) {
		snprintf(netMessage, sizeof(netMessage), "Server 2 is not a valid IPv4 address");
	} else {
		ControlSettingsSet("net.dns.mode", "manual");
		ControlSettingsSet("net.dns.server1", netDns1Field->text);
		ControlSettingsSet("net.dns.server2", netDns2Field->text);
		ControlSaveSettings();
		ControlNetApplyDnsNow(s1, s2);
		ControlNetReadDns();
		snprintf(netMessage, sizeof(netMessage), "DNS servers applied");
	}
	ControlPageRender(&netPage);
}

/**
 * @brief ControlNetCreateField -- address field, digits and dots only
 */
static ControlField* ControlNetCreateField(ControlPage* page, const char* placeholder) {
	ControlField* f = ControlCreateField(0, 0, 200, placeholder, false);
	f->numericDots = true;
	ControlPageAdd(page, (ChWidget*)f);
	return f;
}

/**
 * @brief ControlNetBuild -- create the page widgets
 */
static void ControlNetBuild(ControlPage* page) {
	netDhcpSwitch = ControlCreateSwitch(0, 0, true);
	netDhcpSwitch->wid.ChActionHandler = ControlNetDhcpAction;
	ControlPageAdd(page, (ChWidget*)netDhcpSwitch);
	netAddressField = ControlNetCreateField(page, "192.168.1.20");
	netMaskField = ControlNetCreateField(page, "255.255.255.0");
	netGatewayField = ControlNetCreateField(page, "192.168.1.1");
	netApplyButton = ControlCreateButton("Apply", 0, 0, 96, 30, true);
	netApplyButton->base.ChActionHandler = ControlNetApplyAction;
	ControlPageAdd(page, (ChWidget*)netApplyButton);

	netDnsSwitch = ControlCreateSwitch(0, 0, true);
	netDnsSwitch->wid.ChActionHandler = ControlNetDnsAction;
	ControlPageAdd(page, (ChWidget*)netDnsSwitch);
	netDns1Field = ControlNetCreateField(page, "1.1.1.1");
	netDns2Field = ControlNetCreateField(page, "Optional");
	netDnsApplyButton = ControlCreateButton("Apply", 0, 0, 96, 30, true);
	netDnsApplyButton->base.ChActionHandler = ControlNetDnsApplyAction;
	ControlPageAdd(page, (ChWidget*)netDnsApplyButton);
}

/**
 * @brief ControlNetEnter -- read interfaces and the saved configuration
 */
static void ControlNetEnter(ControlPage* page) {
	(void)page;
	char key[CONTROL_SETTINGS_KEY_MAX];
	ControlNetScan();
	ControlNetKey(key, sizeof(key), "mode");
	netDhcp = strcmp(ControlSettingsGet(key, "dhcp"), "static") != 0;
	netDnsAuto = strcmp(ControlSettingsGet("net.dns.mode", "auto"), "manual") != 0;
	ControlSwitchSet(netDhcpSwitch, netDhcp);
	ControlSwitchSet(netDnsSwitch, netDnsAuto);
	ControlNetFillFields();
	netMessage[0] = 0;
	netLastRefresh = ControlNowMs();
}

/**
 * @brief ControlNetTick -- refresh the interface state now and then
 */
static void ControlNetTick(ControlPage* page, uint64_t now) {
	if (now - netLastRefresh < NET_REFRESH_MS || control.focusedField)
		return;
	netLastRefresh = now;
	NetIface before[NET_MAX_IFACES];
	int beforeCount = netIfaceCount;
	uint32_t dnsBefore[2] = { netDns[0], netDns[1] };
	memcpy(before, netIfaces, sizeof(before));
	ControlNetScan();
	if (beforeCount != netIfaceCount || memcmp(before, netIfaces, sizeof(NetIface) * (size_t)netIfaceCount) ||
		dnsBefore[0] != netDns[0] || dnsBefore[1] != netDns[1])
		ControlPageRefresh(page);
}

/**
 * @brief ControlNetworkPage -- the Network page
 */
ControlPage* ControlNetworkPage() {
	ControlPageInit(&netPage);
	netPage.title = "Network";
	netPage.subtitle = "Addresses, routers and name servers";
	netPage.flags = CONTROL_PAGE_TICKS;
	netPage.Build = ControlNetBuild;
	netPage.Paint = ControlNetPaint;
	netPage.Enter = ControlNetEnter;
	netPage.Tick = ControlNetTick;
	return &netPage;
}
