/**
 * Ipc/maibra.h -- kernel side of the Maibra transfer broker. The user ABI is
 * in BaseHdr/aumaibra.h; the design in Docs/Development/Maibra.md.
 */
#ifndef __MAIBRA_KERNEL_H__
#define __MAIBRA_KERNEL_H__

#include <process.h>

/* registers /dev/maibra */
extern void AuMaibraInitialize(void);

/* drops every endpoint and transfer reference proc holds; called from
 * AuProcessClean next to AuIpcProcessGone. Safe to call more than once. */
extern void AuMaibraProcessGone(AuProcess* proc);

#endif
