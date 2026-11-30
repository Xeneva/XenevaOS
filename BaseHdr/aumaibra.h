/**
 * aumaibra.h -- Maibra transfer broker ABI (/dev/maibra), shared by the kernel
 * and user space. Design: Docs/Development/Maibra.md.
 *
 * The kernel's job is to move one byte buffer (a "transfer") from the process
 * that made it to the process the user dropped it on, and to free the kernel
 * pages as soon as the transfer is finished. It does not look inside the bytes:
 * the parcel format and the network protocol live in Libs/Maibra.
 *
 *   source app      CREATE(size) -> WRITE ... -> SEAL -> BEGIN(window, rect)
 *   compositor      gets DRAG_BEGIN, later DROP(xfer, target)
 *   receiver app    gets OFFER, then ACCEPT -> READ ... -> DONE(result)
 *   source app      gets COMPLETE(result); the kernel pages are already freed
 *
 * Over the network the transport daemon (maibrad) stands in on both ends: a
 * drop on a peer hands the transfer to it (OUTBOUND, it READs and sends, then
 * DONE), and a transfer arriving from a peer is re-created by it with CREATE /
 * WRITE / SEAL / BEGIN(origin_peer) and then follows the local path.
 *
 * Only the registered compositor may DROP, so a transfer reaches a process
 * only because the user released it over that process's window.
 *
 * Waiting: a sleeping syscall resumes in user space, not in its C caller, so
 * MBR_IOC_WAIT returns nothing useful; call MBR_IOC_NEXT_EVENT after it.
 * Every other ioctl returns MBR_OK or an MBR_E_* code.
 */
#ifndef __AUMAIBRA_H__
#define __AUMAIBRA_H__

#include <stdint.h>

#define MBR_DEVICE_PATH        "/dev/maibra"

#define MBR_NAME_MAX           24
#define MBR_MAX_XFER_BYTES     (4u * 1024u * 1024u)     /* one transfer               */
#define MBR_MAX_TOTAL_BYTES    (32u * 1024u * 1024u)    /* all live transfers         */
#define MBR_MAX_XFERS          16
#define MBR_MAX_XFERS_PER_PROC 4
#define MBR_MAX_ENDPOINTS      32
#define MBR_MAX_PEERS          8
#define MBR_EVENT_QUEUE        32
#define MBR_OFFER_TIMEOUT_MS   5000                     /* OFFERED -> expired         */
#define MBR_WAIT_MAX_MS        5000

/* PostEvent::type used for the postbox doorbell (MBR_REG_POSTBOX). dword is the
 * MBR_EVT_* type, dword2 the transfer id; fetch the event with NEXT_EVENT. */
#define MBR_POSTBOX_EVENT      190

/* the video group Init gives the compositor (Process/Init/_init.cpp GROUP_VIDEO) */
#define MBR_GID_VIDEO          21

/* ---- ioctl codes ------------------------------------------------------- */
#define MBR_IOC_REGISTER       0x5701   /* MbrRegister                                */
#define MBR_IOC_UNREGISTER     0x5702   /* NULL                                       */
#define MBR_IOC_CREATE         0x5703   /* MbrCreate                                  */
#define MBR_IOC_WRITE          0x5704   /* MbrIo (source, while FILLING)              */
#define MBR_IOC_SEAL           0x5705   /* MbrRef                                     */
#define MBR_IOC_BEGIN          0x5706   /* MbrBegin                                   */
#define MBR_IOC_DROP           0x5707   /* MbrDrop (compositor only)                  */
#define MBR_IOC_ACCEPT         0x5708   /* MbrAccept (receiver of an OFFER)           */
#define MBR_IOC_READ           0x5709   /* MbrIo (receiver after ACCEPT, transport)   */
#define MBR_IOC_REJECT         0x570A   /* MbrRef                                     */
#define MBR_IOC_DONE           0x570B   /* MbrDone (receiver, transport)              */
#define MBR_IOC_DISCARD        0x570C   /* MbrRef (source, before BEGIN)              */
#define MBR_IOC_WAIT           0x570D   /* MbrWait (sleeps)                           */
#define MBR_IOC_NEXT_EVENT     0x570E   /* MbrEvent                                   */
#define MBR_IOC_SET_PEERS      0x570F   /* MbrPeerList (transport only)               */
#define MBR_IOC_GET_PEERS      0x5710   /* MbrPeerList                                */
#define MBR_IOC_STATS          0x5711   /* MbrStats                                   */
#define MBR_IOC_NOTE           0x5712   /* MbrEvent: transport -> compositor notice   */

/* ---- results ----------------------------------------------------------- */
#define MBR_OK                 0
#define MBR_E_PERM            -1        /* caller may not do this                     */
#define MBR_E_INVAL           -2        /* bad argument / pointer                     */
#define MBR_E_NOENT           -3        /* no such transfer / peer / endpoint         */
#define MBR_E_BUSY            -4        /* table full, role taken                     */
#define MBR_E_NOMEM           -5        /* over the byte budget or out of pages       */
#define MBR_E_STATE           -6        /* transfer is not in a state that allows it  */
#define MBR_E_NOREG           -7        /* caller has not registered                  */
#define MBR_E_NOCOMP          -8        /* no compositor registered                   */
#define MBR_E_NOTARGET        -9        /* drop target has no accepting endpoint      */
#define MBR_E_EMPTY          -10        /* NEXT_EVENT: nothing queued                 */
#define MBR_E_FAULT          -11        /* user buffer not mapped                     */
/* COMPLETE results the kernel produces itself (receivers may report any value) */
#define MBR_E_REJECTED       -20
#define MBR_E_TIMEOUT        -21
#define MBR_E_CANCELLED      -22
#define MBR_E_DEAD           -23        /* the other side's process went away         */
#define MBR_E_NETWORK        -24        /* transport failed to deliver                */

/* ---- registration ------------------------------------------------------ */
#define MBR_ROLE_COMPOSITOR    (1u << 0)  /* one system-wide; daemons or video group */
#define MBR_ROLE_TRANSPORT     (1u << 1)  /* one system-wide; daemons group          */
#define MBR_REG_ACCEPT         (1u << 8)  /* this process takes offers               */
#define MBR_REG_POSTBOX        (1u << 9)  /* also ring the caller thread's postbox   */

typedef struct {
	uint32_t flags;               /* MBR_ROLE_* | MBR_REG_*                       */
	char name[MBR_NAME_MAX];      /* shown in logs                                */
} MbrRegister;

/* ---- transfers --------------------------------------------------------- */
#define MBR_MODE_COPY          0
#define MBR_MODE_MOVE          1
#define MBR_MODE_MASK          0xFF
/* flag: the element can live on the desktop (MAIBRA_EL_DESKTOP); the
 * compositor takes it when it is dropped outside any window or arrives
 * from another device */
#define MBR_MODE_F_DESKTOP     0x100

typedef struct {
	uint32_t size;                /* 1 .. MBR_MAX_XFER_BYTES                      */
	int32_t xfer;                 /* out                                          */
} MbrCreate;

typedef struct {
	int32_t xfer;
	uint32_t offset;
	void* buf;
	uint32_t len;
	uint32_t done;                /* out: bytes copied                            */
} MbrIo;

typedef struct {
	int32_t xfer;
	int32_t reserved;
} MbrRef;

typedef struct {
	int32_t xfer;
	uint32_t mode;                /* MBR_MODE_*                                   */
	uint32_t window;              /* source window handle (0 if none)             */
	int32_t x, y, w, h;           /* widget rectangle on screen                   */
	uint32_t origin_peer;         /* transport only: peer the bytes came from     */
	uint32_t reserved;
} MbrBegin;

#define MBR_TARGET_CANCEL      0
#define MBR_TARGET_PID         1  /* target = process id                         */
#define MBR_TARGET_TID         2  /* target = thread id (postbox / window owner) */
#define MBR_TARGET_PEER        3  /* target = remote peer id                      */

typedef struct {
	int32_t xfer;
	uint32_t kind;                /* MBR_TARGET_*                                 */
	int32_t target;
	uint32_t window;              /* target window handle                         */
	int32_t x, y;                 /* drop point, target-window relative          */
} MbrDrop;

typedef struct {
	int32_t xfer;
	uint32_t size;                /* out                                          */
	int32_t origin_pid;           /* out: source process (transport for remote)  */
	uint32_t origin_peer;         /* out: 0 for a local transfer                  */
} MbrAccept;

typedef struct {
	int32_t xfer;
	int32_t result;               /* MBR_OK or the receiver's error               */
} MbrDone;

typedef struct {
	uint32_t timeout_ms;          /* 1 .. MBR_WAIT_MAX_MS                         */
	uint32_t reserved;
} MbrWait;

/* ---- events ------------------------------------------------------------ */
#define MBR_EVT_DRAG_BEGIN     1  /* to compositor: a sealed transfer wants a drop */
#define MBR_EVT_DRAG_CANCEL    2  /* to compositor: source gone before the drop    */
#define MBR_EVT_OFFER          3  /* to receiver: a transfer was dropped on you    */
#define MBR_EVT_COMPLETE       4  /* to source: final result, pages already freed  */
#define MBR_EVT_OUTBOUND       5  /* to transport: send this transfer to a peer    */
#define MBR_EVT_PEERS          6  /* to everyone: the peer list changed            */
#define MBR_EVT_NOTE           7  /* to compositor: what the transport is doing:
                                     mode = MBR_NOTE_*, peer, status, x = reason */

/* MBR_EVT_NOTE codes */
#define MBR_NOTE_CONNECTING    1  /* status = MBR_VIA_*                              */
#define MBR_NOTE_CONNECTED     2  /* status = MBR_VIA_*                              */
#define MBR_NOTE_FAILED        3  /* status = MBR_VIA_*, x = MBR_WHY_*               */
#define MBR_NOTE_DELIVERED     4  /* status = the receiver's result (MBR_OK ...)     */
#define MBR_NOTE_INCOMING      5  /* status = MBR_VIA_*                              */

#define MBR_VIA_NONE           0
#define MBR_VIA_BLUETOOTH      1
#define MBR_VIA_NETWORK        2

#define MBR_WHY_PAGE           1  /* Bluetooth: the device did not answer the page   */
#define MBR_WHY_CHANNEL        2  /* Bluetooth: link up, transfer channel refused    */
#define MBR_WHY_BUSY           3  /* Bluetooth: the radio is linked elsewhere        */
#define MBR_WHY_CONNECT        4  /* network: TCP connect failed                     */
#define MBR_WHY_LOST           5  /* the connection dropped                          */
#define MBR_WHY_OTHER          6

typedef struct {
	uint32_t type;                /* MBR_EVT_*                                    */
	int32_t xfer;
	int32_t status;               /* COMPLETE: result                             */
	uint32_t size;
	int32_t pid;                  /* DRAG_BEGIN / OFFER: source process           */
	uint32_t peer;                /* origin peer (OFFER, DRAG_BEGIN) or dest peer */
	uint32_t window;
	uint32_t mode;
	int32_t x, y, w, h;
} MbrEvent;

/* ---- peers ------------------------------------------------------------- */
#define MBR_ARCH_ARM64         1
#define MBR_ARCH_X64           2

typedef struct {
	uint32_t id;                  /* nonzero, chosen by the transport             */
	uint32_t arch;                /* MBR_ARCH_*                                   */
	char name[MBR_NAME_MAX];
	uint8_t via;                  /* MBR_VIA_*: how a transfer would go now        */
	int8_t rssi;                  /* Bluetooth signal, dBm (via Bluetooth)         */
	uint16_t reserved;
} MbrPeer;

typedef struct {
	uint32_t count;
	uint32_t reserved;
	MbrPeer peers[MBR_MAX_PEERS];
} MbrPeerList;

typedef struct {
	uint32_t live_xfers;
	uint32_t live_pages;          /* kernel pages held by transfers right now     */
	uint32_t endpoints;
	uint32_t total_created;
	uint32_t total_completed;
	uint32_t reserved;
} MbrStats;

#endif
