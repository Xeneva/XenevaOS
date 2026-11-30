/*
 * Process/maibrad/main.cpp -- Maibra network transport (Docs/Development/Maibra.md §11).
 *
 * The kernel broker (/dev/maibra) only moves bytes between local processes.
 * maibrad stands in for the far side of a transfer:
 *
 *   outbound  the compositor drops a transfer on a peer -> MBR_EVT_OUTBOUND.
 *             maibrad READs it from the kernel, sends OFFER/DATA/END to the
 *             peer's maibrad, waits for RESULT, then DONEs the transfer, which
 *             frees the kernel pages and tells the source app the result.
 *   inbound   a peer sends OFFER/DATA/END -> CREATE/WRITE/SEAL/BEGIN(origin
 *             peer). From there it is an ordinary local drag; when the
 *             receiver DONEs it, maibrad gets COMPLETE and sends RESULT back.
 *
 * Wire format: Libs/Maibra/mbrwire.h. Everything runs in one poll loop on
 * non-blocking sockets, so a daemon whose peer is itself (127.0.0.1) works.
 *
 * Peers come from three places:
 *   discovery  every 2 s a UDP beacon (name, arch, TCP port) is broadcast on
 *              port 47801; another device's beacon makes it a peer, and a
 *              peer silent for 15 s is dropped
 *   HELLO      a device that connects to us is a peer from then on (routers
 *              that keep Wi-Fi clients from seeing each other's broadcasts)
 *   config     static peers, e.g. 127.0.0.1 for a single-machine test
 *
 * /maibra.cnf (optional), one setting per line:
 *   name rpi5
 *   port 47800
 *   peer <id> <ipv4> <port> <name>
 *   discovery off
 */
#include <_xeneva.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <poll.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/_kefile.h>
#include <sys/_keproc.h>
#include <sys/_ketime.h>
#include <maibra.h>
#include <mbrwire.h>
#include <Bt/bt.h>

#define LOG(...) _KePrint("[maibrad] " __VA_ARGS__)

#define MAX_IN          8
#define MAX_OUTQ        MBR_MAX_XFERS
#define MAX_INXFER      MBR_MAX_XFERS
#define CONNECT_RETRY_MS 3000
#define DISC_PORT       47801
#define DISC_EVERY_MS   2000
#define DISC_EXPIRE_MS  15000
#define DISC_MAGIC      0x4452424Du   /* "MBRD" */
#define DISC_VERSION    1
#define BT_SCAN_EVERY_MS 1000
#define BT_FRESH_MS     10000          /* heard this recently: send over Bluetooth */
#define BT_EXPIRE_MS    15000

/* the discovery beacon, little-endian like the wire format */
typedef struct {
	uint32_t magic;
	uint32_t version;
	uint32_t instance;             /* random per run: our own beacons are skipped */
	uint32_t arch;                 /* MBR_ARCH_* */
	uint16_t port;                 /* TCP port of maibrad */
	uint16_t reserved;
	char name[MBR_NAME_MAX];
} Beacon;

#ifdef ARCH_ARM64
#define MY_ARCH MBR_ARCH_ARM64
#else
#define MY_ARCH MBR_ARCH_X64
#endif

enum { OX_FREE = 0, OX_SENDING, OX_WAIT_RESULT };

typedef struct {
	int state;
	int32_t xfer;                  /* kernel id, also the wire tag */
	uint32_t size, sent;
	bool offered;
	MbrEvent ev;
} OutXfer;

typedef struct {
	uint32_t id;
	char name[MBR_NAME_MAX];
	uint32_t ip;                   /* network order */
	uint16_t port;
	uint32_t arch;
	MbrWireConn* out;              /* NULL until connected */
	uint64_t next_connect_ms;
	int connecting;                /* fd + 1 of a handshake in progress, 0: none */
	bool idle_close;               /* the last transfer has its result: hang up */
	bool noted;                    /* "connecting" shown on screen for this batch */
	uint64_t connect_deadline_ms;
	OutXfer q[MAX_OUTQ];
	bool dynamic;                  /* found by discovery or HELLO, may expire */
	uint32_t instance;             /* the peer's beacon instance, 0 if none */
	uint64_t last_seen_ms;
	bool bt;                       /* reachable over Bluetooth (bt_addr) */
	uint8_t bt_addr[6];
	int8_t rssi;
	uint64_t bt_seen_ms;
} Peer;

typedef struct {
	bool used;
	MbrWireConn* conn;
	uint32_t peer_id;              /* origin peer reported to the kernel */
	uint32_t ip;                   /* network order */
	char name[MBR_NAME_MAX];
	bool bt;                       /* over the Bluetooth channel */
	uint8_t bt_addr[6];
} InConn;

enum { IX_FREE = 0, IX_FILLING, IX_BEGUN };

typedef struct {
	int state;
	int in;                        /* InConn index, -1 once it closed */
	uint32_t tag;                  /* sender's id */
	int32_t xfer;                  /* our kernel id */
	uint32_t size;
	MbrWireOffer offer;
} InXfer;

static char g_name[MBR_NAME_MAX] = "xeneva";
static uint16_t g_port = MBR_WIRE_PORT;
static Peer g_peers[MBR_MAX_PEERS];
static int g_npeers;
static InConn g_in[MAX_IN];
static InXfer g_ix[MAX_INXFER];
static int g_listen = -1;
static uint8_t g_chunk[MBR_WIRE_CHUNK];
static int g_udp = -1;
static int g_discovery = 1;
static uint32_t g_instance;
static uint32_t g_next_id = 1;
static uint64_t g_next_beacon;
/* Bluetooth: /dev/bt0, one L2CAP channel at a time */
static int g_bt_fd = -1;
static int g_bluetooth = 1;
static uint64_t g_bt_next_scan;
static uint32_t g_bt_in_gen;

/* ---- config ---- */

static char* next_tok(char** p) {
	while (**p == ' ' || **p == '\t')
		(*p)++;
	if (!**p)
		return NULL;
	char* t = *p;
	while (**p && **p != ' ' && **p != '\t')
		(*p)++;
	if (**p)
		*(*p)++ = 0;
	return t;
}

static void load_config(void) {
	int fd = _KeOpenFile((char*)"/maibra.cnf", FILE_OPEN_READ_ONLY);
	if (fd < 0) {
		LOG("no /maibra.cnf: name '%s', port %d, no peers\r\n", g_name, g_port);
		return;
	}
	static char buf[2048];
	memset(buf, 0, sizeof(buf));
	_KeReadFile(fd, buf, sizeof(buf) - 1);
	_KeCloseFile(fd);
	char* line = buf;
	while (line && *line) {
		char* end = line;
		while (*end && *end != '\n' && *end != '\r')
			end++;
		char* next = *end ? end + 1 : NULL;
		*end = 0;
		char* p = line;
		char* key = next_tok(&p);
		if (key && key[0] != '#') {
			if (!strcmp(key, "name")) {
				char* v = next_tok(&p);
				if (v)
					strncpy(g_name, v, MBR_NAME_MAX - 1);
			} else if (!strcmp(key, "bluetooth")) {
				char* v = next_tok(&p);
				g_bluetooth = !(v && !strcmp(v, "off"));
			} else if (!strcmp(key, "discovery")) {
				char* v = next_tok(&p);
				g_discovery = !(v && !strcmp(v, "off"));
			} else if (!strcmp(key, "port")) {
				char* v = next_tok(&p);
				if (v)
					g_port = (uint16_t)atoi(v);
			} else if (!strcmp(key, "peer") && g_npeers < MBR_MAX_PEERS) {
				char* id = next_tok(&p);
				char* ip = next_tok(&p);
				char* port = next_tok(&p);
				char* name = next_tok(&p);
				if (id && ip && port && atoi(id) > 0) {
					Peer* pr = &g_peers[g_npeers++];
					memset(pr, 0, sizeof(*pr));
					pr->id = (uint32_t)atoi(id);
					pr->ip = inet_addr(ip);
					pr->port = (uint16_t)atoi(port);
					pr->arch = 0;
					strncpy(pr->name, name ? name : ip, MBR_NAME_MAX - 1);
					if (pr->id >= g_next_id)
						g_next_id = pr->id + 1;
					LOG("peer %d '%s' at %s:%d\r\n", pr->id, pr->name, ip, pr->port);
				}
			}
		}
		line = next;
	}
}

static bool bt_fresh(const Peer* p) {
	return p->bt && g_bt_fd >= 0 && _KeGetCurrentMS() - p->bt_seen_ms < BT_FRESH_MS;
}

/* the compositor shows the first few as portals: devices heard over
 * Bluetooth first, strongest signal (nearest) first */
static void publish_peers(void) {
	MbrPeerList l;
	memset(&l, 0, sizeof(l));
	int order[MBR_MAX_PEERS];
	for (int i = 0; i < g_npeers; i++)
		order[i] = i;
	for (int i = 1; i < g_npeers; i++) {
		for (int k = i; k > 0; k--) {
			const Peer* a = &g_peers[order[k - 1]];
			const Peer* b = &g_peers[order[k]];
			int ka = bt_fresh(a) ? 1000 + a->rssi : 0;
			int kb = bt_fresh(b) ? 1000 + b->rssi : 0;
			if (ka >= kb)
				break;
			int t = order[k - 1];
			order[k - 1] = order[k];
			order[k] = t;
		}
	}
	for (int i = 0; i < g_npeers; i++) {
		const Peer* pr = &g_peers[order[i]];
		l.peers[i].id = pr->id;
		l.peers[i].arch = pr->arch;
		strncpy(l.peers[i].name, pr->name, MBR_NAME_MAX - 1);
		l.peers[i].via = bt_fresh(pr) ? MBR_VIA_BLUETOOTH : pr->ip ? MBR_VIA_NETWORK : MBR_VIA_NONE;
		l.peers[i].rssi = pr->rssi;
	}
	l.count = (uint32_t)g_npeers;
	int rc = MaibraSetPeers(&l);
	if (rc != MBR_OK)
		LOG("SET_PEERS failed: %s\r\n", MaibraStrError(rc));
}

static Peer* peer_by_id(uint32_t id) {
	for (int i = 0; i < g_npeers; i++)
		if (g_peers[i].id == id)
			return &g_peers[i];
	return NULL;
}

/* ---- connections ---- */

static MbrWireConn* conn_new(int fd) {
	MbrWireConn* c = (MbrWireConn*)malloc(sizeof(MbrWireConn));
	if (!c) {
		_KeCloseFile(fd);
		return NULL;
	}
	MbrWireInit(c, fd);
	return c;
}

static void conn_free(MbrWireConn* c) {
	MbrWireClose(c);
	free(c);
}

static void send_hello(MbrWireConn* c) {
	MbrWireHello h;
	memset(&h, 0, sizeof(h));
	h.version = MBR_WIRE_VERSION;
	h.arch = MY_ARCH;
	strncpy(h.name, g_name, MBR_NAME_MAX - 1);
	MbrWireQueue(c, MBR_WIRE_HELLO, 0, &h, sizeof(h), NULL, 0);
}

static void open_listener(void) {
	g_listen = socket(AF_INET, SOCK_STREAM, 0);
	if (g_listen < 0) {
		LOG("socket failed: %d\r\n", g_listen);
		return;
	}
	int one = 1;
	setsockopt(g_listen, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	sockaddr_in a;
	memset(&a, 0, sizeof(a));
	a.sin_family = AF_INET;
	a.sin_port = htons(g_port);
	a.sin_addr.s_addr = INADDR_ANY;
	int rc = bind(g_listen, (struct sockaddr*)&a, sizeof(a));
	if (rc == 0)
		rc = listen(g_listen, 4);
	if (rc != 0) {
		LOG("cannot listen on port %d: %d\r\n", g_port, rc);
		_KeCloseFile(g_listen);
		g_listen = -1;
		return;
	}
	setsockopt(g_listen, SOL_SOCKET, SO_NONBLOCK, &one, sizeof(one));
	LOG("'%s' listening on port %d\r\n", g_name, g_port);
}

/* non-blocking connect: a peer that does not answer (switched off, behind a
 * firewall) must not stop this loop, or nothing inbound is served while the
 * SYNs time out. Each call checks the handshake once. */
#define CONNECT_TIMEOUT_MS 6000

static bool bt_connect(Peer* p);

static bool peer_connect(Peer* p) {
	if (p->out)
		return true;
	if (bt_fresh(p))
		return bt_connect(p);
	if (!p->ip) {
		/* a Bluetooth-only device out of range */
		if (!p->noted) {
			p->noted = true;
			MaibraNote(MBR_NOTE_FAILED, p->id, MBR_VIA_NONE, MBR_WHY_OTHER);
		}
		return false;
	}
	uint64_t now = _KeGetCurrentMS();
	int fd;
	int rc;
	sockaddr_in a;
	memset(&a, 0, sizeof(a));
	a.sin_family = AF_INET;
	a.sin_port = htons(p->port);
	a.sin_addr.s_addr = p->ip;
	if (p->connecting) {
		/* the kernel checks the address before the handshake: pass it again */
		fd = p->connecting - 1;
		rc = connect(fd, (sockaddr_*)&a, sizeof(a));
		if (rc == -EINPROGRESS || rc == -EALREADY) {
			if (now < p->connect_deadline_ms)
				return false;
			rc = -ETIMEDOUT;
		}
		if (rc == -EISCONN)
			rc = 0;
	} else {
		if (now < p->next_connect_ms)
			return false;
		fd = socket(AF_INET, SOCK_STREAM, 0);
		if (fd < 0)
			return false;
		int one = 1;
		setsockopt(fd, SOL_SOCKET, SO_NONBLOCK, &one, sizeof(one));
		rc = connect(fd, (sockaddr_*)&a, sizeof(a));
		if (!p->noted) {
			p->noted = true;
			MaibraNote(MBR_NOTE_CONNECTING, p->id, MBR_VIA_NETWORK, 0);
		}
		if (rc == -EINPROGRESS || rc == -EALREADY) {
			p->connecting = fd + 1;
			p->connect_deadline_ms = now + CONNECT_TIMEOUT_MS;
			return false;
		}
	}
	p->connecting = 0;
	if (rc != 0) {
		p->next_connect_ms = now + CONNECT_RETRY_MS;
		LOG("connect to peer %d '%s' failed: %d\r\n", p->id, p->name, rc);
		MaibraNote(MBR_NOTE_FAILED, p->id, MBR_VIA_NETWORK, MBR_WHY_CONNECT);
		_KeCloseFile(fd);
		return false;
	}
	int one = 1;
	setsockopt(fd, IPPROTOCOL_TCP, TCP_NODELAY, &one, sizeof(one));
	p->out = conn_new(fd);
	if (!p->out)
		return false;
	send_hello(p->out);
	LOG("connected to peer %d '%s'\r\n", p->id, p->name);
	MaibraNote(MBR_NOTE_CONNECTED, p->id, MBR_VIA_NETWORK, 0);
	return true;
}

/* fail every transfer queued for p and drop its connection */
static void peer_fail(Peer* p, const char* why) {
	LOG("peer %d '%s': %s\r\n", p->id, p->name, why);
	MaibraNote(MBR_NOTE_FAILED, p->id, p->out && p->out->io ? MBR_VIA_BLUETOOTH : MBR_VIA_NETWORK, MBR_WHY_LOST);
	p->noted = false;
	for (int i = 0; i < MAX_OUTQ; i++) {
		if (p->q[i].state == OX_FREE)
			continue;
		MaibraDone(p->q[i].xfer, MBR_E_NETWORK);
		p->q[i].state = OX_FREE;
	}
	if (p->out) {
		conn_free(p->out);
		p->out = NULL;
	}
}

/* ---- peers: discovery and HELLO ---- */

static void peer_remove(int i) {
	Peer* p = &g_peers[i];
	LOG("peer %d '%s' is gone\r\n", p->id, p->name);
	if (p->out)
		conn_free(p->out);
	if (p->connecting)
		_KeCloseFile(p->connecting - 1);
	for (int k = i; k + 1 < g_npeers; k++)
		g_peers[k] = g_peers[k + 1];
	g_npeers--;
}

/* a device seen at ip: the peer it is, added if new. instance 0: not from a
 * beacon (a HELLO) */
static Peer* peer_learn(uint32_t ip, uint16_t port, uint32_t arch, const char* name, uint32_t instance) {
	uint64_t now = _KeGetCurrentMS();
	for (int i = 0; i < g_npeers; i++) {
		Peer* p = &g_peers[i];
		/* a HELLO through a NAT shows the NAT's address: the same name as a
		 * configured peer is that peer, not a new device */
		if (!instance && !p->dynamic && !strncmp(p->name, name, MBR_NAME_MAX)) {
			p->last_seen_ms = now;
			return p;
		}
		if ((instance && p->instance == instance) || p->ip == ip) {
			bool changed = p->arch != arch || strncmp(p->name, name, MBR_NAME_MAX) != 0;
			if (p->ip != ip && p->out) {
				conn_free(p->out);        /* it moved: reconnect to the new address */
				p->out = NULL;
			}
			p->ip = ip;
			p->port = port;
			p->arch = arch;
			if (instance)
				p->instance = instance;
			p->last_seen_ms = now;
			if (p->dynamic)
				strncpy(p->name, name, MBR_NAME_MAX - 1);
			if (changed)
				publish_peers();
			return p;
		}
	}
	if (g_npeers >= MBR_MAX_PEERS)
		return NULL;
	Peer* p = &g_peers[g_npeers++];
	memset(p, 0, sizeof(*p));
	p->id = g_next_id++;
	p->ip = ip;
	p->port = port;
	p->arch = arch;
	p->dynamic = true;
	p->instance = instance;
	p->last_seen_ms = now;
	strncpy(p->name, name, MBR_NAME_MAX - 1);
	uint8_t* b = (uint8_t*)&ip;
	LOG("peer %d '%s' found at %d.%d.%d.%d (%s)\r\n", p->id, p->name, b[0], b[1], b[2], instance ? "beacon" : "hello");
	publish_peers();
	return p;
}

static void open_discovery(void) {
	if (!g_discovery)
		return;
	g_udp = socket(AF_INET, SOCK_DGRAM, 0);
	if (g_udp < 0) {
		LOG("discovery: no UDP socket (%d)\r\n", g_udp);
		g_udp = -1;
		return;
	}
	sockaddr_in a;
	memset(&a, 0, sizeof(a));
	a.sin_family = AF_INET;
	a.sin_port = htons(DISC_PORT);
	a.sin_addr.s_addr = INADDR_ANY;
	if (bind(g_udp, (struct sockaddr*)&a, sizeof(a)) != 0) {
		LOG("discovery: cannot bind UDP port %d\r\n", DISC_PORT);
		_KeCloseFile(g_udp);
		g_udp = -1;
		return;
	}
	int one = 1;
	setsockopt(g_udp, SOL_SOCKET, SO_NONBLOCK, &one, sizeof(one));
	LOG("discovery on UDP port %d, instance %x\r\n", DISC_PORT, g_instance);
}

static void discovery_tick(void) {
	uint64_t now = _KeGetCurrentMS();
	/* started before the network was up (Wi-Fi joined later): try again */
	static uint64_t next_retry;
	if (now >= next_retry && (g_listen < 0 || (g_discovery && g_udp < 0))) {
		next_retry = now + 3000;
		if (g_listen < 0)
			open_listener();
		if (g_discovery && g_udp < 0)
			open_discovery();
	}
	if (g_udp < 0)
		return;
	if (now >= g_next_beacon) {
		g_next_beacon = now + DISC_EVERY_MS;
		Beacon b;
		memset(&b, 0, sizeof(b));
		b.magic = DISC_MAGIC;
		b.version = DISC_VERSION;
		b.instance = g_instance;
		b.arch = MY_ARCH;
		b.port = g_port;
		strncpy(b.name, g_name, MBR_NAME_MAX - 1);
		sockaddr_in to;
		memset(&to, 0, sizeof(to));
		to.sin_family = AF_INET;
		to.sin_port = htons(DISC_PORT);
		to.sin_addr.s_addr = 0xFFFFFFFFu;
		/* fails until the Wi-Fi is up and has an address; say so once per change */
		static long last_rc = 1;
		long rc = (long)sendto(g_udp, &b, sizeof(b), 0, (struct sockaddr*)&to, sizeof(to));
		if (rc != last_rc) {
			LOG("beacon send: %d (%d peers)\r\n", (int)rc, g_npeers);
			last_rc = rc;
		}
	}
	for (;;) {
		Beacon b;
		sockaddr_in from;
		socklen_t fl = sizeof(from);
		memset(&from, 0, sizeof(from));
		long n = (long)recvfrom(g_udp, &b, sizeof(b), 0, (struct sockaddr*)&from, &fl);
		if (n <= 0)
			break;
		if (n < (long)sizeof(b) || b.magic != DISC_MAGIC || b.version != DISC_VERSION || b.instance == g_instance)
			continue;
		b.name[MBR_NAME_MAX - 1] = 0;
		peer_learn(from.sin_addr.s_addr, b.port, b.arch, b.name, b.instance);
	}
	/* dynamic peers that went quiet, unless something is on its way to them */
	for (int i = 0; i < g_npeers; i++) {
		Peer* p = &g_peers[i];
		if (!p->dynamic || !p->instance || now - p->last_seen_ms < DISC_EXPIRE_MS)
			continue;
		bool busy = false;
		for (int k = 0; k < MAX_OUTQ; k++)
			if (p->q[k].state != OX_FREE)
				busy = true;
		if (busy)
			continue;
		peer_remove(i);
		publish_peers();
		i--;
	}
}

/* ---- Bluetooth (KernelAA64/Bt/host.c, BT_MBR_*) ---- */

typedef struct {
	uint32_t gen;                  /* the kernel channel this stream is */
	bool out;                      /* we opened it: we close it */
} BtStream;

static long bt_send(void* ctx, const void* buf, uint32_t n) {
	BtStream* b = (BtStream*)ctx;
	BtMbrIo io;
	memset(&io, 0, sizeof(io));
	io.buf = (void*)buf;
	io.len = n;
	io.gen = b->gen;
	if (_KeFileIoControl(g_bt_fd, BT_MBR_SEND, &io) != 0 || io.closed)
		return -1;
	return (long)io.done;          /* 0: the ring is full, later */
}

static long bt_recv(void* ctx, void* buf, uint32_t n) {
	BtStream* b = (BtStream*)ctx;
	BtMbrIo io;
	memset(&io, 0, sizeof(io));
	io.buf = buf;
	io.len = n;
	io.gen = b->gen;
	if (_KeFileIoControl(g_bt_fd, BT_MBR_RECV, &io) != 0)
		return -1;
	if (io.done)
		return (long)io.done;
	return io.closed ? 0 : -EAGAIN;
}

static void bt_close(void* ctx) {
	BtStream* b = (BtStream*)ctx;
	BtMbrStatus st;
	memset(&st, 0, sizeof(st));
	/* only our own channel, and only if it is still that one */
	if (_KeFileIoControl(g_bt_fd, BT_MBR_STATUS, &st) == 0 && st.gen == b->gen &&
		st.state != BT_MBR_ST_IDLE) {
		BtMbrCtl c;
		memset(&c, 0, sizeof(c));
		_KeFileIoControl(g_bt_fd, BT_MBR_CLOSE, &c);
	}
	free(b);
}

static const MbrWireIo g_bt_io = {bt_send, bt_recv, bt_close};

static MbrWireConn* bt_conn_new(uint32_t gen, bool out) {
	BtStream* b = (BtStream*)malloc(sizeof(BtStream));
	MbrWireConn* c = (MbrWireConn*)malloc(sizeof(MbrWireConn));
	if (!b || !c) {
		free(b);
		free(c);
		return NULL;
	}
	b->gen = gen;
	b->out = out;
	MbrWireInitIo(c, &g_bt_io, b);
	return c;
}

static bool bt_busy(void) {
	for (int i = 0; i < g_npeers; i++)
		if (g_peers[i].out && g_peers[i].out->io)
			return true;
	for (int i = 0; i < MAX_IN; i++)
		if (g_in[i].used && g_in[i].bt)
			return true;
	return false;
}

/* a device heard over Bluetooth (or one that connected to us): the peer
 * it is, merged by name with one known over the network */
static Peer* bt_peer_learn(const uint8_t* addr, const char* name, int8_t rssi, bool hello) {
	uint64_t now = _KeGetCurrentMS();
	Peer* p = NULL;
	for (int i = 0; i < g_npeers && !p; i++)
		if (g_peers[i].bt && !memcmp(g_peers[i].bt_addr, addr, 6))
			p = &g_peers[i];
	for (int i = 0; i < g_npeers && !p; i++)
		if (!g_peers[i].bt && name[0] && !strncmp(g_peers[i].name, name, MBR_NAME_MAX))
			p = &g_peers[i];
	bool fresh = false;
	if (!p) {
		if (g_npeers >= MBR_MAX_PEERS)
			return NULL;
		p = &g_peers[g_npeers++];
		memset(p, 0, sizeof(*p));
		p->id = g_next_id++;
		p->arch = MBR_ARCH_ARM64;
		p->dynamic = true;
		strncpy(p->name, name[0] ? name : "bluetooth", MBR_NAME_MAX - 1);
		fresh = true;
	}
	bool was = bt_fresh(p);
	p->bt = true;
	memcpy(p->bt_addr, (void*)addr, 6);
	if (!hello) {
		p->rssi = rssi;
		p->bt_seen_ms = now;
	}
	p->last_seen_ms = now;
	if (fresh)
		LOG("peer %d '%s' found over Bluetooth %x:%x:%x (rssi %d)\r\n", p->id, p->name, addr[2], addr[1], addr[0]);
	if (fresh || was != bt_fresh(p))
		publish_peers();
	return p;
}

/* the Bluetooth controller comes up seconds after maibrad (rpibt.dll
 * downloads its patch first): bt_tick keeps trying */
static void open_bluetooth(void) {
	static bool said;
	if (!g_bluetooth || g_bt_fd >= 0)
		return;
	g_bt_fd = _KeOpenFile((char*)"/dev/bt0", FILE_OPEN_READ_ONLY | FILE_OPEN_WRITE);
	if (g_bt_fd < 0) {
		if (!said)
			LOG("no /dev/bt0 yet: Bluetooth later\r\n");
		said = true;
		g_bt_fd = -1;
		return;
	}
	BtMbrCtl c;
	memset(&c, 0, sizeof(c));
	strncpy(c.name, g_name, BT_MBR_NAME - 1);
	if (_KeFileIoControl(g_bt_fd, BT_MBR_ENABLE, &c) != 0) {
		static int tries;
		if (!tries++)
			LOG("Bluetooth not ready for Maibra (%s), retrying\r\n", c.msg);
		_KeCloseFile(g_bt_fd);
		g_bt_fd = -1;
		return;
	}
	LOG("Bluetooth on: advertising as '%s'\r\n", g_name);
}

static bool bt_connect(Peer* p) {
	uint64_t now = _KeGetCurrentMS();
	if (now < p->next_connect_ms || bt_busy())
		return false;
	p->next_connect_ms = now + CONNECT_RETRY_MS;
	BtMbrCtl c;
	memset(&c, 0, sizeof(c));
	memcpy(c.addr, p->bt_addr, 6);
	LOG("connecting to peer %d '%s' over Bluetooth\r\n", p->id, p->name);
	if (!p->noted) {
		p->noted = true;
		MaibraNote(MBR_NOTE_CONNECTING, p->id, MBR_VIA_BLUETOOTH, 0);
	}
	/* runs on bthost: paging and the channel take a second or two */
	if (_KeFileIoControl(g_bt_fd, BT_MBR_CONNECT, &c) != 0) {
		LOG("Bluetooth connect to '%s' failed: %s\r\n", p->name, c.msg);
		int why = !strncmp(c.msg, "page", 4)      ? MBR_WHY_PAGE
				: !strncmp(c.msg, "channel r", 9) ? MBR_WHY_CHANNEL
				: strstr(c.msg, "busy")            ? MBR_WHY_BUSY
												   : MBR_WHY_OTHER;
		MaibraNote(MBR_NOTE_FAILED, p->id, MBR_VIA_BLUETOOTH, why);
		return false;
	}
	BtMbrStatus st;
	memset(&st, 0, sizeof(st));
	_KeFileIoControl(g_bt_fd, BT_MBR_STATUS, &st);
	p->out = bt_conn_new(st.gen, true);
	if (!p->out)
		return false;
	send_hello(p->out);
	LOG("connected to peer %d '%s' over Bluetooth (mtu %d)\r\n", p->id, p->name, st.mtu);
	MaibraNote(MBR_NOTE_CONNECTED, p->id, MBR_VIA_BLUETOOTH, 0);
	return true;
}

/* once per loop: a channel another device opened; once a second: who is near */
static void bt_tick(void) {
	if (g_bt_fd < 0) {
		static uint64_t next_try;
		uint64_t t = _KeGetCurrentMS();
		if (!g_bluetooth || t < next_try)
			return;
		next_try = t + 3000;
		open_bluetooth();
		if (g_bt_fd < 0)
			return;
	}
	BtMbrStatus st;
	memset(&st, 0, sizeof(st));
	if (_KeFileIoControl(g_bt_fd, BT_MBR_STATUS, &st) == 0 && st.state == BT_MBR_ST_OPEN &&
		st.dir == BT_MBR_DIR_IN && st.gen != g_bt_in_gen) {
		g_bt_in_gen = st.gen;
		int slot = -1;
		for (int i = 0; i < MAX_IN; i++)
			if (!g_in[i].used) {
				slot = i;
				break;
			}
		if (slot >= 0) {
			InConn* c = &g_in[slot];
			memset(c, 0, sizeof(*c));
			c->conn = bt_conn_new(st.gen, false);
			if (c->conn) {
				c->used = true;
				c->bt = true;
				memcpy(c->bt_addr, st.peer, 6);
				c->peer_id = 0x8000u + (uint32_t)slot;
				for (int i = 0; i < g_npeers; i++)
					if (g_peers[i].bt && !memcmp(g_peers[i].bt_addr, st.peer, 6))
						c->peer_id = g_peers[i].id;
				send_hello(c->conn);
				LOG("inbound Bluetooth channel %d (origin peer %d)\r\n", slot, c->peer_id);
				MaibraNote(MBR_NOTE_INCOMING, c->peer_id, MBR_VIA_BLUETOOTH, 0);
			}
		}
	}
	uint64_t now = _KeGetCurrentMS();
	if (now < g_bt_next_scan)
		return;
	g_bt_next_scan = now + BT_SCAN_EVERY_MS;
	BtMbrPeers l;
	memset(&l, 0, sizeof(l));
	if (_KeFileIoControl(g_bt_fd, BT_MBR_PEERS, &l) != 0)
		return;
	for (uint32_t i = 0; i < l.count && i < BT_MBR_MAX_PEERS; i++) {
		char nm[MBR_NAME_MAX];
		memset(nm, 0, sizeof(nm));
		memcpy(nm, l.peers[i].name, BT_MBR_NAME < MBR_NAME_MAX ? BT_MBR_NAME : MBR_NAME_MAX - 1);
		nm[MBR_NAME_MAX - 1] = 0;
		bt_peer_learn(l.peers[i].addr, nm, l.peers[i].rssi, false);
	}
	/* Bluetooth-only devices out of range for a while, unless busy */
	bool changed = false;
	for (int i = 0; i < g_npeers; i++) {
		Peer* p = &g_peers[i];
		if (!p->bt || now - p->bt_seen_ms < BT_EXPIRE_MS || p->out)
			continue;
		bool busy = false;
		for (int k = 0; k < MAX_OUTQ; k++)
			if (p->q[k].state != OX_FREE)
				busy = true;
		if (busy)
			continue;
		if (p->dynamic && !p->ip) {
			peer_remove(i);
			i--;
		} else {
			p->bt = false;
		}
		changed = true;
	}
	if (changed)
		publish_peers();
	/* a stronger signal can change who comes first */
	static uint64_t next_order;
	if (now >= next_order) {
		next_order = now + 3000;
		publish_peers();
	}
}

/* ---- outbound ---- */

static void outbound_add(const MbrEvent* ev) {
	Peer* p = peer_by_id(ev->peer);
	if (!p) {
		MaibraDone(ev->xfer, MBR_E_NOTARGET);
		return;
	}
	for (int i = 0; i < MAX_OUTQ; i++) {
		if (p->q[i].state != OX_FREE)
			continue;
		OutXfer* o = &p->q[i];
		memset(o, 0, sizeof(*o));
		o->state = OX_SENDING;
		o->xfer = ev->xfer;
		o->size = ev->size;
		o->ev = *ev;
		LOG("xfer %x (%d bytes) -> peer %d '%s'\r\n", ev->xfer, ev->size, p->id, p->name);
		return;
	}
	MaibraDone(ev->xfer, MBR_E_BUSY);
}

/* queue as much of p's sending transfers as the send buffer takes */
static bool outbound_pump(Peer* p) {
	bool progress = false;
	bool any = false;
	for (int i = 0; i < MAX_OUTQ; i++)
		if (p->q[i].state == OX_SENDING)
			any = true;
	if (!any)
		return false;
	if (!peer_connect(p))
		return false;
	for (int i = 0; i < MAX_OUTQ; i++) {
		OutXfer* o = &p->q[i];
		if (o->state != OX_SENDING)
			continue;
		if (!o->offered) {
			MbrWireOffer of;
			memset(&of, 0, sizeof(of));
			of.size = o->size;
			of.mode = o->ev.mode;
			of.window = o->ev.window;
			of.x = o->ev.x;
			of.y = o->ev.y;
			of.w = o->ev.w;
			of.h = o->ev.h;
			if (MbrWireQueue(p->out, MBR_WIRE_OFFER, (uint32_t)o->xfer, &of, sizeof(of), NULL, 0) != MBR_OK)
				return progress;
			o->offered = true;
			progress = true;
		}
		while (o->sent < o->size) {
			uint32_t n = o->size - o->sent;
			if (n > MBR_WIRE_CHUNK)
				n = MBR_WIRE_CHUNK;
			if (MbrWireTxSpace(p->out) < sizeof(MbrWireHdr) + sizeof(MbrWireData) + n)
				return progress;
			int rc = MaibraRead(o->xfer, o->sent, g_chunk, n);
			if (rc != MBR_OK) {
				LOG("READ of xfer %x failed: %s\r\n", o->xfer, MaibraStrError(rc));
				MbrWireQueue(p->out, MBR_WIRE_ABORT, (uint32_t)o->xfer, NULL, 0, NULL, 0);
				MaibraDone(o->xfer, rc);
				o->state = OX_FREE;
				break;
			}
			MbrWireData d;
			d.offset = o->sent;
			d.reserved = 0;
			MbrWireQueue(p->out, MBR_WIRE_DATA, (uint32_t)o->xfer, &d, sizeof(d), g_chunk, n);
			o->sent += n;
			progress = true;
		}
		if (o->state == OX_SENDING && o->sent == o->size) {
			if (MbrWireQueue(p->out, MBR_WIRE_END, (uint32_t)o->xfer, NULL, 0, NULL, 0) != MBR_OK)
				return progress;
			o->state = OX_WAIT_RESULT;
			progress = true;
		}
	}
	return progress;
}

static void outbound_frame(Peer* p, const MbrWireHdr* h, const uint8_t* pl) {
	if (h->type == MBR_WIRE_HELLO && h->len >= sizeof(MbrWireHello)) {
		const MbrWireHello* hello = (const MbrWireHello*)pl;
		if (p->arch != hello->arch) {
			p->arch = hello->arch;
			publish_peers();
		}
		char nm[MBR_NAME_MAX];
		memcpy(nm, (void*)hello->name, MBR_NAME_MAX);
		nm[MBR_NAME_MAX - 1] = 0;
		LOG("peer %d is '%s', arch %d\r\n", p->id, nm, hello->arch);
		return;
	}
	if (h->type == MBR_WIRE_RESULT && h->len >= sizeof(MbrWireResult)) {
		const MbrWireResult* r = (const MbrWireResult*)pl;
		for (int i = 0; i < MAX_OUTQ; i++) {
			OutXfer* o = &p->q[i];
			if (o->state != OX_FREE && (uint32_t)o->xfer == h->tag) {
				LOG("xfer %x delivered to peer %d: %s\r\n", o->xfer, p->id, MaibraStrError(r->result));
				MaibraNote(MBR_NOTE_DELIVERED, p->id, r->result, 0);
				MaibraDone(o->xfer, r->result);
				o->state = OX_FREE;
				/* one connection per batch of transfers: a link that went
				 * quiet in between (Wi-Fi, a router dropping idle TCP) is
				 * never reused, the next transfer dials afresh */
				bool more = false;
				for (int k = 0; k < MAX_OUTQ; k++)
					if (p->q[k].state != OX_FREE)
						more = true;
				if (!more)
					p->idle_close = true;
				return;
			}
		}
	}
}

/* ---- inbound ---- */

static InXfer* ix_find(int in, uint32_t tag) {
	for (int i = 0; i < MAX_INXFER; i++)
		if (g_ix[i].state != IX_FREE && g_ix[i].in == in && g_ix[i].tag == tag)
			return &g_ix[i];
	return NULL;
}

static void send_result(int in, uint32_t tag, int32_t result) {
	if (in < 0 || !g_in[in].used)
		return;
	MbrWireResult r;
	r.result = result;
	r.reserved = 0;
	MbrWireQueue(g_in[in].conn, MBR_WIRE_RESULT, tag, &r, sizeof(r), NULL, 0);
}

static void inbound_accept(void) {
	for (;;) {
		sockaddr_in peer;
		socklen_t len = sizeof(peer);
		memset(&peer, 0, sizeof(peer));
		int fd = accept(g_listen, (sockaddr*)&peer, &len);
		if (fd < 0)
			return;
		int slot = -1;
		for (int i = 0; i < MAX_IN; i++)
			if (!g_in[i].used) {
				slot = i;
				break;
			}
		if (slot < 0) {
			_KeCloseFile(fd);
			continue;
		}
		InConn* c = &g_in[slot];
		memset(c, 0, sizeof(*c));
		c->conn = conn_new(fd);
		if (!c->conn)
			continue;
		c->used = true;
		c->ip = peer.sin_addr.s_addr;
		c->peer_id = 0x8000u + (uint32_t)slot;          /* unknown sender */
		for (int i = 0; i < g_npeers; i++)
			if (g_peers[i].ip == peer.sin_addr.s_addr)
				c->peer_id = g_peers[i].id;
		send_hello(c->conn);
		LOG("inbound connection %d (origin peer %d)\r\n", slot, c->peer_id);
		MaibraNote(MBR_NOTE_INCOMING, c->peer_id, MBR_VIA_NETWORK, 0);
	}
}

static void inbound_close(int in) {
	for (int i = 0; i < MAX_INXFER; i++) {
		InXfer* x = &g_ix[i];
		if (x->state == IX_FREE || x->in != in)
			continue;
		if (x->state == IX_FILLING) {
			MaibraDiscard(x->xfer);
			x->state = IX_FREE;
		} else {
			x->in = -1;                    /* finishes locally, nobody to tell */
		}
	}
	conn_free(g_in[in].conn);
	memset(&g_in[in], 0, sizeof(g_in[in]));
	LOG("inbound connection %d closed\r\n", in);
}

static void inbound_frame(int in, const MbrWireHdr* h, const uint8_t* pl) {
	InConn* c = &g_in[in];
	switch (h->type) {
	case MBR_WIRE_HELLO:
		if (h->len >= sizeof(MbrWireHello)) {
			const MbrWireHello* hello = (const MbrWireHello*)pl;
			strncpy(c->name, hello->name, MBR_NAME_MAX - 1);
			c->name[MBR_NAME_MAX - 1] = 0;
			/* a device that talks to us can be talked back to */
			Peer* pr = c->bt ? bt_peer_learn(c->bt_addr, c->name, 0, true)
							 : peer_learn(c->ip, g_port, hello->arch, c->name, 0);
			if (pr)
				c->peer_id = pr->id;
		}
		return;
	case MBR_WIRE_OFFER: {
		if (h->len < sizeof(MbrWireOffer))
			return;
		const MbrWireOffer* of = (const MbrWireOffer*)pl;
		int slot = -1;
		for (int i = 0; i < MAX_INXFER; i++)
			if (g_ix[i].state == IX_FREE) {
				slot = i;
				break;
			}
		int32_t id = -1;
		int rc = slot < 0 ? MBR_E_BUSY : MaibraCreate(of->size, &id);
		if (rc != MBR_OK) {
			LOG("cannot take %d bytes from '%s': %s\r\n", of->size, c->name, MaibraStrError(rc));
			send_result(in, h->tag, rc);
			return;
		}
		InXfer* x = &g_ix[slot];
		memset(x, 0, sizeof(*x));
		x->state = IX_FILLING;
		x->in = in;
		x->tag = h->tag;
		x->xfer = id;
		x->size = of->size;
		x->offer = *of;
		return;
	}
	case MBR_WIRE_DATA: {
		InXfer* x = ix_find(in, h->tag);
		if (!x || x->state != IX_FILLING || h->len < sizeof(MbrWireData))
			return;
		const MbrWireData* d = (const MbrWireData*)pl;
		int rc = MaibraWrite(x->xfer, d->offset, pl + sizeof(MbrWireData), h->len - (uint32_t)sizeof(MbrWireData));
		if (rc != MBR_OK) {
			LOG("WRITE failed: %s\r\n", MaibraStrError(rc));
			MaibraDiscard(x->xfer);
			send_result(in, x->tag, rc);
			x->state = IX_FREE;
		}
		return;
	}
	case MBR_WIRE_END: {
		InXfer* x = ix_find(in, h->tag);
		if (!x || x->state != IX_FILLING)
			return;
		int rc = MaibraSeal(x->xfer);
		if (rc == MBR_OK)
			rc = MaibraBeginRemoteEx(x->xfer, c->peer_id, x->offer.mode, x->offer.w, x->offer.h);
		if (rc != MBR_OK) {
			LOG("cannot begin xfer from '%s': %s\r\n", c->name, MaibraStrError(rc));
			MaibraDiscard(x->xfer);
			send_result(in, x->tag, rc);
			x->state = IX_FREE;
			return;
		}
		x->state = IX_BEGUN;
		LOG("xfer %x (%d bytes) from '%s' is now dragging here as %x\r\n", x->tag, x->size, c->name, x->xfer);
		return;
	}
	case MBR_WIRE_ABORT: {
		InXfer* x = ix_find(in, h->tag);
		if (x && x->state == IX_FILLING) {
			MaibraDiscard(x->xfer);
			x->state = IX_FREE;
		}
		return;
	}
	}
}

/* a transfer we injected has ended locally: report it back */
static void inbound_complete(const MbrEvent* ev) {
	for (int i = 0; i < MAX_INXFER; i++) {
		InXfer* x = &g_ix[i];
		if (x->state != IX_BEGUN || x->xfer != ev->xfer)
			continue;
		send_result(x->in, x->tag, ev->status);
		x->state = IX_FREE;
		return;
	}
}

/* ---- main loop ---- */

static void kernel_events(void) {
	MbrEvent ev;
	while (MaibraNextEvent(&ev, 0) == MBR_OK) {
		switch (ev.type) {
		case MBR_EVT_OUTBOUND:
			outbound_add(&ev);
			break;
		case MBR_EVT_COMPLETE:
			inbound_complete(&ev);
			break;
		default:
			break;
		}
	}
}

int main(int argc, char* argv[]) {
	(void)argc;
	(void)argv;
	load_config();
	int rc = MaibraOpen(MBR_ROLE_TRANSPORT, "maibrad");
	if (rc != MBR_OK) {
		LOG("cannot register as transport: %s\r\n", MaibraStrError(rc));
		return 1;
	}
	g_instance = (uint32_t)(_KeGetCurrentMS() * 2654435761u) ^ ((uint32_t)_KeGetProcessID() << 16) ^ 0x5A5Au;
	if (!g_instance)
		g_instance = 1;
	open_listener();
	open_discovery();
	open_bluetooth();
	publish_peers();

	struct pollfd fds[1 + MBR_MAX_PEERS + MAX_IN];
	for (;;) {
		bool busy = false;
		for (int i = 0; i < g_npeers; i++)
			busy |= outbound_pump(&g_peers[i]);

		int n = 0;
		int map_peer[MBR_MAX_PEERS + MAX_IN + 1], map_in[MBR_MAX_PEERS + MAX_IN + 1];
		if (g_listen >= 0) {
			fds[n].fd = g_listen;
			fds[n].events = POLLIN;
			fds[n].revents = 0;
			map_peer[n] = -1;
			map_in[n] = -1;
			n++;
		}
		for (int i = 0; i < g_npeers; i++) {
			if (!g_peers[i].out || g_peers[i].out->io)
				continue;
			fds[n].fd = g_peers[i].out->fd;
			fds[n].events = POLLIN | (MbrWireTxPending(g_peers[i].out) ? POLLOUT : 0);
			fds[n].revents = 0;
			map_peer[n] = i;
			map_in[n] = -1;
			n++;
		}
		for (int i = 0; i < MAX_IN; i++) {
			if (!g_in[i].used || g_in[i].conn->io)
				continue;
			fds[n].fd = g_in[i].conn->fd;
			fds[n].events = POLLIN | (MbrWireTxPending(g_in[i].conn) ? POLLOUT : 0);
			fds[n].revents = 0;
			map_peer[n] = -1;
			map_in[n] = i;
			n++;
		}
		/* Bluetooth streams have no descriptor: every pass looks at them */
		int nbt = 0;
		for (int i = 0; i < g_npeers; i++)
			if (g_peers[i].out && g_peers[i].out->io) {
				map_peer[n + nbt] = i;
				map_in[n + nbt] = -1;
				nbt++;
			}
		for (int i = 0; i < MAX_IN; i++)
			if (g_in[i].used && g_in[i].conn->io) {
				map_peer[n + nbt] = -1;
				map_in[n + nbt] = i;
				nbt++;
			}
		poll(fds, (nfds_t)n, busy ? 0 : (nbt ? 10 : 20));
		n += nbt;

		if (g_listen >= 0)
			inbound_accept();
		for (int k = 0; k < n; k++) {
			if (map_peer[k] >= 0) {
				Peer* p = &g_peers[map_peer[k]];
				if (!p->out)
					continue;
				int r;
				while ((r = MbrWirePoll(p->out)) == 1) {
					const uint8_t* pl;
					const MbrWireHdr* h = MbrWireFrame(p->out, &pl);
					outbound_frame(p, h, pl);
					MbrWireConsume(p->out);
				}
				if (r < 0 || MbrWireFlush(p->out) != MBR_OK) {
					peer_fail(p, "connection lost");
				} else if (p->idle_close && !MbrWireTxPending(p->out)) {
					bool more = false;
					for (int q = 0; q < MAX_OUTQ; q++)
						if (p->q[q].state != OX_FREE)
							more = true;
					if (!more) {
						conn_free(p->out);
						p->out = NULL;
						p->noted = false;
						LOG("peer %d '%s': done, connection closed\r\n", p->id, p->name);
					}
				}
				p->idle_close = false;
			} else if (map_in[k] >= 0) {
				int i = map_in[k];
				if (!g_in[i].used)
					continue;
				int r;
				while ((r = MbrWirePoll(g_in[i].conn)) == 1) {
					const uint8_t* pl;
					const MbrWireHdr* h = MbrWireFrame(g_in[i].conn, &pl);
					inbound_frame(i, h, pl);
					MbrWireConsume(g_in[i].conn);
				}
				if (r < 0 || MbrWireFlush(g_in[i].conn) != MBR_OK)
					inbound_close(i);
			}
		}
		kernel_events();
		discovery_tick();
		bt_tick();
		/* results queued by kernel_events go out without waiting a poll period */
		for (int i = 0; i < MAX_IN; i++)
			if (g_in[i].used && MbrWireTxPending(g_in[i].conn) && MbrWireFlush(g_in[i].conn) != MBR_OK)
				inbound_close(i);
		for (int i = 0; i < g_npeers; i++)
			if (g_peers[i].out && MbrWireTxPending(g_peers[i].out) && MbrWireFlush(g_peers[i].out) != MBR_OK)
				peer_fail(&g_peers[i], "connection lost");
	}
	return 0;
}
