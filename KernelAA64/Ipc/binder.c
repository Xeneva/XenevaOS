/**
* BSD 2-Clause License
*
* Copyright (c) 2022-2026, Manas Kamal Choudhury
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
 * Binder IPC for Linux guests.
 *
 * Objects:
 *  - BProc: one open of a binder device by a process: its threads, the
 *    nodes it owns, its references to other processes' nodes, the receive
 *    area it mapped (the driver writes incoming transactions there; user
 *    space only reads it) and the work queued for any of its threads.
 *  - BNode: an object a process offers (its user space pointer and cookie).
 *    The owner is told with BR_INCREFS / BR_ACQUIRE when others start to
 *    hold it and BR_RELEASE / BR_DECREFS when they stop.
 *  - BRef: a handle a process holds on a node; handle 0 is the context
 *    manager (servicemanager) of the device.
 *  - BTxn: a transaction or reply in flight. A synchronous call stacks on
 *    the caller's thread and on the thread serving it; a reply unwinds both.
 *  - BBuf: a block of a receiver's area holding one transaction's data,
 *    offsets and scatter-gather buffers, until BC_FREE_BUFFER.
 *
 * Objects inside the data are translated on the way: a BINDER the sender
 * owns becomes a HANDLE of the receiver's (or stays a BINDER when it goes
 * back to its owner), file descriptors are installed in the receiver, PTR
 * buffers are copied and their parents' pointers fixed up.
 *
 * Waiting: a thread with nothing to read sleeps with its ioctl re-armed
 * (Hal/linux_proc.c restart); queuing work for it makes it ready at once.
 * The write half of BINDER_WRITE_READ records its progress in the user's
 * binder_write_read before the thread sleeps, so the rerun only reads.
 *
 * All of it runs under the kernel lock (Linux syscalls hold it).
 */

#include <aurora.h>
#include <_null.h>
#include <string.h>
#include <process.h>
#include <Mm/kmalloc.h>
#include <Mm/pmmngr.h>
#include <Mm/vmmngr.h>
#include <Fs/vfs.h>
#include <Fs/pipe.h>
#include <Cap/capability.h>
#include <Drivers/uart.h>
#include <Hal/AA64/sched.h>
#include <Hal/sched_common.h>
#include <Hal/linux_mm.h>
#include <Hal/linux_proc.h>
#include <Hal/linux_shm.h>
#include <Ipc/binder.h>

#define B_EINVAL 22
#define B_EFAULT 14
#define B_ENOMEM 12
#define B_EBUSY	 16
#define B_EAGAIN 11
#define B_ENODEV 19
#define B_EBADF	 9

#define ALIGN8(x) (((x) + 7) & ~(uint64_t)7)
#define PHYS_MASK 0x0000FFFFFFFFF000ULL
#define BINDER_MAX_AREA (4ULL << 20)
#define BINDER_WAIT_SLICE_MS 250

/* looper states */
#define LOOPER_REGISTERED 0x01
#define LOOPER_ENTERED	  0x02
#define LOOPER_EXITED	  0x04

typedef struct _bproc_ BProc;
typedef struct _bthread_ BThread;
typedef struct _bnode_ BNode;
typedef struct _bref_ BRef;
typedef struct _btxn_ BTxn;
typedef struct _bbuf_ BBuf;
typedef struct _bwork_ BWork;

enum { W_TXN = 1, W_RETURN, W_COMPLETE, W_NODE, W_DEAD_BINDER, W_CLEAR_DONE };

struct _bwork_ {
	int type;
	BWork* next;
	BTxn* txn;
	uint32_t cmd;
	BNode* node;
	uint64_t cookie;
};

typedef struct {
	BWork* head;
	BWork* tail;
} BQueue;

struct _bnode_ {
	BProc* owner; /* NULL once its process is gone */
	int ctx;
	uint64_t ptr, cookie;
	uint32_t flags;
	int refs_strong, refs_weak;	  /* references holding it */
	int local_strong, local_weak; /* buffers in flight, the manager's pin */
	int tmp_refs;				  /* transactions aimed at it */
	bool has_strong, has_weak;	  /* what the owner has been told */
	bool work_queued;
	bool async_busy;
	BQueue async_todo;
	BRef* refs;
	BNode* next;
};

struct _bref_ {
	BProc* proc;
	BNode* node;
	uint32_t desc;
	int strong, weak;
	bool death_req, death_sent;
	uint64_t death_cookie;
	BRef* next;
	BRef* node_next;
};

struct _bbuf_ {
	uint64_t off, size;
	bool free;
	bool user_owned; /* delivered: BC_FREE_BUFFER may free it */
	bool async;
	BNode* target_node; /* async: its next one waits for this */
	BTxn* txn;
	uint64_t data_size, offsets_size;
	BBuf* next;
};

struct _btxn_ {
	BProc* from_proc;
	BThread* from_thread; /* NULL: one way, or the caller is gone */
	BProc* to_proc;
	BThread* to_thread;
	BNode* to_node;
	uint32_t code, flags;
	int32_t sender_pid;
	uint32_t sender_euid;
	BBuf* buffer;
	bool is_reply;
	uint64_t secctx;
	BTxn* from_parent; /* the caller's stack */
	BTxn* to_parent;   /* the server's stack */
	BTxn* all_next;
};

struct _bthread_ {
	BProc* proc;
	uint64_t ktid;
	AA64Thread* kthread;
	uint32_t looper;
	BQueue todo;
	BTxn* stack;
	bool waiting, waiting_proc;
	BThread* next;
};

struct _bproc_ {
	AuProcess* aproc;
	int pid;
	int ctx;
	uint32_t euid;
	bool nonblock;
	bool dead;
	uint64_t ubase, usize;
	LnxShm* area; /* the receive area's pages (shared with the mapping) */
	BBuf* bufs;
	BNode* nodes;
	BRef* refs;
	BThread* threads;
	BQueue todo;
	int max_threads, requested, started, waiting_proc;
	BProc* next;
};

static BNode* ctx_mgr[BINDER_CTX_COUNT];
static BProc* all_procs;
static BTxn* all_txns;

/* ---- queues and waking ---- */

static void q_push(BQueue* q, BWork* w) {
	w->next = NULL;
	if (q->tail)
		q->tail->next = w;
	else
		q->head = w;
	q->tail = w;
}

static BWork* q_pop(BQueue* q) {
	BWork* w = q->head;
	if (w) {
		q->head = w->next;
		if (!q->head)
			q->tail = NULL;
		w->next = NULL;
	}
	return w;
}

static BWork* work_new(int type) {
	BWork* w = (BWork*)kmalloc(sizeof(BWork));
	if (w)
		memset(w, 0, sizeof(BWork));
	if (w)
		w->type = type;
	return w;
}

static void wake(BThread* t) {
	if (t && t->waiting && t->kthread)
		AuThreadMakeReady(t->kthread);
}

static void queue_thread(BThread* t, BWork* w) {
	if (!t || !w)
		return;
	q_push(&t->todo, w);
	wake(t);
}

static void queue_proc(BProc* p, BWork* w) {
	if (!p || !w)
		return;
	q_push(&p->todo, w);
	/* one thread waiting for the process's work takes it */
	for (BThread* t = p->threads; t; t = t->next)
		if (t->waiting && t->waiting_proc) {
			wake(t);
			return;
		}
}

static void queue_return(BThread* t, uint32_t cmd) {
	BWork* w = work_new(W_RETURN);
	if (w) {
		w->cmd = cmd;
		queue_thread(t, w);
	}
}

/* ---- the receive area ---- */

static void area_io(BProc* p, uint64_t off, void* buf, size_t len, bool write) {
	if (p->area)
		AuLinuxShmIO(p->area, off, buf, len, write);
}

static BBuf* buf_alloc(BProc* p, uint64_t size) {
	if (!p->ubase || !size)
		return NULL;
	size = ALIGN8(size);
	for (BBuf* b = p->bufs; b; b = b->next) {
		if (!b->free || b->size < size)
			continue;
		if (b->size > size + 64) {
			BBuf* rest = (BBuf*)kmalloc(sizeof(BBuf));
			if (rest) {
				memset(rest, 0, sizeof(BBuf));
				rest->off = b->off + size;
				rest->size = b->size - size;
				rest->free = true;
				rest->next = b->next;
				b->next = rest;
				b->size = size;
			}
		}
		b->free = false;
		b->user_owned = false;
		b->async = false;
		b->target_node = NULL;
		b->txn = NULL;
		return b;
	}
	return NULL;
}

static void buf_free(BProc* p, BBuf* b) {
	b->free = true;
	b->user_owned = false;
	b->txn = NULL;
	b->target_node = NULL;
	/* merge with free neighbours */
	for (BBuf* x = p->bufs; x && x->next;) {
		if (x->free && x->next->free) {
			BBuf* n = x->next;
			x->size += n->size;
			x->next = n->next;
			kfree(n);
		} else {
			x = x->next;
		}
	}
}

static BBuf* buf_find(BProc* p, uint64_t uaddr) {
	if (uaddr < p->ubase)
		return NULL;
	uint64_t off = uaddr - p->ubase;
	for (BBuf* b = p->bufs; b; b = b->next)
		if (b->off == off && !b->free)
			return b;
	return NULL;
}

/* ---- threads ---- */

static BThread* thread_get(BProc* p, bool create) {
	AA64Thread* k = AuGetCurrentThread();
	if (!k)
		return NULL;
	for (BThread* t = p->threads; t; t = t->next)
		if (t->ktid == k->thread_id)
			return t;
	if (!create)
		return NULL;
	BThread* t = (BThread*)kmalloc(sizeof(BThread));
	if (!t)
		return NULL;
	memset(t, 0, sizeof(BThread));
	t->proc = p;
	t->ktid = k->thread_id;
	t->kthread = k;
	t->next = p->threads;
	p->threads = t;
	return t;
}

/* ---- nodes and references ---- */

static void node_maybe_free(BNode* n);

/* tell the owner what changed (or free a node nobody holds any more) */
static void node_update(BNode* n, BThread* hint) {
	bool want_strong = n->refs_strong + n->local_strong > 0;
	bool want_weak = want_strong || n->refs_weak + n->local_weak > 0;
	bool changes = want_strong != n->has_strong || want_weak != n->has_weak;
	if (!n->owner || n->owner->dead) {
		node_maybe_free(n);
		return;
	}
	if (!changes || n->work_queued)
		return;
	BWork* w = work_new(W_NODE);
	if (!w)
		return;
	w->node = n;
	n->work_queued = true;
	/* an owner sending its own node hears of the reference at once, on
	 * the sending thread, while it waits for the reply */
	if (hint && hint->proc == n->owner)
		queue_thread(hint, w);
	else
		queue_proc(n->owner, w);
}

static void node_maybe_free(BNode* n) {
	if (n->refs || n->refs_strong || n->refs_weak || n->local_strong || n->local_weak ||
		n->tmp_refs || n->work_queued || n->async_todo.head)
		return;
	if (n->owner && !n->owner->dead) {
		if (n->has_strong || n->has_weak)
			return;
		/* unlink from the owner */
		BNode** pp = &n->owner->nodes;
		while (*pp && *pp != n)
			pp = &(*pp)->next;
		if (*pp)
			*pp = n->next;
	}
	for (int c = 0; c < BINDER_CTX_COUNT; c++)
		if (ctx_mgr[c] == n)
			return;
	kfree(n);
}

static BNode* node_find(BProc* p, uint64_t ptr) {
	for (BNode* n = p->nodes; n; n = n->next)
		if (n->ptr == ptr)
			return n;
	return NULL;
}

static BNode* node_get(BProc* p, uint64_t ptr, uint64_t cookie, uint32_t flags) {
	BNode* n = node_find(p, ptr);
	if (n)
		return n;
	n = (BNode*)kmalloc(sizeof(BNode));
	if (!n)
		return NULL;
	memset(n, 0, sizeof(BNode));
	n->owner = p;
	n->ctx = p->ctx;
	n->ptr = ptr;
	n->cookie = cookie;
	n->flags = flags;
	n->next = p->nodes;
	p->nodes = n;
	return n;
}

static BRef* ref_by_desc(BProc* p, uint32_t desc) {
	for (BRef* r = p->refs; r; r = r->next)
		if (r->desc == desc)
			return r;
	return NULL;
}

static BRef* ref_for_node(BProc* p, BNode* n, bool create) {
	for (BRef* r = p->refs; r; r = r->next)
		if (r->node == n)
			return r;
	if (!create)
		return NULL;
	BRef* r = (BRef*)kmalloc(sizeof(BRef));
	if (!r)
		return NULL;
	memset(r, 0, sizeof(BRef));
	r->proc = p;
	r->node = n;
	/* handle 0 is the context manager; others the lowest free from 1 */
	if (n == ctx_mgr[p->ctx]) {
		r->desc = 0;
	} else {
		uint32_t d = 1;
		while (ref_by_desc(p, d))
			d++;
		r->desc = d;
	}
	r->next = p->refs;
	p->refs = r;
	r->node_next = n->refs;
	n->refs = r;
	return r;
}

static void ref_unlink(BRef* r) {
	BRef** pp = &r->proc->refs;
	while (*pp && *pp != r)
		pp = &(*pp)->next;
	if (*pp)
		*pp = r->next;
	pp = &r->node->refs;
	while (*pp && *pp != r)
		pp = &(*pp)->node_next;
	if (*pp)
		*pp = r->node_next;
}

/* a reference's counts change; it goes when both reach zero */
static void ref_change(BRef* r, bool strong, int delta, BThread* hint) {
	BNode* n = r->node;
	int* c = strong ? &r->strong : &r->weak;
	int before = *c;
	*c += delta;
	if (*c < 0)
		*c = 0;
	if (before == 0 && *c > 0) {
		if (strong)
			n->refs_strong++;
		else
			n->refs_weak++;
	} else if (before > 0 && *c == 0) {
		if (strong)
			n->refs_strong--;
		else
			n->refs_weak--;
	}
	if (!r->strong && !r->weak) {
		ref_unlink(r);
		kfree(r);
	}
	node_update(n, hint);
}

/* ---- transactions ---- */

static BTxn* txn_new(void) {
	BTxn* t = (BTxn*)kmalloc(sizeof(BTxn));
	if (!t)
		return NULL;
	memset(t, 0, sizeof(BTxn));
	t->all_next = all_txns;
	all_txns = t;
	return t;
}

static void txn_free(BTxn* t) {
	BTxn** pp = &all_txns;
	while (*pp && *pp != t)
		pp = &(*pp)->all_next;
	if (*pp)
		*pp = t->all_next;
	if (t->to_node) {
		t->to_node->tmp_refs--;
		node_update(t->to_node, NULL);
	}
	if (t->buffer)
		t->buffer->txn = NULL;
	kfree(t);
}

/* objects of a buffer give back what their delivery took */
static void buffer_release_objects(BProc* p, BBuf* b) {
	uint64_t offs = b->off + ALIGN8(b->data_size);
	for (uint64_t i = 0; i + 8 <= b->offsets_size; i += 8) {
		uint64_t o;
		area_io(p, offs + i, &o, 8, false);
		if (o + 8 > b->data_size)
			continue;
		binder_flat_object_t f;
		memset(&f, 0, sizeof(f));
		area_io(p, b->off + o, &f, o + sizeof(f) <= b->data_size ? sizeof(f) : 8, false);
		bool strong = f.type == BINDER_TYPE_BINDER || f.type == BINDER_TYPE_HANDLE;
		if (f.type == BINDER_TYPE_BINDER || f.type == BINDER_TYPE_WEAK_BINDER) {
			BNode* n = node_find(p, f.binder);
			if (n) {
				if (strong)
					n->local_strong--;
				else
					n->local_weak--;
				node_update(n, NULL);
			}
		} else if (f.type == BINDER_TYPE_HANDLE || f.type == BINDER_TYPE_WEAK_HANDLE) {
			BRef* r = ref_by_desc(p, (uint32_t)f.binder);
			if (r)
				ref_change(r, strong, -1, NULL);
		}
	}
}

/* install a descriptor of the sender in the receiver: the next free slot */
static int fd_install(AuProcess* from, int fd, AuProcess* to) {
	if (!from || !to || fd < 0 || fd >= FILE_DESC_PER_PROCESS || !from->fds[fd])
		return -1;
	int nfd = AuProcessGetFileDesc(to);
	if (nfd < 0)
		return -1;
	AuVFSNode* f = from->fds[fd];
	to->fds[nfd] = f;
	f->fileCopyCount++;
	if ((f->flags & FS_FLAG_PIPE) && f->device)
		((AuPipe*)f->device)->refcount++;
	if (from->caps[fd].valid) {
		to->caps[nfd] = from->caps[fd];
		to->caps[nfd].owner = to->creds.uid;
	}
	AuLinuxFdPathSet(to, nfd, AuLinuxFdPath(from, fd));
	return nfd;
}

static const char secctx_str[] = "u:r:kernel:s0";

/*
 * BC_TRANSACTION / BC_REPLY (and their _SG forms): the data into the
 * receiver's area, objects translated, the work queued
 */
static void transaction(BProc* p, BThread* thr, binder_transaction_data_t* tr, bool reply,
						uint64_t sg_size) {
	BProc* to_proc = NULL;
	BThread* to_thread = NULL;
	BNode* to_node = NULL;
	BTxn* in_reply_to = NULL;
	uint32_t err = BR_FAILED_REPLY;

	if (reply) {
		in_reply_to = thr->stack;
		if (!in_reply_to || in_reply_to->to_thread != thr) {
			UARTDebugOut("[binder]: %d: reply with nothing to answer \r\n", p->pid);
			goto fail;
		}
		/* unwind: off this thread's stack, and the caller's */
		thr->stack = in_reply_to->to_parent;
		to_thread = in_reply_to->from_thread;
		if (to_thread && to_thread->stack == in_reply_to)
			to_thread->stack = in_reply_to->from_parent;
		to_proc = in_reply_to->from_proc;
		if (!to_thread || !to_proc || to_proc->dead) {
			txn_free(in_reply_to);
			return; /* the caller is gone: nothing to answer */
		}
	} else {
		if ((uint32_t)tr->target == 0) {
			to_node = ctx_mgr[p->ctx];
		} else {
			BRef* r = ref_by_desc(p, (uint32_t)tr->target);
			to_node = r ? r->node : NULL;
		}
		if (!to_node) {
			UARTDebugOut("[binder]: %d: transaction to handle %d: no such node \r\n", p->pid,
						 (int)(uint32_t)tr->target);
			goto fail;
		}
		to_proc = to_node->owner;
		if (!to_proc || to_proc->dead) {
			err = BR_DEAD_REPLY;
			goto fail;
		}
		/* a call back into a process already waiting on this thread's
		 * chain goes to the thread that waits there */
		if (!(tr->flags & TF_ONE_WAY)) {
			for (BTxn* s = thr->stack; s;) {
				if (s->from_thread && s->from_thread->proc == to_proc) {
					to_thread = s->from_thread;
					break;
				}
				s = s->to_thread == thr ? s->to_parent : s->from_parent;
			}
		}
	}

	{
		bool sec = !reply && (to_node->flags & FLAT_BINDER_FLAG_TXN_SECURITY_CTX);
		uint64_t data_size = tr->data_size, offs_size = tr->offsets_size;
		if (offs_size & 7)
			goto fail;
		uint64_t total = ALIGN8(data_size) + ALIGN8(offs_size) + ALIGN8(sg_size) +
						 (sec ? ALIGN8(sizeof(secctx_str)) : 0);
		BBuf* b = buf_alloc(to_proc, total ? total : 8);
		if (!b) {
			UARTDebugOut("[binder]: %d -> %d: no room for %d bytes \r\n", p->pid, to_proc->pid,
						 (int)total);
			goto fail;
		}
		b->data_size = data_size;
		b->offsets_size = offs_size;
		uint64_t off_area = b->off + ALIGN8(data_size);
		uint64_t sg_area = off_area + ALIGN8(offs_size);
		uint64_t sg_end = sg_area + ALIGN8(sg_size);
		if (data_size)
			area_io(to_proc, b->off, (void*)tr->buffer, data_size, true);
		if (offs_size)
			area_io(to_proc, off_area, (void*)tr->offsets, offs_size, true);

		BTxn* t = txn_new();
		if (!t) {
			buf_free(to_proc, b);
			goto fail;
		}
		t->from_proc = p;
		t->from_thread = (reply || (tr->flags & TF_ONE_WAY)) ? NULL : thr;
		t->to_proc = to_proc;
		t->to_thread = to_thread;
		t->to_node = reply ? NULL : to_node;
		if (t->to_node)
			t->to_node->tmp_refs++;
		t->code = tr->code;
		t->flags = tr->flags;
		t->sender_pid = (tr->flags & TF_ONE_WAY) ? 0 : p->pid;
		t->sender_euid = p->euid;
		t->buffer = b;
		t->is_reply = reply;
		b->txn = t;
		if (sec) {
			uint64_t so = sg_end;
			area_io(to_proc, so, (void*)secctx_str, sizeof(secctx_str), true);
			t->secctx = to_proc->ubase + so;
		}

		/* the objects */
		uint64_t sg_next = sg_area;
		for (uint64_t i = 0; i + 8 <= offs_size; i += 8) {
			uint64_t o;
			area_io(to_proc, off_area + i, &o, 8, false);
			if ((o & 3) || o + 8 > data_size)
				continue;
			uint32_t type;
			area_io(to_proc, b->off + o, &type, 4, false);
			if (type == BINDER_TYPE_BINDER || type == BINDER_TYPE_WEAK_BINDER) {
				if (o + sizeof(binder_flat_object_t) > data_size)
					continue;
				binder_flat_object_t f;
				area_io(to_proc, b->off + o, &f, sizeof(f), false);
				bool strong = type == BINDER_TYPE_BINDER;
				BNode* n = node_get(p, f.binder, f.cookie, f.flags);
				if (!n)
					continue;
				if (n->owner == to_proc) {
					if (strong)
						n->local_strong++;
					else
						n->local_weak++;
				} else {
					BRef* r = ref_for_node(to_proc, n, true);
					if (!r)
						continue;
					ref_change(r, strong, 1, thr);
					f.type = strong ? BINDER_TYPE_HANDLE : BINDER_TYPE_WEAK_HANDLE;
					f.binder = r->desc;
					f.cookie = 0;
				}
				node_update(n, thr);
				area_io(to_proc, b->off + o, &f, sizeof(f), true);
			} else if (type == BINDER_TYPE_HANDLE || type == BINDER_TYPE_WEAK_HANDLE) {
				if (o + sizeof(binder_flat_object_t) > data_size)
					continue;
				binder_flat_object_t f;
				area_io(to_proc, b->off + o, &f, sizeof(f), false);
				bool strong = type == BINDER_TYPE_HANDLE;
				BRef* sr = (uint32_t)f.binder == 0 && ctx_mgr[p->ctx]
							   ? ref_for_node(p, ctx_mgr[p->ctx], true)
							   : ref_by_desc(p, (uint32_t)f.binder);
				if (!sr)
					continue;
				BNode* n = sr->node;
				if (n->owner == to_proc) {
					/* home again: the owner sees its own object */
					f.type = strong ? BINDER_TYPE_BINDER : BINDER_TYPE_WEAK_BINDER;
					f.binder = n->ptr;
					f.cookie = n->cookie;
					if (strong)
						n->local_strong++;
					else
						n->local_weak++;
					node_update(n, thr);
				} else {
					BRef* r = ref_for_node(to_proc, n, true);
					if (!r)
						continue;
					ref_change(r, strong, 1, thr);
					f.binder = r->desc;
					f.cookie = 0;
				}
				area_io(to_proc, b->off + o, &f, sizeof(f), true);
			} else if (type == BINDER_TYPE_FD) {
				if (o + sizeof(binder_fd_object_t) > data_size)
					continue;
				binder_fd_object_t f;
				area_io(to_proc, b->off + o, &f, sizeof(f), false);
				int nfd = fd_install(p->aproc, (int)(uint32_t)f.fd, to_proc->aproc);
				f.fd = (uint32_t)nfd;
				area_io(to_proc, b->off + o, &f, sizeof(f), true);
			} else if (type == BINDER_TYPE_PTR) {
				if (o + sizeof(binder_buffer_object_t) > data_size)
					continue;
				binder_buffer_object_t f;
				area_io(to_proc, b->off + o, &f, sizeof(f), false);
				uint64_t len = ALIGN8(f.length);
				if (sg_next + len > sg_end)
					continue;
				if (f.length)
					area_io(to_proc, sg_next, (void*)f.buffer, f.length, true);
				f.buffer = to_proc->ubase + sg_next;
				sg_next += len;
				area_io(to_proc, b->off + o, &f, sizeof(f), true);
				if (f.flags & BINDER_BUFFER_FLAG_HAS_PARENT) {
					/* the parent buffer's pointer to this one */
					uint64_t po;
					area_io(to_proc, off_area + f.parent * 8, &po, 8, false);
					binder_buffer_object_t par;
					area_io(to_proc, b->off + po, &par, sizeof(par), false);
					if (par.type == BINDER_TYPE_PTR && f.parent_offset + 8 <= par.length) {
						uint64_t at = par.buffer - to_proc->ubase + f.parent_offset;
						area_io(to_proc, at, &f.buffer, 8, true);
					}
				}
			} else if (type == BINDER_TYPE_FDA) {
				if (o + sizeof(binder_fda_object_t) > data_size)
					continue;
				binder_fda_object_t f;
				area_io(to_proc, b->off + o, &f, sizeof(f), false);
				uint64_t po;
				area_io(to_proc, off_area + f.parent * 8, &po, 8, false);
				binder_buffer_object_t par;
				area_io(to_proc, b->off + po, &par, sizeof(par), false);
				if (par.type != BINDER_TYPE_PTR || f.parent_offset + f.num_fds * 4 > par.length)
					continue;
				uint64_t at = par.buffer - to_proc->ubase + f.parent_offset;
				for (uint64_t k = 0; k < f.num_fds; k++) {
					uint32_t fd;
					area_io(to_proc, at + k * 4, &fd, 4, false);
					int nfd = fd_install(p->aproc, (int)fd, to_proc->aproc);
					fd = (uint32_t)nfd;
					area_io(to_proc, at + k * 4, &fd, 4, true);
				}
			}
		}

		/* where it goes */
		BWork* w = work_new(W_TXN);
		BWork* done = work_new(W_COMPLETE);
		if (!w || !done) {
			if (w)
				kfree(w);
			if (done)
				kfree(done);
			buffer_release_objects(to_proc, b);
			buf_free(to_proc, b);
			txn_free(t);
			goto fail;
		}
		w->txn = t;
		queue_thread(thr, done);
		if (reply) {
			txn_free(in_reply_to);
			queue_thread(to_thread, w);
		} else if (tr->flags & TF_ONE_WAY) {
			b->async = true;
			b->target_node = to_node;
			/* one at a time per node, in order */
			if (to_node->async_busy) {
				q_push(&to_node->async_todo, w);
			} else {
				to_node->async_busy = true;
				queue_proc(to_proc, w);
			}
		} else {
			t->from_parent = thr->stack;
			thr->stack = t;
			if (to_thread)
				queue_thread(to_thread, w);
			else
				queue_proc(to_proc, w);
		}
		return;
	}

fail:
	if (reply && in_reply_to) {
		/* the caller still gets an answer */
		BThread* caller = in_reply_to->from_thread;
		if (caller && in_reply_to->from_proc && !in_reply_to->from_proc->dead)
			queue_return(caller, BR_FAILED_REPLY);
		txn_free(in_reply_to);
	}
	queue_return(thr, err);
}

/* ---- the write half ---- */

static int do_write(BProc* p, BThread* thr, uint64_t ubuf, uint64_t size, uint64_t* consumed) {
	while (*consumed + 4 <= size) {
		uint8_t* at = (uint8_t*)(ubuf + *consumed);
		uint32_t cmd;
		memcpy(&cmd, at, 4);
		uint64_t need = (cmd >> 16) & 0x3FFF; /* the argument's size */
		if (*consumed + 4 + need > size)
			return -B_EINVAL;
		uint8_t* arg = at + 4;
		*consumed += 4 + need;
		switch (cmd) {
		case BC_INCREFS:
		case BC_ACQUIRE:
		case BC_RELEASE:
		case BC_DECREFS: {
			uint32_t desc;
			memcpy(&desc, arg, 4);
			bool strong = cmd == BC_ACQUIRE || cmd == BC_RELEASE;
			int delta = (cmd == BC_INCREFS || cmd == BC_ACQUIRE) ? 1 : -1;
			BRef* r = ref_by_desc(p, desc);
			if (!r && desc == 0 && ctx_mgr[p->ctx] && delta > 0)
				r = ref_for_node(p, ctx_mgr[p->ctx], true);
			if (r)
				ref_change(r, strong, delta, thr);
			break;
		}
		case BC_INCREFS_DONE:
		case BC_ACQUIRE_DONE:
			break;
		case BC_FREE_BUFFER: {
			uint64_t ptr;
			memcpy(&ptr, arg, 8);
			BBuf* b = buf_find(p, ptr);
			if (!b || !b->user_owned) {
				UARTDebugOut("[binder]: %d: free of unknown buffer %x \r\n", p->pid, ptr);
				break;
			}
			if (b->txn)
				b->txn->buffer = NULL;
			BNode* next_of = b->async ? b->target_node : NULL;
			buffer_release_objects(p, b);
			buf_free(p, b);
			if (next_of) {
				BWork* w = q_pop(&next_of->async_todo);
				if (w)
					queue_proc(p, w);
				else
					next_of->async_busy = false;
				next_of->tmp_refs--;
				node_update(next_of, NULL);
			}
			break;
		}
		case BC_TRANSACTION:
		case BC_REPLY:
		case BC_TRANSACTION_SG:
		case BC_REPLY_SG: {
			binder_transaction_data_t tr;
			memcpy(&tr, arg, sizeof(tr));
			uint64_t sg = 0;
			if (cmd == BC_TRANSACTION_SG || cmd == BC_REPLY_SG)
				memcpy(&sg, arg + sizeof(tr), 8);
			transaction(p, thr, &tr, cmd == BC_REPLY || cmd == BC_REPLY_SG, ALIGN8(sg));
			break;
		}
		case BC_REGISTER_LOOPER:
			thr->looper |= LOOPER_REGISTERED;
			if (p->requested > 0) {
				p->requested--;
				p->started++;
			}
			break;
		case BC_ENTER_LOOPER:
			thr->looper |= LOOPER_ENTERED;
			break;
		case BC_EXIT_LOOPER:
			thr->looper |= LOOPER_EXITED;
			break;
		case BC_REQUEST_DEATH_NOTIFICATION:
		case BC_CLEAR_DEATH_NOTIFICATION: {
			uint32_t desc;
			uint64_t cookie;
			memcpy(&desc, arg, 4);
			memcpy(&cookie, arg + 4, 8);
			BRef* r = ref_by_desc(p, desc);
			if (!r)
				break;
			if (cmd == BC_REQUEST_DEATH_NOTIFICATION) {
				r->death_req = true;
				r->death_sent = false;
				r->death_cookie = cookie;
				if (!r->node->owner || r->node->owner->dead) {
					BWork* w = work_new(W_DEAD_BINDER);
					if (w) {
						w->cookie = cookie;
						r->death_sent = true;
						queue_proc(p, w);
					}
				}
			} else if (r->death_req && r->death_cookie == cookie) {
				r->death_req = false;
				BWork* w = work_new(W_CLEAR_DONE);
				if (w) {
					w->cookie = cookie;
					if (thr->looper & (LOOPER_REGISTERED | LOOPER_ENTERED))
						queue_thread(thr, w);
					else
						queue_proc(p, w);
				}
			}
			break;
		}
		case BC_DEAD_BINDER_DONE:
			break;
		default:
			UARTDebugOut("[binder]: %d: unknown command %x \r\n", p->pid, cmd);
			return -B_EINVAL;
		}
	}
	return 0;
}

/* ---- the read half ---- */

typedef struct {
	uint8_t* base;
	uint64_t size, pos;
} Out;

static bool out_has(Out* o, uint64_t n) {
	return o->pos + n <= o->size;
}

static void out_put(Out* o, const void* v, uint64_t n) {
	memcpy(o->base + o->pos, v, n);
	o->pos += n;
}

static void out_u32(Out* o, uint32_t v) {
	out_put(o, &v, 4);
}

static bool thread_takes_proc_work(BThread* t) {
	return !t->stack && !t->todo.head && (t->looper & (LOOPER_REGISTERED | LOOPER_ENTERED));
}

static bool has_work(BProc* p, BThread* t) {
	return t->todo.head || (thread_takes_proc_work(t) && p->todo.head);
}

/* one work item out; false: no room for it (it stays queued) */
static bool emit(BProc* p, BThread* thr, BQueue* q, Out* o) {
	BWork* w = q->head;
	switch (w->type) {
	case W_RETURN:
	case W_COMPLETE:
		if (!out_has(o, 4))
			return false;
		q_pop(q);
		out_u32(o, w->type == W_COMPLETE ? BR_TRANSACTION_COMPLETE : w->cmd);
		break;
	case W_NODE: {
		BNode* n = w->node;
		if (!out_has(o, 4 * 20))
			return false;
		q_pop(q);
		n->work_queued = false;
		bool want_strong = n->refs_strong + n->local_strong > 0;
		bool want_weak = want_strong || n->refs_weak + n->local_weak > 0;
		uint64_t pc[2] = {n->ptr, n->cookie};
		if (want_weak && !n->has_weak) {
			out_u32(o, BR_INCREFS);
			out_put(o, pc, 16);
			n->has_weak = true;
		}
		if (want_strong && !n->has_strong) {
			out_u32(o, BR_ACQUIRE);
			out_put(o, pc, 16);
			n->has_strong = true;
		}
		if (!want_strong && n->has_strong) {
			out_u32(o, BR_RELEASE);
			out_put(o, pc, 16);
			n->has_strong = false;
		}
		if (!want_weak && n->has_weak) {
			out_u32(o, BR_DECREFS);
			out_put(o, pc, 16);
			n->has_weak = false;
		}
		node_maybe_free(n);
		break;
	}
	case W_DEAD_BINDER:
	case W_CLEAR_DONE:
		if (!out_has(o, 12))
			return false;
		q_pop(q);
		out_u32(o, w->type == W_DEAD_BINDER ? BR_DEAD_BINDER : BR_CLEAR_DEATH_NOTIFICATION_DONE);
		out_put(o, &w->cookie, 8);
		break;
	case W_TXN: {
		BTxn* t = w->txn;
		bool sec = t->secctx != 0;
		if (!out_has(o, 4 + sizeof(binder_transaction_data_t) + (sec ? 8 : 0)))
			return false;
		q_pop(q);
		binder_transaction_data_t tr;
		memset(&tr, 0, sizeof(tr));
		if (!t->is_reply && t->to_node) {
			tr.target = t->to_node->ptr;
			tr.cookie = t->to_node->cookie;
		}
		tr.code = t->code;
		tr.flags = t->flags;
		tr.sender_pid = t->sender_pid;
		tr.sender_euid = t->sender_euid;
		BBuf* b = t->buffer;
		if (b) {
			tr.data_size = b->data_size;
			tr.offsets_size = b->offsets_size;
			tr.buffer = p->ubase + b->off;
			tr.offsets = p->ubase + b->off + ALIGN8(b->data_size);
			b->user_owned = true;
		}
		out_u32(o, t->is_reply ? BR_REPLY : (sec ? BR_TRANSACTION_SEC_CTX : BR_TRANSACTION));
		out_put(o, &tr, sizeof(tr));
		if (sec)
			out_put(o, &t->secctx, 8);
		if (t->is_reply || (t->flags & TF_ONE_WAY)) {
			/* nothing more to answer: the buffer is the receiver's */
			if (b && (t->flags & TF_ONE_WAY) && !t->is_reply && b->target_node)
				b->target_node->tmp_refs++; /* held until BC_FREE_BUFFER */
			txn_free(t);
		} else {
			/* this thread serves it now */
			t->to_thread = thr;
			t->to_parent = thr->stack;
			thr->stack = t;
		}
		break;
	}
	default:
		q_pop(q);
		break;
	}
	kfree(w);
	return true;
}

/* 1: nothing to read, the thread is to wait (marked waiting) */
static int do_read(BProc* p, BThread* thr, uint64_t ubuf, uint64_t size, uint64_t* consumed) {
	if (!has_work(p, thr)) {
		if (p->nonblock)
			return *consumed ? 0 : -B_EAGAIN;
		thr->waiting = true;
		thr->waiting_proc = thread_takes_proc_work(thr);
		if (thr->waiting_proc)
			p->waiting_proc++;
		return 1;
	}
	Out o = {(uint8_t*)ubuf, size, *consumed};
	if (o.pos == 0 && out_has(&o, 4))
		out_u32(&o, BR_NOOP);
	while (1) {
		BQueue* q = NULL;
		if (thr->todo.head)
			q = &thr->todo;
		else if (thread_takes_proc_work(thr) && p->todo.head)
			q = &p->todo;
		if (!q || !emit(p, thr, q, &o))
			break;
	}
	/* more threads wanted: ask user space for one */
	if (p->requested == 0 && p->waiting_proc == 0 && p->started < p->max_threads &&
		(thr->looper & (LOOPER_REGISTERED | LOOPER_ENTERED)) && *consumed == 0 && o.pos >= 4) {
		uint32_t spawn = BR_SPAWN_LOOPER;
		memcpy(o.base, &spawn, 4);
		p->requested++;
	}
	*consumed = o.pos;
	return 0;
}

/* ---- the device ---- */

void* AuBinderOpen(AuProcess* proc, int ctx, bool nonblock) {
	if (!proc || ctx < 0 || ctx >= BINDER_CTX_COUNT)
		return NULL;
	BProc* p = (BProc*)kmalloc(sizeof(BProc));
	if (!p)
		return NULL;
	memset(p, 0, sizeof(BProc));
	p->aproc = proc;
	p->pid = proc->proc_id;
	p->ctx = ctx;
	p->euid = proc->creds.uid;
	p->nonblock = nonblock;
	p->next = all_procs;
	all_procs = p;
	return p;
}

int64_t AuBinderMmap(void* bpv, AuProcess* proc, uint64_t len, int prot) {
	BProc* p = (BProc*)bpv;
	if (!p || p->dead || !proc || proc->proc_id != p->pid)
		return -B_EINVAL;
	if (p->ubase)
		return -B_EBUSY;
	if (prot & 2) /* PROT_WRITE: the area is the driver's to write */
		return -B_EINVAL;
	len = (len + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
	if (len > BINDER_MAX_AREA)
		len = BINDER_MAX_AREA;
	if (!len)
		return -B_EINVAL;
	BBuf* first = (BBuf*)kmalloc(sizeof(BBuf));
	LnxShm* area = first ? AuLinuxShmCreate("binder", len) : NULL;
	if (!area) {
		if (first)
			kfree(first);
		return -B_ENOMEM;
	}
	/* read only for the process, never executable; the pages stay with
	 * the object while any mapping shows them */
	int64_t va = AuLinuxShmMap(area, proc, 0, len, 1 /* PROT_READ */, 0x01 /* MAP_SHARED */, 0);
	if (va < 0) {
		AuLinuxShmPut(area);
		kfree(first);
		return va;
	}
	memset(first, 0, sizeof(BBuf));
	first->off = 0;
	first->size = len;
	first->free = true;
	p->bufs = first;
	p->area = area;
	p->ubase = (uint64_t)va;
	p->usize = len;
	return va;
}

bool AuBinderPollReady(void* bpv) {
	BProc* p = (BProc*)bpv;
	if (!p || p->dead)
		return false;
	BThread* t = thread_get(p, false);
	if (!t)
		return p->todo.head != NULL;
	/* a poller is a looper of its process: it takes process work */
	return t->todo.head || (!t->stack && p->todo.head);
}

/* a thread leaves: what it serves fails, what it waits for is dropped */
static void thread_gone(BProc* p, BThread* t) {
	for (BTxn* s = t->stack; s;) {
		BTxn* nx = s->to_thread == t ? s->to_parent : s->from_parent;
		if (s->to_thread == t) {
			BThread* caller = s->from_thread;
			if (caller) {
				if (caller->stack == s)
					caller->stack = s->from_parent;
				queue_return(caller, BR_DEAD_REPLY);
			}
			txn_free(s);
		} else {
			s->from_thread = NULL;
		}
		s = nx;
	}
	t->stack = NULL;
	for (BTxn* x = all_txns; x; x = x->all_next) {
		if (x->from_thread == t)
			x->from_thread = NULL;
		if (x->to_thread == t)
			x->to_thread = NULL;
	}
	BWork* w;
	while ((w = q_pop(&t->todo)) != NULL) {
		if (w->type == W_TXN)
			txn_free(w->txn);
		if (w->type == W_NODE)
			w->node->work_queued = false;
		kfree(w);
	}
	if (t->waiting_proc && p->waiting_proc > 0)
		p->waiting_proc--;
	BThread** pp = &p->threads;
	while (*pp && *pp != t)
		pp = &(*pp)->next;
	if (*pp)
		*pp = t->next;
	kfree(t);
}

static void proc_gone(BProc* p) {
	if (p->dead)
		return;
	p->dead = true;
	BProc** pp = &all_procs;
	while (*pp && *pp != p)
		pp = &(*pp)->next;
	if (*pp)
		*pp = p->next;
	for (int c = 0; c < BINDER_CTX_COUNT; c++)
		if (ctx_mgr[c] && ctx_mgr[c]->owner == p) {
			BNode* m = ctx_mgr[c];
			ctx_mgr[c] = NULL;
			m->local_strong--;
			m->local_weak--;
		}
	while (p->threads)
		thread_gone(p, p->threads);
	/* work nobody of this process will read */
	BWork* w;
	while ((w = q_pop(&p->todo)) != NULL) {
		if (w->type == W_TXN) {
			BTxn* t = w->txn;
			if (t->from_thread) {
				if (t->from_thread->stack == t)
					t->from_thread->stack = t->from_parent;
				queue_return(t->from_thread, BR_DEAD_REPLY);
			}
			txn_free(t);
		}
		if (w->type == W_NODE)
			w->node->work_queued = false;
		kfree(w);
	}
	/* transactions of others that name it */
	for (BTxn* x = all_txns; x; x = x->all_next) {
		if (x->from_proc == p)
			x->from_proc = NULL;
		if (x->to_proc == p)
			x->to_proc = NULL;
	}
	/* its references: the owners hear of the drop */
	while (p->refs) {
		BRef* r = p->refs;
		BNode* n = r->node;
		if (r->strong)
			n->refs_strong--;
		if (r->weak)
			n->refs_weak--;
		ref_unlink(r);
		kfree(r);
		node_update(n, NULL);
	}
	/* its nodes die: holders that asked are told */
	while (p->nodes) {
		BNode* n = p->nodes;
		p->nodes = n->next;
		n->owner = NULL;
		while ((w = q_pop(&n->async_todo)) != NULL) {
			txn_free(w->txn);
			kfree(w);
		}
		n->async_busy = false;
		for (BRef* r = n->refs; r; r = r->node_next) {
			if (r->death_req && !r->death_sent) {
				BWork* d = work_new(W_DEAD_BINDER);
				if (d) {
					d->cookie = r->death_cookie;
					r->death_sent = true;
					queue_proc(r->proc, d);
				}
			}
		}
		n->has_strong = n->has_weak = false;
		node_maybe_free(n);
	}
	while (p->bufs) {
		BBuf* b = p->bufs;
		p->bufs = b->next;
		if (b->txn)
			b->txn->buffer = NULL;
		kfree(b);
	}
	if (p->area)
		AuLinuxShmPut(p->area);
	p->area = NULL;
}

void AuBinderRelease(void* bpv, AuProcess* closer, bool last) {
	BProc* p = (BProc*)bpv;
	if (!p)
		return;
	/* its process closing it ends it (copies a fork left behind do not
	 * keep its objects alive); the struct goes with the last copy */
	if (!p->dead && (last || (closer && closer->proc_id == p->pid)))
		proc_gone(p);
	if (last)
		kfree(p);
}

int64_t AuBinderIoctl(void* bpv, uint32_t cmd, uint64_t arg, uint64_t keep_x0) {
	BProc* p = (BProc*)bpv;
	if (!p || p->dead)
		return -B_EBADF;
	AuProcess* cur = AuProcessCurrent();
	if (!cur || cur->proc_id != p->pid)
		return -B_EINVAL; /* used after fork */
	BThread* thr = thread_get(p, true);
	if (!thr)
		return -B_ENOMEM;
	/* back from a wait: not waiting any more */
	if (thr->waiting) {
		thr->waiting = false;
		if (thr->waiting_proc && p->waiting_proc > 0)
			p->waiting_proc--;
		thr->waiting_proc = false;
	}

	switch (cmd) {
	case BINDER_WRITE_READ: {
		if (!arg)
			return -B_EFAULT;
		binder_write_read_t bwr;
		memcpy(&bwr, (void*)arg, sizeof(bwr));
		if (bwr.write_size > bwr.write_consumed) {
			int r = do_write(p, thr, bwr.write_buffer, bwr.write_size, &bwr.write_consumed);
			memcpy((void*)arg, &bwr, sizeof(bwr));
			if (r < 0)
				return r;
		}
		if (bwr.read_size > bwr.read_consumed) {
			int r = do_read(p, thr, bwr.read_buffer, bwr.read_size, &bwr.read_consumed);
			memcpy((void*)arg, &bwr, sizeof(bwr));
			if (r == 1) {
				/* sleep with the ioctl re-armed: the write half is recorded
				 * as consumed, so the rerun only reads. Does not return. */
				return AuLinuxWaitRestart(keep_x0, BINDER_WAIT_SLICE_MS);
			}
			if (r < 0)
				return r;
		}
		AuLinuxWaitDone();
		return 0;
	}
	case BINDER_SET_MAX_THREADS: {
		uint32_t n;
		memcpy(&n, (void*)arg, 4);
		p->max_threads = (int)n;
		return 0;
	}
	case BINDER_SET_CONTEXT_MGR:
	case BINDER_SET_CONTEXT_MGR_EXT: {
		if (ctx_mgr[p->ctx])
			return -B_EBUSY;
		binder_flat_object_t f;
		memset(&f, 0, sizeof(f));
		if (cmd == BINDER_SET_CONTEXT_MGR_EXT)
			memcpy(&f, (void*)arg, sizeof(f));
		BNode* n = node_get(p, f.binder, f.cookie, f.flags);
		if (!n)
			return -B_ENOMEM;
		/* pinned for as long as it serves */
		n->local_strong++;
		n->local_weak++;
		n->has_strong = n->has_weak = true;
		ctx_mgr[p->ctx] = n;
		UARTDebugOut("[binder]: pid %d is the context manager of device %d \r\n", p->pid, p->ctx);
		return 0;
	}
	case BINDER_THREAD_EXIT:
		thread_gone(p, thr);
		return 0;
	case BINDER_VERSION: {
		int32_t v = BINDER_PROTOCOL_VERSION;
		memcpy((void*)arg, &v, 4);
		return 0;
	}
	case BINDER_ENABLE_ONEWAY_SPAM_DETECTION:
	case BINDER_SET_IDLE_TIMEOUT:
	case BINDER_SET_IDLE_PRIORITY:
		return 0;
	case BINDER_GET_EXTENDED_ERROR: {
		uint32_t e[3] = {0, BR_OK, 0};
		memcpy((void*)arg, e, sizeof(e));
		return 0;
	}
	default:
		return -B_EINVAL;
	}
}
