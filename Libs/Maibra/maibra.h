/**
 * maibra.h -- user-space side of Maibra (Docs/Development/Maibra.md).
 *
 * Three parts, one static library (libMaibra.a):
 *   maibra.h      calls on /dev/maibra (kernel ABI: BaseHdr/aumaibra.h)
 *   mbrparcel.h   the parcel container: header, section table, CRC32
 *   mbrwire.h     the TCP framing maibrad speaks between devices
 *
 * Every function returns MBR_OK or a negative MBR_E_* code.
 */
#ifndef __LIB_MAIBRA_H__
#define __LIB_MAIBRA_H__

#include <stdint.h>
#include <aumaibra.h>

#ifdef __cplusplus
extern "C" {
#endif

/* open /dev/maibra and register this process (MBR_ROLE_* | MBR_REG_* flags) */
int MaibraOpen(uint32_t flags, const char* name);
/* unregister and close; live transfers this process made are cancelled */
void MaibraClose(void);
int MaibraIsOpen(void);

/* ---- source side ---- */
int MaibraCreate(uint32_t size, int32_t* xfer);
int MaibraWrite(int32_t xfer, uint32_t offset, const void* buf, uint32_t len);
int MaibraSeal(int32_t xfer);
int MaibraBegin(int32_t xfer, uint32_t mode, uint32_t window, int x, int y, int w, int h);
/* transport only: begin a transfer that arrived from peer */
int MaibraBeginRemote(int32_t xfer, uint32_t origin_peer);
/* the same, with the mode and the size of the thing being carried */
int MaibraBeginRemoteEx(int32_t xfer, uint32_t origin_peer, uint32_t mode, int w, int h);
int MaibraDiscard(int32_t xfer);
/* CREATE + WRITE + SEAL + BEGIN in one go; on failure nothing is left behind */
int MaibraSend(const void* data, uint32_t len, uint32_t mode, uint32_t window, int x, int y, int w, int h,
			int32_t* xfer);

/* ---- compositor ---- */
int MaibraDrop(int32_t xfer, uint32_t kind, int32_t target, uint32_t window, int x, int y);

/* ---- receiver / transport ---- */
int MaibraAccept(int32_t xfer, MbrAccept* info);
int MaibraRead(int32_t xfer, uint32_t offset, void* buf, uint32_t len);
int MaibraReject(int32_t xfer);
int MaibraDone(int32_t xfer, int32_t result);
/* ACCEPT + READ everything into a malloc'd buffer (free() it); call MaibraDone after */
int MaibraReceive(int32_t xfer, void** data, uint32_t* len, MbrAccept* info);

/* ---- events ---- */
/* next queued event; waits up to timeout_ms (0 = just look). MBR_E_EMPTY if none */
int MaibraNextEvent(MbrEvent* ev, uint32_t timeout_ms);

/* ---- peers / status ---- */
int MaibraGetPeers(MbrPeerList* list);
int MaibraSetPeers(const MbrPeerList* list);   /* transport only */
/* transport only: a notice for the compositor (MBR_NOTE_*, MBR_VIA_*, MBR_WHY_*) */
int MaibraNote(uint32_t note, uint32_t peer, int32_t status, int32_t why);
int MaibraGetStats(MbrStats* st);

const char* MaibraStrError(int code);
const char* MaibraEventName(uint32_t type);

#ifdef __cplusplus
}
#endif

#endif
