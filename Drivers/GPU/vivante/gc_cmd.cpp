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
 * Command streams. The front end reads 32 bit words; every command starts
 * on an 8 byte boundary:
 *
 *   LOAD_STATE  header (count << 16 | state address >> 2), values
 *   DRAW_2D     header (rectangle count << 8), a pad word, then per
 *               rectangle top-left and bottom-right (x | y << 16)
 *   STALL       header, from | to << 8 (FE waits until 'to' got the token)
 *   END         stops the front end
 */

#include <aurora.h>
#include <Mm/vmmngr.h>
#include <Mm/pmmngr.h>
#include "vivante.h"

AURORA_PUBLIC bool gc_cmdbuf_alloc(gc_cmdbuf_t* cb, uint32_t pages) {
	uint64_t p = AuPmmngrAllocPages(pages, 1, GC_DMA_LIMIT, AURORA_PAGE_KERNEL);
	if (p == PMM_INVALID_PHYS || p + (uint64_t)pages * PAGE_SIZE > GC_DMA_LIMIT + 1)
		return false;
	cb->va = (volatile uint32_t*)AuMapMMIO(p, pages);
	if (!cb->va)
		return false;
	cb->phys = (uint32_t)p;
	cb->size = pages * PAGE_SIZE;
	cb->pos = 0;
	return true;
}

AURORA_PUBLIC void gc_cmd_reset(gc_cmdbuf_t* cb) {
	cb->pos = 0;
}

AURORA_PUBLIC void gc_cmd_emit(gc_cmdbuf_t* cb, uint32_t word) {
	if (cb->pos + 4 > cb->size)
		return;
	cb->va[cb->pos / 4] = word;
	cb->pos += 4;
}

/* pad to the next command boundary */
AURORA_PUBLIC void gc_cmd_align(gc_cmdbuf_t* cb) {
	while (cb->pos & 7)
		gc_cmd_emit(cb, 0);
}

AURORA_PUBLIC void gc_cmd_state(gc_cmdbuf_t* cb, uint32_t reg, uint32_t value) {
	gc_cmd_align(cb);
	gc_cmd_emit(cb, GC_CMD_LOAD_STATE | (1u << 16) | ((reg >> 2) & 0xFFFF));
	gc_cmd_emit(cb, value);
}

AURORA_PUBLIC void gc_cmd_pipe(gc_cmdbuf_t* cb, uint32_t pipe) {
	gc_cmd_state(cb, GC_GL_PIPE_SELECT, pipe);
}

/* the front end waits until the pixel engine has finished everything
 * queued before it */
AURORA_PUBLIC void gc_cmd_wait_idle(gc_cmdbuf_t* cb) {
	uint32_t token = GC_SYNC_FE | (GC_SYNC_PE << 8);
	gc_cmd_state(cb, GC_GL_SEMAPHORE, token);
	gc_cmd_align(cb);
	gc_cmd_emit(cb, GC_CMD_STALL);
	gc_cmd_emit(cb, token);
}

AURORA_PUBLIC void gc_cmd_end(gc_cmdbuf_t* cb) {
	gc_cmd_align(cb);
	gc_cmd_emit(cb, GC_CMD_END);
	gc_cmd_emit(cb, 0);
}

/* raise event 'id' (HI_INTR_ACK bit, and the interrupt) once the pixel
 * engine has finished everything before it */
AURORA_PUBLIC void gc_cmd_event(gc_cmdbuf_t* cb, uint32_t id) {
	gc_cmd_state(cb, GC_GL_EVENT, GC_EVENT_ID(id) | GC_EVENT_FROM_PE);
}
