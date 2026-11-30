/**
 * mbrwire.cpp -- framing for the Maibra device-to-device protocol. See mbrwire.h.
 */
#include "mbrwire.h"
#include <string.h>
#include <errno.h>
#include <sys/socket.h>
#include <sys/_kefile.h>

extern "C" void MbrWireInit(MbrWireConn* c, int fd) {
	memset(c, 0, sizeof(*c));
	c->fd = fd;
	int one = 1;
	setsockopt(fd, SOL_SOCKET, SO_NONBLOCK, &one, sizeof(one));
}

extern "C" void MbrWireInitIo(MbrWireConn* c, const MbrWireIo* io, void* ctx) {
	memset(c, 0, sizeof(*c));
	c->fd = -1;
	c->io = io;
	c->io_ctx = ctx;
}

static int conn_open(const MbrWireConn* c) {
	return c->fd >= 0 || c->io;
}

extern "C" void MbrWireClose(MbrWireConn* c) {
	if (c->io && c->io->close)
		c->io->close(c->io_ctx);
	c->io = NULL;
	if (c->fd >= 0)
		_KeCloseFile(c->fd);
	c->fd = -1;
	c->rx_have = 0;
	c->tx_off = c->tx_len = 0;
}

extern "C" uint32_t MbrWireTxSpace(const MbrWireConn* c) {
	return MBR_WIRE_TXBUF - c->tx_len;
}

extern "C" int MbrWireTxPending(const MbrWireConn* c) {
	return c->tx_len != 0;
}

extern "C" int MbrWireQueue(MbrWireConn* c, uint16_t type, uint32_t tag, const void* head, uint32_t head_len,
							const void* tail, uint32_t tail_len) {
	uint32_t payload = head_len + tail_len;
	if (payload > MBR_WIRE_MAX_PAYLOAD)
		return MBR_E_INVAL;
	uint32_t need = sizeof(MbrWireHdr) + payload;
	if (need > MbrWireTxSpace(c))
		return MBR_E_BUSY;
	if (c->tx_off + c->tx_len + need > MBR_WIRE_TXBUF) {
		memmove(c->tx, c->tx + c->tx_off, c->tx_len);   /* compact */
		c->tx_off = 0;
	}
	uint8_t* p = c->tx + c->tx_off + c->tx_len;
	MbrWireHdr h;
	h.magic = MBR_WIRE_MAGIC;
	h.type = type;
	h.flags = 0;
	h.tag = tag;
	h.len = payload;
	memcpy(p, &h, sizeof(h));
	if (head_len)
		memcpy(p + sizeof(h), (void*)head, head_len);
	if (tail_len)
		memcpy(p + sizeof(h) + head_len, (void*)tail, tail_len);
	c->tx_len += need;
	return MBR_OK;
}

extern "C" int MbrWireFlush(MbrWireConn* c) {
	if (!conn_open(c))
		return MBR_E_NETWORK;
	while (c->tx_len) {
		long n;
		if (c->io) {
			n = c->io->send(c->io_ctx, c->tx + c->tx_off, c->tx_len);
		} else {
			iovec iov;
			iov.iov_base = c->tx + c->tx_off;
			iov.iov_len = c->tx_len;
			msghdr m;
			memset(&m, 0, sizeof(m));
			m.msg_iov = &iov;
			m.msg_iovlen = 1;
			n = (long)sendmsg(c->fd, &m, 0);
		}
		if (n == -EAGAIN || n == 0)
			return MBR_OK;                   /* socket full: try again later */
		if (n < 0)
			return MBR_E_NETWORK;
		c->tx_off += (uint32_t)n;
		c->tx_len -= (uint32_t)n;
	}
	c->tx_off = 0;
	return MBR_OK;
}

extern "C" int MbrWirePoll(MbrWireConn* c) {
	if (!conn_open(c))
		return MBR_E_NETWORK;
	for (;;) {
		uint32_t want;
		if (c->rx_have < sizeof(MbrWireHdr)) {
			want = sizeof(MbrWireHdr) - c->rx_have;
		} else {
			const MbrWireHdr* h = (const MbrWireHdr*)c->rx;
			if (h->magic != MBR_WIRE_MAGIC || h->len > MBR_WIRE_MAX_PAYLOAD)
				return MBR_E_NETWORK;
			uint32_t total = sizeof(MbrWireHdr) + h->len;
			if (c->rx_have == total)
				return 1;
			want = total - c->rx_have;
		}
		long n = c->io ? c->io->recv(c->io_ctx, c->rx + c->rx_have, want)
					   : (long)recvfrom(c->fd, c->rx + c->rx_have, want, 0, NULL, NULL);
		if (n == -EAGAIN)
			return 0;
		if (n <= 0)
			return MBR_E_NETWORK;            /* 0: the peer closed */
		c->rx_have += (uint32_t)n;
	}
}

extern "C" const MbrWireHdr* MbrWireFrame(const MbrWireConn* c, const uint8_t** payload) {
	if (payload)
		*payload = c->rx + sizeof(MbrWireHdr);
	return (const MbrWireHdr*)c->rx;
}

extern "C" void MbrWireConsume(MbrWireConn* c) {
	c->rx_have = 0;
}
