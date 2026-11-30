/**
 * mbrwire.h -- the Maibra device-to-device protocol (maibrad <-> maibrad).
 *
 * One TCP connection per direction: the sending daemon connects to the peer's
 * port and pushes transfers; results come back on the same connection.
 *
 *   sender                          receiver
 *   HELLO(name, arch)        ->
 *                            <-     HELLO(name, arch)
 *   OFFER(tag, size, rect)   ->     CREATE(size)
 *   DATA(tag, offset, bytes) ->     WRITE           (MBR_WIRE_CHUNK per frame)
 *   END(tag)                 ->     SEAL + BEGIN(origin_peer)
 *                                   ... local drag and drop, receiver DONE ...
 *                            <-     RESULT(tag, result)
 *   DONE(xfer, result) in the kernel; the source app gets COMPLETE
 *
 * A tag is the sender's kernel transfer id. Every frame is a 16-byte header and
 * a payload of at most MBR_WIRE_MAX_PAYLOAD bytes, little-endian.
 *
 * MbrWireConn is a non-blocking connection with a send queue: a daemon that
 * talks to itself over 127.0.0.1 must never block in send while its own
 * receive side is waiting to be read.
 */
#ifndef __MBR_WIRE_H__
#define __MBR_WIRE_H__

#include <stdint.h>
#include <aumaibra.h>

#define MBR_WIRE_MAGIC        0x5752424Du   /* "MBRW" */
#define MBR_WIRE_VERSION      1
#define MBR_WIRE_PORT         47800
#define MBR_WIRE_CHUNK        16384
#define MBR_WIRE_MAX_PAYLOAD  (MBR_WIRE_CHUNK + 64)
#define MBR_WIRE_TXBUF        (64 * 1024)

#define MBR_WIRE_HELLO        1
#define MBR_WIRE_OFFER        2
#define MBR_WIRE_DATA         3
#define MBR_WIRE_END          4
#define MBR_WIRE_RESULT       5
#define MBR_WIRE_ABORT        6

typedef struct {
	uint32_t magic;
	uint16_t type;
	uint16_t flags;
	uint32_t tag;
	uint32_t len;                   /* payload bytes after this header */
} MbrWireHdr;

typedef struct {
	uint32_t version;
	uint32_t arch;                  /* MBR_ARCH_* */
	char name[MBR_NAME_MAX];
} MbrWireHello;

typedef struct {
	uint32_t size;
	uint32_t mode;
	uint32_t window;
	int32_t x, y, w, h;
	uint32_t reserved;
} MbrWireOffer;

typedef struct {
	uint32_t offset;                /* followed by the data bytes */
	uint32_t reserved;
} MbrWireData;

typedef struct {
	int32_t result;
	uint32_t reserved;
} MbrWireResult;

/* a byte stream that is not a socket (Maibra over Bluetooth, maibrad) */
typedef struct {
	long (*send)(void* ctx, const void* p, uint32_t n);  /* taken; 0 or -EAGAIN: later; <0: gone */
	long (*recv)(void* ctx, void* p, uint32_t n);        /* got; -EAGAIN: nothing yet; 0: closed */
	void (*close)(void* ctx);
} MbrWireIo;

typedef struct {
	int fd;
	const MbrWireIo* io;            /* instead of fd when set */
	void* io_ctx;
	/* receive: exactly one frame at a time */
	uint8_t rx[sizeof(MbrWireHdr) + MBR_WIRE_MAX_PAYLOAD];
	uint32_t rx_have;
	/* send queue */
	uint8_t tx[MBR_WIRE_TXBUF];
	uint32_t tx_off, tx_len;
} MbrWireConn;

#ifdef __cplusplus
extern "C" {
#endif

/* takes ownership of fd and makes it non-blocking */
void MbrWireInit(MbrWireConn* c, int fd);
/* the same over a stream the caller provides */
void MbrWireInitIo(MbrWireConn* c, const MbrWireIo* io, void* ctx);
void MbrWireClose(MbrWireConn* c);

/* bytes free in the send queue */
uint32_t MbrWireTxSpace(const MbrWireConn* c);
int MbrWireTxPending(const MbrWireConn* c);
/* queue one frame (header + head + tail); MBR_E_BUSY if it does not fit yet */
int MbrWireQueue(MbrWireConn* c, uint16_t type, uint32_t tag, const void* head, uint32_t head_len, const void* tail,
				 uint32_t tail_len);
/* send what the socket takes now; MBR_E_NETWORK if the connection is gone */
int MbrWireFlush(MbrWireConn* c);

/* read what has arrived; 1 when a whole frame is in (see MbrWireFrame), 0 if
 * not yet, MBR_E_NETWORK on EOF, error or a malformed header */
int MbrWirePoll(MbrWireConn* c);
/* the frame MbrWirePoll reported; valid until MbrWireConsume */
const MbrWireHdr* MbrWireFrame(const MbrWireConn* c, const uint8_t** payload);
void MbrWireConsume(MbrWireConn* c);

#ifdef __cplusplus
}
#endif

#endif
