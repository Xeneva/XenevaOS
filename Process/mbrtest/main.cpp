/*
 * Process/mbrtest/main.cpp -- headless test of the Maibra transfer broker.
 *
 * One source, two executables:
 *   mbrtest.exe    registers as the compositor and the source, spawns the
 *                  receiver, then makes transfers and "drops" them itself.
 *   mbrrecv.exe    (built with -DMBR_RECEIVER_ONLY) an ordinary receiver:
 *                  verifies what it gets and answers DONE, or rejects /
 *                  ignores / dies on cue (by size).
 *
 * If maibrad is running with a peer configured (127.0.0.1 for a single VM),
 * one transfer also goes out through the network and comes back in.
 *
 * Every line is "[mbrtest] PASS|FAIL ..." on the serial log, then a SUMMARY.
 */
#include <_xeneva.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/_kefile.h>
#include <sys/_keproc.h>
#include <sys/_ketime.h>
#include <maibra.h>
#include <mbrparcel.h>

#define SZ_REJECT   4097    /* receiver rejects                       */
#define SZ_IGNORE   4099    /* receiver never answers -> timeout      */
#define SZ_DIE      4101    /* receiver accepts and exits             */
#define SZ_QUIT     1       /* receiver acknowledges and exits        */
#define RESULT_BAD  -100    /* receiver: data did not verify          */

static int g_ok, g_bad;
static const char* g_who = "mbrtest";

static void check(const char* what, long got, long want) {
	if (got == want) {
		g_ok++;
		_KePrint("[%s] PASS %s (%d)\r\n", g_who, what, (int)got);
	} else {
		g_bad++;
		_KePrint("[%s] FAIL %s got=%d want=%d\r\n", g_who, what, (int)got, (int)want);
	}
}

static void fill(uint8_t* p, uint32_t len) {
	for (uint32_t i = 0; i < len; i++)
		p[i] = (uint8_t)(i * 31u + len);
}

static int verify(const uint8_t* p, uint32_t len) {
	for (uint32_t i = 0; i < len; i++)
		if (p[i] != (uint8_t)(i * 31u + len))
			return 0;
	return 1;
}

/* ===================================================================== */
/* receiver                                                               */
/* ===================================================================== */

static int32_t check_payload(const uint8_t* data, uint32_t len) {
	MbrParcelView v;
	if (len >= sizeof(MbrParcelHeader) && ((const MbrParcelHeader*)data)->magic == MBR_PARCEL_MAGIC) {
		if (MbrParcelOpen(&v, data, len) != MBR_OK)
			return RESULT_BAD;
		const void* st;
		uint32_t stlen;
		const void* mf;
		uint32_t mflen;
		if (MbrParcelFind(&v, MBR_SEC_STATE, 0, &st, &stlen) != MBR_OK ||
			MbrParcelFind(&v, MBR_SEC_MANIFEST, 0, &mf, &mflen) != MBR_OK || mflen != sizeof(MbrManifest))
			return RESULT_BAD;
		_KePrint("[mbrrecv] parcel from '%s' element '%s', %d state bytes\r\n",
				 ((const MbrManifest*)mf)->origin_app, ((const MbrManifest*)mf)->element, stlen);
		return verify((const uint8_t*)st, stlen) ? MBR_OK : RESULT_BAD;
	}
	return verify(data, len) ? MBR_OK : RESULT_BAD;
}

__attribute__((unused)) static int receiver_main(void) {
	g_who = "mbrrecv";
	int rc = MaibraOpen(MBR_REG_ACCEPT, "mbrrecv");
	check("receiver registers", rc, MBR_OK);
	check("an ordinary app cannot take the compositor role", MaibraOpen(MBR_ROLE_COMPOSITOR | MBR_REG_ACCEPT, "mbrrecv"),
		  MBR_E_PERM);
	check("  ... nor the transport role", MaibraOpen(MBR_ROLE_TRANSPORT | MBR_REG_ACCEPT, "mbrrecv"), MBR_E_PERM);
	check("a non-compositor cannot drop", MaibraDrop(0x1234, MBR_TARGET_PID, 1, 0, 0, 0), MBR_E_PERM);
	MbrPeerList none;
	memset(&none, 0, sizeof(none));
	check("an ordinary app cannot set peers", MaibraSetPeers(&none), MBR_E_PERM);

	uint64_t idle_since = _KeGetCurrentMS();
	for (;;) {
		MbrEvent ev;
		if (MaibraNextEvent(&ev, 1000) != MBR_OK) {
			if (_KeGetCurrentMS() - idle_since > 180000) {
				_KePrint("[mbrrecv] idle for 3 minutes, exiting\r\n");
				break;
			}
			continue;
		}
		idle_since = _KeGetCurrentMS();
		if (ev.type != MBR_EVT_OFFER)
			continue;
		_KePrint("[mbrrecv] OFFER xfer %x, %d bytes from pid %d peer %d at (%d,%d)\r\n", ev.xfer, ev.size, ev.pid,
				 ev.peer, ev.x, ev.y);
		if (ev.size == SZ_REJECT) {
			MaibraReject(ev.xfer);
			continue;
		}
		if (ev.size == SZ_IGNORE)
			continue;
		if (ev.size == SZ_DIE) {
			MbrAccept a;
			MaibraAccept(ev.xfer, &a);
			_KePrint("[mbrrecv] accepted and exiting without DONE\r\n");
			_KeProcessExit();
			return 0;
		}
		void* data = NULL;
		uint32_t len = 0;
		MbrAccept info;
		rc = MaibraReceive(ev.xfer, &data, &len, &info);
		if (rc != MBR_OK) {
			_KePrint("[mbrrecv] receive failed: %s\r\n", MaibraStrError(rc));
			continue;
		}
		check("second ACCEPT of the same transfer", MaibraAccept(ev.xfer, NULL), MBR_E_STATE);
		if (ev.size == SZ_QUIT) {
			MaibraDone(ev.xfer, MBR_OK);
			free(data);
			break;
		}
		int32_t result = check_payload((const uint8_t*)data, len);
		check(result == MBR_OK ? "received bytes verify" : "received bytes verify (mismatch)", result, MBR_OK);
		free(data);
		MaibraDone(ev.xfer, result);
		check("DONE twice is refused", MaibraDone(ev.xfer, MBR_OK), MBR_E_NOENT);
	}
	_KePrint("[mbrrecv] SUMMARY %d ok, %d failed\r\n", g_ok, g_bad);
	MaibraClose();
	return g_bad;
}

/* ===================================================================== */
/* compositor + source                                                    */
/* ===================================================================== */

static int g_child = -1;

static int find_pid(const char* name) {
	int n = _KeGetNumProcessCount();
	if (n <= 0)
		return -1;
	XEProcessList* list = (XEProcessList*)malloc(n * sizeof(XEProcessList));
	if (!list)
		return -1;
	memset(list, 0, n * sizeof(XEProcessList));
	int pid = -1;
	if (_KeProcessFetch(list, n) == 0)
		for (int i = 0; i < n; i++)
			if (!strcmp(list[i].name, name))
				pid = list[i].proc_id;
	free(list);
	return pid;
}

/* wait for an event of type for xfer (-1: any); want_remote: DRAG_BEGIN with a peer */
static int wait_for(uint32_t type, int32_t xfer, bool want_remote, uint32_t timeout_ms, MbrEvent* out) {
	uint64_t end = _KeGetCurrentMS() + timeout_ms;
	while (_KeGetCurrentMS() < end) {
		MbrEvent ev;
		if (MaibraNextEvent(&ev, 200) != MBR_OK)
			continue;
		bool match = ev.type == type && (xfer < 0 || ev.xfer == xfer) && (!want_remote || ev.peer != 0);
		if (match) {
			if (out)
				*out = ev;
			return 1;
		}
		_KePrint("[mbrtest] (passing over %s xfer %x status %d)\r\n", MaibraEventName(ev.type), ev.xfer, ev.status);
	}
	return 0;
}

/* send, see DRAG_BEGIN, drop on the receiver, return the COMPLETE status */
static int round_trip(const void* data, uint32_t len, uint32_t timeout_ms) {
	int32_t x = -1;
	int rc = MaibraSend(data, len, MBR_MODE_COPY, 7, 10, 20, 80, 32, &x);
	if (rc != MBR_OK)
		return rc;
	MbrEvent ev;
	if (!wait_for(MBR_EVT_DRAG_BEGIN, x, false, 2000, &ev))
		return -1000;
	if (ev.size != len || ev.w != 80 || ev.h != 32)
		return -1001;
	rc = MaibraDrop(x, MBR_TARGET_PID, g_child, 3, 40, 50);
	if (rc != MBR_OK)
		return rc;
	if (!wait_for(MBR_EVT_COMPLETE, x, false, timeout_ms, &ev))
		return -1002;
	return ev.status;
}

static int drag_only(uint32_t len, int32_t* x) {
	uint8_t* buf = (uint8_t*)malloc(len);
	fill(buf, len);
	int rc = MaibraSend(buf, len, MBR_MODE_COPY, 0, 0, 0, 1, 1, x);
	free(buf);
	if (rc == MBR_OK && !wait_for(MBR_EVT_DRAG_BEGIN, *x, false, 2000, NULL))
		rc = -1000;
	return rc;
}

static void test_network(void) {
	MbrPeerList pl;
	memset(&pl, 0, sizeof(pl));
	int have_daemon = _KeOpenFile((char*)"/maibrad.exe", FILE_OPEN_READ_ONLY);
	if (have_daemon < 0) {
		_KePrint("[mbrtest] SKIP network: maibrad.exe not in the image\r\n");
		return;
	}
	_KeCloseFile(have_daemon);
	for (int i = 0; i < 50 && pl.count == 0; i++) {
		MaibraGetPeers(&pl);
		if (!pl.count)
			_KeProcessSleep(100);
	}
	if (!pl.count) {
		check("maibrad published a peer", 0, 1);
		return;
	}
	uint32_t peer = pl.peers[0].id;
	_KePrint("[mbrtest] network round trip through peer %d '%s'\r\n", peer, pl.peers[0].name);

	uint32_t stlen = 1024 * 1024;
	uint8_t* state = (uint8_t*)malloc(stlen);
	fill(state, stlen);
	MbrManifest mf;
	memset(&mf, 0, sizeof(mf));
	strcpy(mf.origin_app, "mbrtest");
	strcpy(mf.element, "test.network");
	mf.element_version = 1;
	mf.origin_arch = MBR_ARCH_ARM64;
	MbrParcelBuilder b;
	MbrParcelInit(&b, 0);
	MbrParcelAdd(&b, MBR_SEC_MANIFEST, 0, &mf, sizeof(mf));
	MbrParcelAdd(&b, MBR_SEC_STATE, 0, state, stlen);
	void* parcel;
	uint32_t plen;
	check("network parcel builds", MbrParcelFinish(&b, &parcel, &plen), MBR_OK);
	free(state);

	uint64_t t0 = _KeGetCurrentMS();
	int32_t x = -1;
	check("network send", MaibraSend(parcel, plen, MBR_MODE_COPY, 1, 0, 0, 64, 64, &x), MBR_OK);
	free(parcel);
	check("network: DRAG_BEGIN of ours", wait_for(MBR_EVT_DRAG_BEGIN, x, false, 2000, NULL), 1);
	check("network: drop on the peer", MaibraDrop(x, MBR_TARGET_PEER, (int32_t)peer, 0, 0, 0), MBR_OK);
	MbrEvent in;
	check("network: the transfer comes back in as a remote drag", wait_for(MBR_EVT_DRAG_BEGIN, -1, true, 20000, &in),
		  1);
	check("network: incoming size matches", (long)in.size, (long)plen);
	check("network: drop the incoming transfer on the receiver", MaibraDrop(in.xfer, MBR_TARGET_PID, g_child, 0, 5, 5),
		  MBR_OK);
	MbrEvent done;
	int got = wait_for(MBR_EVT_COMPLETE, x, false, 20000, &done);
	check("network: source gets COMPLETE", got, 1);
	if (got)
		check("network: result travelled back", done.status, MBR_OK);
	_KePrint("[mbrtest] network round trip of %d bytes took %d ms\r\n", plen, (int)(_KeGetCurrentMS() - t0));
}

int main(int argc, char* argv[]) {
	(void)argc;
	(void)argv;
#ifdef MBR_RECEIVER_ONLY
	return receiver_main();
#endif

	_KePrint("[mbrtest] start\r\n");
	MbrStats st0;
	memset(&st0, 0, sizeof(st0));
	check("stats before registering", MaibraGetStats(&st0), MBR_OK);
	check("calls before registering are refused", MaibraCreate(16, NULL), MBR_E_NOREG);
	check("register as compositor", MaibraOpen(MBR_ROLE_COMPOSITOR, "mbrtest"), MBR_OK);
	check("BEGIN without a transfer", MaibraBegin(0x7fff00, 0, 0, 0, 0, 0, 0), MBR_E_NOENT);

	/* Init starts mbrrecv.exe next to us. Loading it from here put zeroed
	 * pages in its image (kernel loader: "missing page cache"), and a second
	 * instance of mbrtest.exe lost its argv, so the test does not spawn it. */
	MbrStats st;
	for (int i = 0; i < 200 && g_child <= 0; i++) {
		g_child = find_pid("mbrrecv");
		if (g_child <= 0)
			_KeProcessSleep(50);
	}
	check("receiver process found", g_child > 0, 1);
	int up = 0;
	for (int i = 0; i < 200 && !up; i++) {
		MaibraGetStats(&st);
		up = st.endpoints >= st0.endpoints + 2;
		if (!up)
			_KeProcessSleep(50);
	}
	check("receiver registered", up, 1);

	/* --- happy paths --- */
	uint8_t small[100];
	fill(small, sizeof(small));
	check("small transfer", round_trip(small, sizeof(small), 3000), MBR_OK);

	{
		uint32_t stlen = 64 * 1024;
		uint8_t* state = (uint8_t*)malloc(stlen);
		fill(state, stlen);
		MbrManifest mf;
		memset(&mf, 0, sizeof(mf));
		strcpy(mf.origin_app, "mbrtest");
		strcpy(mf.element, "test.counter");
		MbrParcelBuilder b;
		MbrParcelInit(&b, 0);
		MbrParcelAdd(&b, MBR_SEC_MANIFEST, 0, &mf, sizeof(mf));
		MbrParcelAdd(&b, MBR_SEC_STATE, 0, state, stlen);
		void* parcel;
		uint32_t plen;
		check("parcel builds", MbrParcelFinish(&b, &parcel, &plen), MBR_OK);
		MbrParcelView v;
		check("parcel opens locally", MbrParcelOpen(&v, parcel, plen), MBR_OK);
		((uint8_t*)parcel)[plen - 1] ^= 1;
		check("damaged parcel is refused", MbrParcelOpen(&v, parcel, plen), MBR_E_INVAL);
		((uint8_t*)parcel)[plen - 1] ^= 1;
		check("parcel transfer", round_trip(parcel, plen, 3000), MBR_OK);
		free(parcel);
		free(state);
	}

	{
		uint32_t big = MBR_MAX_XFER_BYTES;
		uint8_t* buf = (uint8_t*)malloc(big);
		fill(buf, big);
		uint64_t t0 = _KeGetCurrentMS();
		check("4 MiB transfer", round_trip(buf, big, 20000), MBR_OK);
		_KePrint("[mbrtest] 4 MiB local transfer took %d ms\r\n", (int)(_KeGetCurrentMS() - t0));
		free(buf);
	}

	/* --- argument and state errors --- */
	int32_t x = -1;
	check("CREATE of 0 bytes", MaibraCreate(0, &x), MBR_E_INVAL);
	check("CREATE over the limit", MaibraCreate(MBR_MAX_XFER_BYTES + 1, &x), MBR_E_INVAL);
	check("CREATE", MaibraCreate(100, &x), MBR_OK);
	check("WRITE past the end", MaibraWrite(x, 90, small, 20), MBR_E_INVAL);
	check("WRITE from a bad pointer", MaibraWrite(x, 0, (void*)0x10, 20), MBR_E_FAULT);
	check("BEGIN before SEAL", MaibraBegin(x, 0, 0, 0, 0, 0, 0), MBR_E_STATE);
	check("SEAL", MaibraSeal(x), MBR_OK);
	check("WRITE after SEAL", MaibraWrite(x, 0, small, 10), MBR_E_STATE);
	check("remote BEGIN by a non-transport", MaibraBeginRemote(x, 5), MBR_E_PERM);
	check("BEGIN", MaibraBegin(x, 0, 0, 0, 0, 1, 1), MBR_OK);
	check("  ... DRAG_BEGIN", wait_for(MBR_EVT_DRAG_BEGIN, x, false, 2000, NULL), 1);
	check("BEGIN twice", MaibraBegin(x, 0, 0, 0, 0, 1, 1), MBR_E_STATE);
	check("READ by a process that is not the receiver", MaibraRead(x, 0, small, 10), MBR_E_PERM);
	check("ACCEPT by a process that is not the receiver", MaibraAccept(x, NULL), MBR_E_PERM);

	/* --- endings --- */
	MbrEvent ev;
	check("drop cancel", MaibraDrop(x, MBR_TARGET_CANCEL, 0, 0, 0, 0), MBR_OK);
	check("  ... COMPLETE(cancelled)", wait_for(MBR_EVT_COMPLETE, x, false, 2000, &ev) ? ev.status : 1,
		  MBR_E_CANCELLED);
	check("stale id after it ended", MaibraSeal(x), MBR_E_NOENT);

	check("drag for missing target", drag_only(64, &x), MBR_OK);
	check("drop on a pid with no endpoint", MaibraDrop(x, MBR_TARGET_PID, 99999, 0, 0, 0), MBR_OK);
	check("  ... COMPLETE(no target)", wait_for(MBR_EVT_COMPLETE, x, false, 2000, &ev) ? ev.status : 1,
		  MBR_E_NOTARGET);

	check("drag for discard", drag_only(64, &x), MBR_OK);
	check("discard while dragging", MaibraDiscard(x), MBR_OK);
	check("  ... compositor gets DRAG_CANCEL", wait_for(MBR_EVT_DRAG_CANCEL, x, false, 2000, NULL), 1);

	check("drag for reject", drag_only(SZ_REJECT, &x), MBR_OK);
	MaibraDrop(x, MBR_TARGET_PID, g_child, 0, 0, 0);
	check("  ... COMPLETE(rejected)", wait_for(MBR_EVT_COMPLETE, x, false, 3000, &ev) ? ev.status : 1,
		  MBR_E_REJECTED);

	check("drag for timeout", drag_only(SZ_IGNORE, &x), MBR_OK);
	uint64_t t0 = _KeGetCurrentMS();
	MaibraDrop(x, MBR_TARGET_PID, g_child, 0, 0, 0);
	check("  ... COMPLETE(timeout)", wait_for(MBR_EVT_COMPLETE, x, false, 9000, &ev) ? ev.status : 1, MBR_E_TIMEOUT);
	uint32_t waited = (uint32_t)(_KeGetCurrentMS() - t0);
	check("  ... after the 5 s offer timeout", waited >= MBR_OFFER_TIMEOUT_MS && waited < MBR_OFFER_TIMEOUT_MS + 2500,
		  1);

	/* --- per-process limit --- */
	int32_t ids[MBR_MAX_XFERS_PER_PROC + 1];
	int made = 0;
	for (int i = 0; i < MBR_MAX_XFERS_PER_PROC; i++)
		if (MaibraCreate(4096, &ids[i]) == MBR_OK)
			made++;
	check("create up to the per-process limit", made, MBR_MAX_XFERS_PER_PROC);
	check("one more is refused", MaibraCreate(4096, &ids[MBR_MAX_XFERS_PER_PROC]), MBR_E_BUSY);
	for (int i = 0; i < made; i++)
		MaibraDiscard(ids[i]);

	/* --- network (needs maibrad) --- */
	test_network();

	/* --- receiver dies holding a transfer: last, it takes the receiver --- */
	check("drag for a dying receiver", drag_only(SZ_DIE, &x), MBR_OK);
	MaibraDrop(x, MBR_TARGET_PID, g_child, 0, 0, 0);
	check("  ... COMPLETE(dead)", wait_for(MBR_EVT_COMPLETE, x, false, 10000, &ev) ? ev.status : 1, MBR_E_DEAD);

	/* nothing may be left behind */
	_KeProcessSleep(200);
	MaibraGetStats(&st);
	_KePrint("[mbrtest] stats: %d live transfers, %d pages, %d created, %d completed\r\n", st.live_xfers,
			 st.live_pages, st.total_created, st.total_completed);
	check("no live transfers left", (long)st.live_xfers, 0);
	check("no kernel pages left", (long)st.live_pages, 0);

	MaibraClose();
	_KePrint("[mbrtest] SUMMARY %d ok, %d failed\r\n", g_ok, g_bad);
	return g_bad;
}
