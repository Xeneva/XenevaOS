/**
 * maibra.c -- Maibra transfer broker, /dev/maibra (ABI: BaseHdr/aumaibra.h,
 * design: Docs/Development/Maibra.md).
 *
 * The kernel moves one byte buffer from the process that made it to the
 * process the compositor dropped it on, and frees the pages the moment the
 * transfer ends, whichever way it ends (done, rejected, expired, cancelled, a
 * process died). Network delivery is a user-space transport (maibrad) that
 * reads outbound transfers and re-creates inbound ones through the same calls.
 *
 * Locking follows /dev/ipc (auipc.c): every ioctl runs inside a syscall, which
 * holds the BKL, and the tables are touched with interrupts masked. The only
 * sleeping call is WAIT; it checks its condition and sleeps with interrupts
 * still masked, so a wake-up cannot slip in between.
 *
 * Transfer data lives in individually allocated 4 KiB pages (order-0 pages are
 * the ones AuPmmngrReleasePage can give back), reached through P2V.
 */
#include <Ipc/maibra.h>
#include <Ipc/postbox.h>
#include <Fs/Dev/devhw.h>
#include <Fs/Dev/devfs.h>
#include <Fs/vfs.h>
#include <Cred/group.h>
#include <Mm/kmalloc.h>
#include <Mm/pmmngr.h>
#include <Drivers/uart.h>
#include <Hal/lowlevel.h>
#include <Hal/sched.h>
#include <Serv/sysserv.h>
#include <timer.h>
#include <fixup.h>
#include <aumaibra.h>
#include <string.h>
#include <_null.h>

#define MBR_PAGE				4096u
#define MBR_ACCEPTED_TIMEOUT_MS 60000  /* receiver accepted but never said DONE */
#define MBR_OUTBOUND_TIMEOUT_MS 120000 /* transport took it but never said DONE */
#define MBR_RESERVE_PAGES		2048   /* never take the last 8 MiB of RAM       */

enum {
	XS_FREE = 0,
	XS_FILLING,	 /* source is writing                                  */
	XS_SEALED,	 /* immutable, waiting for BEGIN                        */
	XS_DRAGGING, /* compositor knows it, waiting for DROP               */
	XS_OFFERED,	 /* dropped on a receiver, waiting for ACCEPT           */
	XS_ACCEPTED, /* receiver is reading                                 */
	XS_OUTBOUND, /* handed to the transport for a remote peer          */
};

typedef struct {
	bool used;
	AuProcess* owner;
	int pid;
	uint32_t flags; /* MBR_ROLE_* | MBR_REG_*            */
	char name[MBR_NAME_MAX];
	uint64_t notify_tid; /* postbox owner for the doorbell    */
	uint64_t waiter_tid; /* thread sleeping in WAIT, 0 if none */
	MbrEvent q[MBR_EVENT_QUEUE];
	int qhead, qcount;
	uint32_t dropped;
} MbrEndpoint;

typedef struct {
	int state;
	uint32_t gen;
	AuProcess* src; /* NULL once the source has gone     */
	int src_pid;
	AuProcess* dst; /* receiver or transport              */
	uint32_t size;
	uint32_t npages;
	uint64_t* phys; /* npages physical page addresses    */
	uint32_t mode, window;
	int32_t x, y, w, h;
	int32_t drop_x, drop_y;
	uint32_t drop_window;
	uint32_t origin_peer; /* came from the network             */
	uint32_t dest_peer;	  /* leaving through the network       */
	uint64_t deadline_ms; /* 0: none                           */
} MbrXfer;

static MbrEndpoint g_ep[MBR_MAX_ENDPOINTS];
static MbrXfer g_x[MBR_MAX_XFERS];
static MbrPeerList g_peers;
static int g_comp = -1;		 /* compositor endpoint slot          */
static int g_transport = -1; /* transport endpoint slot           */
static uint32_t g_live_pages;
static uint32_t g_total_created, g_total_completed;

/* ---- helpers ----------------------------------------------------------- */

static int32_t xfer_id(int slot) {
	return (int32_t)(((g_x[slot].gen & 0x7FFFFFu) << 8) | (uint32_t)slot);
}

static MbrXfer* xfer_get(int32_t id) {
	if (id < 0)
		return NULL;
	int slot = id & 0xFF;
	if (slot >= MBR_MAX_XFERS || g_x[slot].state == XS_FREE)
		return NULL;
	if ((((uint32_t)id) >> 8) != (g_x[slot].gen & 0x7FFFFFu))
		return NULL;
	return &g_x[slot];
}

static int xfer_slot(MbrXfer* x) {
	return (int)(x - g_x);
}

static MbrEndpoint* ep_of(AuProcess* proc) {
	if (!proc)
		return NULL;
	for (int i = 0; i < MBR_MAX_ENDPOINTS; i++)
		if (g_ep[i].used && g_ep[i].owner == proc)
			return &g_ep[i];
	return NULL;
}

static bool proc_has_group(AuProcess* proc, int gid) {
	if (proc->creds.gid == gid)
		return true;
	for (int i = 0; i < proc->creds.num_sgid; i++)
		if (proc->creds.sgid[i] == gid)
			return true;
	return false;
}

static void wake_tid(uint64_t tid) {
	if (!tid)
		return;
	AuThread* t = AuThreadFindByIDSleepList(tid);
	if (t)
		AuThreadMakeReady(t);
}

static void ep_push(MbrEndpoint* e, const MbrEvent* ev) {
	if (!e || !e->used)
		return;
	if (e->qcount >= MBR_EVENT_QUEUE) {
		e->dropped++;
		UARTDebugOut("[maibra]: event queue of '%s' full, event %d for xfer %x dropped\r\n",
					 e->name,
					 (int)ev->type,
					 ev->xfer);
		return;
	}
	e->q[(e->qhead + e->qcount) % MBR_EVENT_QUEUE] = *ev;
	e->qcount++;
	uint64_t w = e->waiter_tid;
	e->waiter_tid = 0;
	wake_tid(w);
	if ((e->flags & MBR_REG_POSTBOX) && e->notify_tid) {
		PostEvent pe;
		memset(&pe, 0, sizeof(pe));
		pe.type = MBR_POSTBOX_EVENT;
		pe.to_id = (uint16_t)e->notify_tid;
		pe.dword = ev->type;
		pe.dword2 = (uint32_t)ev->xfer;
		PostBoxPutEvent(&pe);
	}
}

static void push_to_proc(AuProcess* proc, const MbrEvent* ev) {
	ep_push(ep_of(proc), ev);
}

static void push_to_slot(int slot, const MbrEvent* ev) {
	if (slot >= 0)
		ep_push(&g_ep[slot], ev);
}

/* free the pages and the slot; no events */
static void xfer_free(MbrXfer* x) {
	if (x->phys) {
		for (uint32_t i = 0; i < x->npages; i++)
			if (x->phys[i])
				AuPmmngrReleasePage(x->phys[i]);
		kfree(x->phys);
	}
	g_live_pages -= x->npages;
	uint32_t gen = x->gen;
	memset(x, 0, sizeof(*x));
	x->gen = gen + 1; /* stale ids stop matching */
}

/* end a transfer: tell the source, then free everything */
static void xfer_finish(MbrXfer* x, int32_t result) {
	int32_t id = xfer_id(xfer_slot(x));
	if (x->src) {
		MbrEvent ev;
		memset(&ev, 0, sizeof(ev));
		ev.type = MBR_EVT_COMPLETE;
		ev.xfer = id;
		ev.status = result;
		ev.size = x->size;
		ev.peer = x->dest_peer;
		ev.mode = x->mode;
		push_to_proc(x->src, &ev);
	}
	UARTDebugOut("[maibra]: xfer %x from pid %d finished: %d (%d bytes, %d pages freed)\r\n",
				 id,
				 x->src_pid,
				 result,
				 x->size,
				 x->npages);
	g_total_completed++;
	xfer_free(x);
}

static void drag_cancel_event(MbrXfer* x) {
	MbrEvent ev;
	memset(&ev, 0, sizeof(ev));
	ev.type = MBR_EVT_DRAG_CANCEL;
	ev.xfer = xfer_id(xfer_slot(x));
	ev.pid = x->src_pid;
	push_to_slot(g_comp, &ev);
}

static void broadcast_peers(void) {
	MbrEvent ev;
	memset(&ev, 0, sizeof(ev));
	ev.type = MBR_EVT_PEERS;
	ev.size = g_peers.count;
	for (int i = 0; i < MBR_MAX_ENDPOINTS; i++)
		if (g_ep[i].used)
			ep_push(&g_ep[i], &ev);
}

static bool peer_known(uint32_t id) {
	for (uint32_t i = 0; i < g_peers.count; i++)
		if (g_peers.peers[i].id == id)
			return true;
	return false;
}

/* ---- process teardown --------------------------------------------------- */

static void maibra_gone_locked(AuProcess* proc) {
	int slot = -1;
	for (int i = 0; i < MBR_MAX_ENDPOINTS; i++)
		if (g_ep[i].used && g_ep[i].owner == proc)
			slot = i;

	for (int i = 0; i < MBR_MAX_XFERS; i++) {
		MbrXfer* x = &g_x[i];
		if (x->state == XS_FREE)
			continue;
		if (x->dst == proc &&
			(x->state == XS_OFFERED || x->state == XS_ACCEPTED || x->state == XS_OUTBOUND)) {
			x->dst = NULL;
			xfer_finish(x, MBR_E_DEAD);
			continue;
		}
		if (slot >= 0 && slot == g_comp && x->state == XS_DRAGGING && x->src != proc) {
			xfer_finish(x, MBR_E_CANCELLED); /* nobody left to drop it */
			continue;
		}
		if (x->src == proc) {
			if (x->state == XS_DRAGGING) {
				if (slot != g_comp)
					drag_cancel_event(x);
				x->src = NULL;
				xfer_finish(x, MBR_E_CANCELLED);
			} else if (x->state == XS_FILLING || x->state == XS_SEALED) {
				x->src = NULL;
				xfer_finish(x, MBR_E_CANCELLED);
			} else {
				/* already with a receiver or the transport: let it finish,
				 * nobody is told the result */
				x->src = NULL;
			}
		}
	}

	if (slot >= 0) {
		MbrEndpoint* e = &g_ep[slot];
		UARTDebugOut("[maibra]: endpoint '%s' (pid %d) removed\r\n", e->name, e->pid);
		bool was_transport = (slot == g_transport);
		if (slot == g_comp)
			g_comp = -1;
		if (was_transport)
			g_transport = -1;
		memset(e, 0, sizeof(*e));
		if (was_transport && g_peers.count) {
			memset(&g_peers, 0, sizeof(g_peers));
			broadcast_peers();
		}
	}
}

void AuMaibraProcessGone(AuProcess* proc) {
	if (!proc)
		return;
	uint64_t daif = read_daif();
	mask_irqs();
	maibra_gone_locked(proc);
	restore_daif(daif);
}

/* A dead process stays a zombie until reaped; release what it holds as soon as
 * anyone looks (same rule as ipc_prune_dead). Also expire stale transfers. */
static void maibra_housekeeping(void) {
	for (int i = 0; i < MBR_MAX_ENDPOINTS; i++)
		if (g_ep[i].used && g_ep[i].owner && (g_ep[i].owner->state & PROCESS_STATE_DIED))
			maibra_gone_locked(g_ep[i].owner);
	uint64_t now = AuGetCurrentMS();
	for (int i = 0; i < MBR_MAX_XFERS; i++) {
		MbrXfer* x = &g_x[i];
		if (x->state == XS_FREE || !x->deadline_ms || now < x->deadline_ms)
			continue;
		UARTDebugOut("[maibra]: xfer %x expired in state %d\r\n", xfer_id(i), x->state);
		xfer_finish(x, MBR_E_TIMEOUT);
	}
}

/* ---- operations ---------------------------------------------------------- */

static int do_register(AuProcess* proc, AuThread* thr, MbrRegister* r) {
	r->name[MBR_NAME_MAX - 1] = 0;
	uint32_t roles = r->flags & (MBR_ROLE_COMPOSITOR | MBR_ROLE_TRANSPORT);
	if (r->flags & ~(MBR_ROLE_COMPOSITOR | MBR_ROLE_TRANSPORT | MBR_REG_ACCEPT | MBR_REG_POSTBOX))
		return MBR_E_INVAL;
	bool daemon = AuHwdevCallerAllowed(proc);
	if ((roles & MBR_ROLE_COMPOSITOR) && !daemon && !proc_has_group(proc, MBR_GID_VIDEO))
		return MBR_E_PERM;
	if ((roles & MBR_ROLE_TRANSPORT) && !daemon)
		return MBR_E_PERM;

	MbrEndpoint* e = ep_of(proc);
	int slot = e ? (int)(e - g_ep) : -1;
	if ((roles & MBR_ROLE_COMPOSITOR) && g_comp >= 0 && g_comp != slot)
		return MBR_E_BUSY;
	if ((roles & MBR_ROLE_TRANSPORT) && g_transport >= 0 && g_transport != slot)
		return MBR_E_BUSY;
	if (!e) {
		for (int i = 0; i < MBR_MAX_ENDPOINTS; i++)
			if (!g_ep[i].used) {
				slot = i;
				break;
			}
		if (slot < 0)
			return MBR_E_BUSY;
		e = &g_ep[slot];
		memset(e, 0, sizeof(*e));
		e->used = true;
		e->owner = proc;
		e->pid = proc->proc_id;
	}
	/* a process drops a role by registering again without it */
	if (g_comp == slot && !(roles & MBR_ROLE_COMPOSITOR))
		g_comp = -1;
	if (g_transport == slot && !(roles & MBR_ROLE_TRANSPORT))
		g_transport = -1;
	e->flags = r->flags;
	memcpy(e->name, r->name, MBR_NAME_MAX);
	e->notify_tid = (r->flags & MBR_REG_POSTBOX) && thr ? thr->thread_id : 0;
	if (roles & MBR_ROLE_COMPOSITOR)
		g_comp = slot;
	if (roles & MBR_ROLE_TRANSPORT)
		g_transport = slot;
	UARTDebugOut("[maibra]: '%s' (pid %d) registered, flags %x\r\n", e->name, e->pid, e->flags);
	return MBR_OK;
}

static int do_create(AuProcess* proc, MbrCreate* r) {
	if (r->size == 0 || r->size > MBR_MAX_XFER_BYTES)
		return MBR_E_INVAL;
	int mine = 0, slot = -1;
	for (int i = 0; i < MBR_MAX_XFERS; i++) {
		if (g_x[i].state == XS_FREE) {
			if (slot < 0)
				slot = i;
		} else if (g_x[i].src == proc && g_x[i].state <= XS_DRAGGING) {
			mine++;
		}
	}
	if (mine >= MBR_MAX_XFERS_PER_PROC || slot < 0)
		return MBR_E_BUSY;
	uint32_t npages = (r->size + MBR_PAGE - 1) / MBR_PAGE;
	if ((uint64_t)(g_live_pages + npages) * MBR_PAGE > MBR_MAX_TOTAL_BYTES)
		return MBR_E_NOMEM;
	AuPmmStats st;
	AuPmmngrGetStats(&st);
	if (st.free_pages < (uint64_t)npages + MBR_RESERVE_PAGES)
		return MBR_E_NOMEM;
	uint64_t* phys = (uint64_t*)kmalloc(npages * sizeof(uint64_t));
	if (!phys)
		return MBR_E_NOMEM;
	memset(phys, 0, npages * sizeof(uint64_t));
	for (uint32_t i = 0; i < npages; i++) {
		uint64_t p = AuPmmngrAllocPage(AURORA_PAGE_NORMAL);
		if (p == PMM_INVALID_PHYS || p == 0) {
			for (uint32_t j = 0; j < i; j++)
				AuPmmngrReleasePage(phys[j]);
			kfree(phys);
			return MBR_E_NOMEM;
		}
		memset((void*)P2V(p), 0, MBR_PAGE); /* never hand out old contents */
		phys[i] = p;
	}
	MbrXfer* x = &g_x[slot];
	uint32_t gen = x->gen;
	memset(x, 0, sizeof(*x));
	x->gen = gen;
	x->state = XS_FILLING;
	x->src = proc;
	x->src_pid = proc->proc_id;
	x->size = r->size;
	x->npages = npages;
	x->phys = phys;
	g_live_pages += npages;
	g_total_created++;
	r->xfer = xfer_id(slot);
	return MBR_OK;
}

/* copy between user memory and the transfer's pages */
static int xfer_copy(MbrXfer* x, MbrIo* r, bool to_user) {
	r->done = 0;
	if (r->offset > x->size || r->len > x->size - r->offset)
		return MBR_E_INVAL;
	uint8_t* ubuf = (uint8_t*)r->buf;
	uint32_t off = r->offset, left = r->len;
	while (left) {
		uint32_t pg = off / MBR_PAGE, in = off % MBR_PAGE;
		uint32_t n = MBR_PAGE - in;
		if (n > left)
			n = left;
		uint8_t* k = (uint8_t*)P2V(x->phys[pg]) + in;
		long rem = to_user ? __bordoisila_copy_to_user_wide(ubuf, k, n)
						   : __bordoisila_copy_from_user(k, ubuf, n);
		if (rem != 0)
			return MBR_E_FAULT;
		ubuf += n;
		off += n;
		left -= n;
		r->done += n;
	}
	return MBR_OK;
}

static int do_write(AuProcess* proc, MbrIo* r) {
	MbrXfer* x = xfer_get(r->xfer);
	if (!x)
		return MBR_E_NOENT;
	if (x->src != proc)
		return MBR_E_PERM;
	if (x->state != XS_FILLING)
		return MBR_E_STATE;
	return xfer_copy(x, r, false);
}

static int do_read(AuProcess* proc, MbrIo* r) {
	MbrXfer* x = xfer_get(r->xfer);
	if (!x)
		return MBR_E_NOENT;
	if (x->dst != proc)
		return MBR_E_PERM;
	if (x->state != XS_ACCEPTED && x->state != XS_OUTBOUND)
		return MBR_E_STATE;
	return xfer_copy(x, r, true);
}

static int do_seal(AuProcess* proc, MbrRef* r) {
	MbrXfer* x = xfer_get(r->xfer);
	if (!x)
		return MBR_E_NOENT;
	if (x->src != proc)
		return MBR_E_PERM;
	if (x->state != XS_FILLING)
		return MBR_E_STATE;
	x->state = XS_SEALED;
	return MBR_OK;
}

static int do_begin(AuProcess* proc, MbrBegin* r) {
	MbrXfer* x = xfer_get(r->xfer);
	if (!x)
		return MBR_E_NOENT;
	if (x->src != proc)
		return MBR_E_PERM;
	if (x->state != XS_SEALED)
		return MBR_E_STATE;
	if ((r->mode & MBR_MODE_MASK) > MBR_MODE_MOVE ||
		(r->mode & ~(MBR_MODE_MASK | MBR_MODE_F_DESKTOP)))
		return MBR_E_INVAL;
	if (r->origin_peer && (g_transport < 0 || g_ep[g_transport].owner != proc))
		return MBR_E_PERM;
	if (g_comp < 0)
		return MBR_E_NOCOMP;
	x->mode = r->mode;
	x->window = r->window;
	x->x = r->x;
	x->y = r->y;
	x->w = r->w;
	x->h = r->h;
	x->origin_peer = r->origin_peer;
	x->state = XS_DRAGGING;
	MbrEvent ev;
	memset(&ev, 0, sizeof(ev));
	ev.type = MBR_EVT_DRAG_BEGIN;
	ev.xfer = r->xfer;
	ev.size = x->size;
	ev.pid = x->src_pid;
	ev.peer = x->origin_peer;
	ev.window = x->window;
	ev.mode = x->mode;
	ev.x = x->x;
	ev.y = x->y;
	ev.w = x->w;
	ev.h = x->h;
	push_to_slot(g_comp, &ev);
	UARTDebugOut("[maibra]: xfer %x (%d bytes) from pid %d dragging%s\r\n",
				 r->xfer,
				 x->size,
				 x->src_pid,
				 x->origin_peer ? " (remote origin)" : "");
	return MBR_OK;
}

static MbrEndpoint* find_target(uint32_t kind, int32_t target) {
	for (int i = 0; i < MBR_MAX_ENDPOINTS; i++) {
		MbrEndpoint* e = &g_ep[i];
		if (!e->used || !(e->flags & MBR_REG_ACCEPT) || !e->owner)
			continue;
		if (kind == MBR_TARGET_PID && e->pid == target)
			return e;
		if (kind == MBR_TARGET_TID) {
			AuProcess* p = e->owner;
			if (e->notify_tid == (uint64_t)target)
				return e;
			if (p->main_thread && p->main_thread->thread_id == (uint64_t)target)
				return e;
			for (int t = 0; t < p->num_thread && t < MAX_THREADS_PER_PROCESS; t++)
				if (p->threads[t] && p->threads[t]->thread_id == (uint64_t)target)
					return e;
		}
	}
	return NULL;
}

static int do_drop(AuProcess* proc, MbrDrop* r) {
	if (g_comp < 0 || g_ep[g_comp].owner != proc)
		return MBR_E_PERM;
	MbrXfer* x = xfer_get(r->xfer);
	if (!x)
		return MBR_E_NOENT;
	if (x->state != XS_DRAGGING)
		return MBR_E_STATE;
	MbrEvent ev;
	memset(&ev, 0, sizeof(ev));
	ev.xfer = r->xfer;
	ev.size = x->size;
	ev.pid = x->src_pid;
	ev.mode = x->mode;

	switch (r->kind) {
	case MBR_TARGET_CANCEL:
		xfer_finish(x, MBR_E_CANCELLED);
		return MBR_OK;
	case MBR_TARGET_PID:
	case MBR_TARGET_TID: {
		MbrEndpoint* e = find_target(r->kind, r->target);
		if (!e) {
			xfer_finish(x, MBR_E_NOTARGET);
			return MBR_OK;
		}
		if (e->owner == x->src) { /* dropped back on its own window */
			xfer_finish(x, MBR_E_CANCELLED);
			return MBR_OK;
		}
		x->dst = e->owner;
		x->drop_window = r->window;
		x->drop_x = r->x;
		x->drop_y = r->y;
		x->state = XS_OFFERED;
		x->deadline_ms = AuGetCurrentMS() + MBR_OFFER_TIMEOUT_MS;
		ev.type = MBR_EVT_OFFER;
		ev.peer = x->origin_peer;
		ev.window = r->window;
		ev.x = r->x;
		ev.y = r->y;
		ev.w = x->w;
		ev.h = x->h;
		ep_push(e, &ev);
		UARTDebugOut("[maibra]: xfer %x offered to '%s' (pid %d)\r\n", r->xfer, e->name, e->pid);
		return MBR_OK;
	}
	case MBR_TARGET_PEER: {
		if (g_transport < 0 || !peer_known((uint32_t)r->target)) {
			xfer_finish(x, MBR_E_NOTARGET);
			return MBR_OK;
		}
		x->dst = g_ep[g_transport].owner;
		x->dest_peer = (uint32_t)r->target;
		x->state = XS_OUTBOUND;
		x->deadline_ms = AuGetCurrentMS() + MBR_OUTBOUND_TIMEOUT_MS;
		ev.type = MBR_EVT_OUTBOUND;
		ev.peer = x->dest_peer;
		ev.window = x->window;
		ev.x = x->x;
		ev.y = x->y;
		ev.w = x->w;
		ev.h = x->h;
		push_to_slot(g_transport, &ev);
		UARTDebugOut(
			"[maibra]: xfer %x handed to the transport for peer %d\r\n", r->xfer, x->dest_peer);
		return MBR_OK;
	}
	}
	return MBR_E_INVAL;
}

static int do_accept(AuProcess* proc, MbrAccept* r) {
	MbrXfer* x = xfer_get(r->xfer);
	if (!x)
		return MBR_E_NOENT;
	if (x->dst != proc)
		return MBR_E_PERM;
	if (x->state != XS_OFFERED)
		return MBR_E_STATE;
	x->state = XS_ACCEPTED;
	x->deadline_ms = AuGetCurrentMS() + MBR_ACCEPTED_TIMEOUT_MS;
	r->size = x->size;
	r->origin_pid = x->src_pid;
	r->origin_peer = x->origin_peer;
	return MBR_OK;
}

static int do_reject(AuProcess* proc, MbrRef* r) {
	MbrXfer* x = xfer_get(r->xfer);
	if (!x)
		return MBR_E_NOENT;
	if (x->dst != proc)
		return MBR_E_PERM;
	if (x->state != XS_OFFERED)
		return MBR_E_STATE;
	xfer_finish(x, MBR_E_REJECTED);
	return MBR_OK;
}

static int do_done(AuProcess* proc, MbrDone* r) {
	MbrXfer* x = xfer_get(r->xfer);
	if (!x)
		return MBR_E_NOENT;
	if (x->dst != proc)
		return MBR_E_PERM;
	if (x->state != XS_ACCEPTED && x->state != XS_OUTBOUND)
		return MBR_E_STATE;
	xfer_finish(x, r->result);
	return MBR_OK;
}

static int do_discard(AuProcess* proc, MbrRef* r) {
	MbrXfer* x = xfer_get(r->xfer);
	if (!x)
		return MBR_E_NOENT;
	if (x->src != proc)
		return MBR_E_PERM;
	if (x->state == XS_DRAGGING)
		drag_cancel_event(x);
	else if (x->state != XS_FILLING && x->state != XS_SEALED)
		return MBR_E_STATE;
	g_total_completed++;
	xfer_free(x); /* the source asked: no COMPLETE */
	return MBR_OK;
}

static int do_next_event(MbrEndpoint* e, MbrEvent* out) {
	if (!e->qcount)
		return MBR_E_EMPTY;
	*out = e->q[e->qhead];
	e->qhead = (e->qhead + 1) % MBR_EVENT_QUEUE;
	e->qcount--;
	return MBR_OK;
}

static int do_set_peers(AuProcess* proc, MbrPeerList* r) {
	if (g_transport < 0 || g_ep[g_transport].owner != proc)
		return MBR_E_PERM;
	if (r->count > MBR_MAX_PEERS)
		return MBR_E_INVAL;
	for (uint32_t i = 0; i < r->count; i++) {
		if (!r->peers[i].id)
			return MBR_E_INVAL;
		r->peers[i].name[MBR_NAME_MAX - 1] = 0;
	}
	g_peers = *r;
	/* transfers queued for a peer that disappeared */
	for (int i = 0; i < MBR_MAX_XFERS; i++)
		if (g_x[i].state == XS_OUTBOUND && !peer_known(g_x[i].dest_peer))
			xfer_finish(&g_x[i], MBR_E_NETWORK);
	broadcast_peers();
	return MBR_OK;
}

/* ---- ioctl entry --------------------------------------------------------- */

typedef union {
	MbrRegister reg;
	MbrCreate create;
	MbrIo io;
	MbrRef ref;
	MbrBegin begin;
	MbrDrop drop;
	MbrAccept accept;
	MbrDone done;
	MbrWait wait;
	MbrEvent event;
	MbrPeerList peers;
	MbrStats stats;
} MbrArg;

static uint32_t arg_size(int code) {
	switch (code) {
	case MBR_IOC_REGISTER:
		return sizeof(MbrRegister);
	case MBR_IOC_CREATE:
		return sizeof(MbrCreate);
	case MBR_IOC_WRITE:
	case MBR_IOC_READ:
		return sizeof(MbrIo);
	case MBR_IOC_SEAL:
	case MBR_IOC_REJECT:
	case MBR_IOC_DISCARD:
		return sizeof(MbrRef);
	case MBR_IOC_BEGIN:
		return sizeof(MbrBegin);
	case MBR_IOC_DROP:
		return sizeof(MbrDrop);
	case MBR_IOC_ACCEPT:
		return sizeof(MbrAccept);
	case MBR_IOC_DONE:
		return sizeof(MbrDone);
	case MBR_IOC_WAIT:
		return sizeof(MbrWait);
	case MBR_IOC_NEXT_EVENT:
		return sizeof(MbrEvent);
	case MBR_IOC_SET_PEERS:
	case MBR_IOC_GET_PEERS:
		return sizeof(MbrPeerList);
	case MBR_IOC_STATS:
		return sizeof(MbrStats);
	case MBR_IOC_NOTE:
		return sizeof(MbrEvent);
	}
	return 0;
}

/* WAIT: sleep until an event is queued or the timeout passes. Interrupts stay
 * masked from the check to the sleep; the syscall resumes in user space. */
static void do_wait(MbrEndpoint* e, AuThread* thr, uint32_t ms) {
	if (ms < 1)
		ms = 1;
	if (ms > MBR_WAIT_MAX_MS)
		ms = MBR_WAIT_MAX_MS;
	if (e->qcount || !thr)
		return;
	/* expiries are found by the housekeeping of the next ioctl, so a source
	 * waiting for COMPLETE sees a timeout one WAIT period late at most */
	e->waiter_tid = thr->thread_id;
	AuSleepThread(thr, ms);
	AuScheduleThread(AA64GetCurrentRegCtx());
}

static int maibra_ioctl(AuVFSNode* file, int code, void* uarg) {
	(void)file;
	AuProcess* proc = AuHwdevCurrentProcess();
	AuThread* thr = AuGetCurrentThread();
	if (!proc)
		return MBR_E_PERM;

	uint32_t sz = arg_size(code);
	if (code != MBR_IOC_UNREGISTER && !sz)
		return MBR_E_INVAL;
	MbrArg a;
	memset(&a, 0, sizeof(a));
	if (sz && __bordoisila_copy_from_user(&a, uarg, sz) != 0)
		return MBR_E_FAULT;

	uint64_t daif = read_daif();
	mask_irqs();
	maibra_housekeeping();
	int rc;
	MbrEndpoint* e = ep_of(proc);
	if (code != MBR_IOC_REGISTER && code != MBR_IOC_STATS && code != MBR_IOC_GET_PEERS && !e) {
		restore_daif(daif);
		return MBR_E_NOREG;
	}
	switch (code) {
	case MBR_IOC_REGISTER:
		rc = do_register(proc, thr, &a.reg);
		break;
	case MBR_IOC_UNREGISTER:
		maibra_gone_locked(proc);
		rc = MBR_OK;
		break;
	case MBR_IOC_CREATE:
		rc = do_create(proc, &a.create);
		break;
	case MBR_IOC_WRITE:
		rc = do_write(proc, &a.io);
		break;
	case MBR_IOC_READ:
		rc = do_read(proc, &a.io);
		break;
	case MBR_IOC_SEAL:
		rc = do_seal(proc, &a.ref);
		break;
	case MBR_IOC_BEGIN:
		rc = do_begin(proc, &a.begin);
		break;
	case MBR_IOC_DROP:
		rc = do_drop(proc, &a.drop);
		break;
	case MBR_IOC_ACCEPT:
		rc = do_accept(proc, &a.accept);
		break;
	case MBR_IOC_REJECT:
		rc = do_reject(proc, &a.ref);
		break;
	case MBR_IOC_DONE:
		rc = do_done(proc, &a.done);
		break;
	case MBR_IOC_DISCARD:
		rc = do_discard(proc, &a.ref);
		break;
	case MBR_IOC_NEXT_EVENT:
		rc = do_next_event(e, &a.event);
		break;
	case MBR_IOC_SET_PEERS:
		rc = do_set_peers(proc, &a.peers);
		break;
	case MBR_IOC_GET_PEERS:
		a.peers = g_peers;
		rc = MBR_OK;
		break;
	case MBR_IOC_NOTE:
		/* the transport tells the compositor what it is doing (shown on
		 * screen: a board without a serial console has nothing else) */
		if (g_transport < 0 || g_ep[g_transport].owner != proc) {
			rc = MBR_E_PERM;
			break;
		}
		a.event.type = MBR_EVT_NOTE;
		push_to_slot(g_comp, &a.event);
		rc = MBR_OK;
		break;
	case MBR_IOC_STATS: {
		uint32_t n = 0;
		for (int i = 0; i < MBR_MAX_XFERS; i++)
			if (g_x[i].state != XS_FREE)
				n++;
		uint32_t eps = 0;
		for (int i = 0; i < MBR_MAX_ENDPOINTS; i++)
			if (g_ep[i].used)
				eps++;
		a.stats.live_xfers = n;
		a.stats.live_pages = g_live_pages;
		a.stats.endpoints = eps;
		a.stats.total_created = g_total_created;
		a.stats.total_completed = g_total_completed;
		rc = MBR_OK;
		break;
	}
	case MBR_IOC_WAIT:
		do_wait(e, thr, a.wait.timeout_ms);
		restore_daif(daif);
		return MBR_OK;
	default:
		rc = MBR_E_INVAL;
	}
	restore_daif(daif);

	/* results travel back in the argument struct (ids, sizes, events) */
	if (sz && rc == MBR_OK && code != MBR_IOC_REGISTER && code != MBR_IOC_SEAL &&
		code != MBR_IOC_REJECT && code != MBR_IOC_DISCARD && code != MBR_IOC_BEGIN &&
		code != MBR_IOC_DROP && code != MBR_IOC_DONE && code != MBR_IOC_SET_PEERS) {
		if (__bordoisila_copy_to_user(uarg, &a, sz) != 0)
			return MBR_E_FAULT;
	}
	/* WRITE/READ report how far they got even when they faulted */
	if ((code == MBR_IOC_WRITE || code == MBR_IOC_READ) && rc != MBR_OK)
		__bordoisila_copy_to_user(&((MbrIo*)uarg)->done, &a.io.done, sizeof(uint32_t));
	return rc;
}

/**
 * @brief AuMaibraInitialize -- initialize maibra protocol
 */
void AuMaibraInitialize(void) {
	AuVFSNode* fsys = AuVFSFind("/dev");
	if (!fsys)
		return;
	memset(g_ep, 0, sizeof(g_ep));
	memset(g_x, 0, sizeof(g_x));
	memset(&g_peers, 0, sizeof(g_peers));
	g_comp = g_transport = -1;
	AuVFSNode* node = (AuVFSNode*)kmalloc(sizeof(AuVFSNode));
	memset(node, 0, sizeof(AuVFSNode));
	strcpy(node->filename, "maibra");
	node->flags = FS_FLAG_DEVICE;
	node->uid = 0;
	node->gid = AuCredGetGroupID(AURORA_GID_MISC_WORLD); /* every application */
	node->device = fsys;
	node->iocontrol = maibra_ioctl;
	AuDevFSAddFile(fsys, "/", node);
	UARTDebugOut("[maibra]: /dev/maibra registered\r\n");
}
