/**
 * maibra.cpp -- calls on /dev/maibra. See maibra.h.
 */
#include "maibra.h"
#include <stdlib.h>
#include <string.h>
#include <sys/_kefile.h>

static int g_fd = -1;

static int ioc(int code, void* arg) {
	if (g_fd < 0)
		return MBR_E_NOREG;
	return _KeFileIoControl(g_fd, code, arg);
}

extern "C" int MaibraOpen(uint32_t flags, const char* name) {
	if (g_fd < 0) {
		g_fd = _KeOpenFile((char*)MBR_DEVICE_PATH, FILE_OPEN_READ_ONLY);
		if (g_fd < 0) {
			g_fd = -1;
			return MBR_E_NOENT;
		}
	}
	MbrRegister r;
	memset(&r, 0, sizeof(r));
	r.flags = flags;
	if (name)
		strncpy(r.name, name, MBR_NAME_MAX - 1);
	return ioc(MBR_IOC_REGISTER, &r);
}

extern "C" void MaibraClose(void) {
	if (g_fd < 0)
		return;
	_KeFileIoControl(g_fd, MBR_IOC_UNREGISTER, NULL);
	_KeCloseFile(g_fd);
	g_fd = -1;
}

extern "C" int MaibraIsOpen(void) {
	return g_fd >= 0;
}

extern "C" int MaibraCreate(uint32_t size, int32_t* xfer) {
	MbrCreate c;
	memset(&c, 0, sizeof(c));
	c.size = size;
	c.xfer = -1;
	int rc = ioc(MBR_IOC_CREATE, &c);
	if (xfer)
		*xfer = rc == MBR_OK ? c.xfer : -1;
	return rc;
}

extern "C" int MaibraWrite(int32_t xfer, uint32_t offset, const void* buf, uint32_t len) {
	MbrIo io;
	memset(&io, 0, sizeof(io));
	io.xfer = xfer;
	io.offset = offset;
	io.buf = (void*)buf;
	io.len = len;
	return ioc(MBR_IOC_WRITE, &io);
}

extern "C" int MaibraRead(int32_t xfer, uint32_t offset, void* buf, uint32_t len) {
	MbrIo io;
	memset(&io, 0, sizeof(io));
	io.xfer = xfer;
	io.offset = offset;
	io.buf = buf;
	io.len = len;
	return ioc(MBR_IOC_READ, &io);
}

static int ref_call(int code, int32_t xfer) {
	MbrRef r;
	r.xfer = xfer;
	r.reserved = 0;
	return ioc(code, &r);
}

extern "C" int MaibraSeal(int32_t xfer) { return ref_call(MBR_IOC_SEAL, xfer); }
extern "C" int MaibraReject(int32_t xfer) { return ref_call(MBR_IOC_REJECT, xfer); }
extern "C" int MaibraDiscard(int32_t xfer) { return ref_call(MBR_IOC_DISCARD, xfer); }

static int begin(int32_t xfer, uint32_t mode, uint32_t window, int x, int y, int w, int h, uint32_t peer) {
	MbrBegin b;
	memset(&b, 0, sizeof(b));
	b.xfer = xfer;
	b.mode = mode;
	b.window = window;
	b.x = x;
	b.y = y;
	b.w = w;
	b.h = h;
	b.origin_peer = peer;
	return ioc(MBR_IOC_BEGIN, &b);
}

extern "C" int MaibraBegin(int32_t xfer, uint32_t mode, uint32_t window, int x, int y, int w, int h) {
	return begin(xfer, mode, window, x, y, w, h, 0);
}

extern "C" int MaibraBeginRemote(int32_t xfer, uint32_t origin_peer) {
	return begin(xfer, MBR_MODE_COPY, 0, 0, 0, 0, 0, origin_peer);
}

extern "C" int MaibraBeginRemoteEx(int32_t xfer, uint32_t origin_peer, uint32_t mode, int w, int h) {
	return begin(xfer, mode, 0, 0, 0, w, h, origin_peer);
}

extern "C" int MaibraSend(const void* data, uint32_t len, uint32_t mode, uint32_t window, int x, int y, int w, int h,
					   int32_t* xfer) {
	int32_t id = -1;
	int rc = MaibraCreate(len, &id);
	if (rc != MBR_OK)
		return rc;
	rc = MaibraWrite(id, 0, data, len);
	if (rc == MBR_OK)
		rc = MaibraSeal(id);
	if (rc == MBR_OK)
		rc = MaibraBegin(id, mode, window, x, y, w, h);
	if (rc != MBR_OK) {
		MaibraDiscard(id);
		id = -1;
	}
	if (xfer)
		*xfer = id;
	return rc;
}

extern "C" int MaibraDrop(int32_t xfer, uint32_t kind, int32_t target, uint32_t window, int x, int y) {
	MbrDrop d;
	memset(&d, 0, sizeof(d));
	d.xfer = xfer;
	d.kind = kind;
	d.target = target;
	d.window = window;
	d.x = x;
	d.y = y;
	return ioc(MBR_IOC_DROP, &d);
}

extern "C" int MaibraAccept(int32_t xfer, MbrAccept* info) {
	MbrAccept a;
	memset(&a, 0, sizeof(a));
	a.xfer = xfer;
	int rc = ioc(MBR_IOC_ACCEPT, &a);
	if (info)
		*info = a;
	return rc;
}

extern "C" int MaibraDone(int32_t xfer, int32_t result) {
	MbrDone d;
	d.xfer = xfer;
	d.result = result;
	return ioc(MBR_IOC_DONE, &d);
}

extern "C" int MaibraReceive(int32_t xfer, void** data, uint32_t* len, MbrAccept* info) {
	MbrAccept a;
	*data = NULL;
	*len = 0;
	int rc = MaibraAccept(xfer, &a);
	if (info)
		*info = a;
	if (rc != MBR_OK)
		return rc;
	void* buf = malloc(a.size);
	if (!buf)
		return MBR_E_NOMEM;
	rc = MaibraRead(xfer, 0, buf, a.size);
	if (rc != MBR_OK) {
		free(buf);
		return rc;
	}
	*data = buf;
	*len = a.size;
	return MBR_OK;
}

extern "C" int MaibraNextEvent(MbrEvent* ev, uint32_t timeout_ms) {
	int rc = ioc(MBR_IOC_NEXT_EVENT, ev);
	if (rc != MBR_E_EMPTY || timeout_ms == 0)
		return rc;
	MbrWait w;
	w.timeout_ms = timeout_ms;
	w.reserved = 0;
	ioc(MBR_IOC_WAIT, &w);              /* resumes here after an event or the timeout */
	return ioc(MBR_IOC_NEXT_EVENT, ev);
}

extern "C" int MaibraGetPeers(MbrPeerList* list) {
	if (g_fd < 0) {
		int fd = _KeOpenFile((char*)MBR_DEVICE_PATH, FILE_OPEN_READ_ONLY);
		if (fd < 0)
			return MBR_E_NOENT;
		int rc = _KeFileIoControl(fd, MBR_IOC_GET_PEERS, list);
		_KeCloseFile(fd);
		return rc;
	}
	return ioc(MBR_IOC_GET_PEERS, list);
}

extern "C" int MaibraSetPeers(const MbrPeerList* list) {
	return ioc(MBR_IOC_SET_PEERS, (void*)list);
}

extern "C" int MaibraNote(uint32_t note, uint32_t peer, int32_t status, int32_t why) {
	MbrEvent ev;
	memset(&ev, 0, sizeof(ev));
	ev.mode = note;
	ev.peer = peer;
	ev.status = status;
	ev.x = why;
	return ioc(MBR_IOC_NOTE, &ev);
}

extern "C" int MaibraGetStats(MbrStats* st) {
	if (g_fd < 0) {
		int fd = _KeOpenFile((char*)MBR_DEVICE_PATH, FILE_OPEN_READ_ONLY);
		if (fd < 0)
			return MBR_E_NOENT;
		int rc = _KeFileIoControl(fd, MBR_IOC_STATS, st);
		_KeCloseFile(fd);
		return rc;
	}
	return ioc(MBR_IOC_STATS, st);
}

extern "C" const char* MaibraStrError(int code) {
	switch (code) {
	case MBR_OK:          return "ok";
	case MBR_E_PERM:      return "not permitted";
	case MBR_E_INVAL:     return "invalid argument";
	case MBR_E_NOENT:     return "no such transfer/peer";
	case MBR_E_BUSY:      return "busy";
	case MBR_E_NOMEM:     return "out of memory";
	case MBR_E_STATE:     return "wrong state";
	case MBR_E_NOREG:     return "not registered";
	case MBR_E_NOCOMP:    return "no compositor";
	case MBR_E_NOTARGET:  return "no drop target";
	case MBR_E_EMPTY:     return "no event";
	case MBR_E_FAULT:     return "bad buffer";
	case MBR_E_REJECTED:  return "rejected";
	case MBR_E_TIMEOUT:   return "timed out";
	case MBR_E_CANCELLED: return "cancelled";
	case MBR_E_DEAD:      return "other side died";
	case MBR_E_NETWORK:   return "network failure";
	}
	return "receiver error";
}

extern "C" const char* MaibraEventName(uint32_t type) {
	switch (type) {
	case MBR_EVT_DRAG_BEGIN:  return "DRAG_BEGIN";
	case MBR_EVT_DRAG_CANCEL: return "DRAG_CANCEL";
	case MBR_EVT_OFFER:       return "OFFER";
	case MBR_EVT_COMPLETE:    return "COMPLETE";
	case MBR_EVT_OUTBOUND:    return "OUTBOUND";
	case MBR_EVT_PEERS:       return "PEERS";
	}
	return "?";
}
