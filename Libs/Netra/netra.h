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

#ifndef __NETRA_H__
#define __NETRA_H__

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Netra -- a small inference engine for float convolutional networks
 * (hand tracking and the like) on XenevaOS.
 *
 * Networks come from TensorFlow Lite models through Tools/netra/tflite2nnb.py
 * as .nnb files: an operator list, fp32 weights already laid out for the
 * kernels, and a planned activation arena. Activations are NHWC, batch 1.
 *
 *   NetraNet* net = NetraLoad(file_bytes, file_size);   // keeps the bytes
 *   float* in = NetraInput(net, 0, shape);               // fill it
 *   NetraRun(net);
 *   const float* out = NetraOutput(net, 0, shape);
 *
 * The file bytes must stay valid while the network is in use (weights are
 * read in place); the arena is the only allocation.
 */

typedef struct netra_net NetraNet;

/* operators of a .nnb (Tools/netra/tflite2nnb.py) */
#define NETRA_OP_CONV_2D		   1
#define NETRA_OP_DEPTHWISE_CONV_2D 2
#define NETRA_OP_FULLY_CONNECTED   3
#define NETRA_OP_ADD			   4
#define NETRA_OP_PRELU			   5
#define NETRA_OP_MAX_POOL_2D	   6
#define NETRA_OP_AVERAGE_POOL_2D   7
#define NETRA_OP_PAD			   8
#define NETRA_OP_RESIZE_BILINEAR   9
#define NETRA_OP_RESHAPE		   10
#define NETRA_OP_CONCATENATION	   11
#define NETRA_OP_MEAN			   12
#define NETRA_OP_LOGISTIC		   13
#define NETRA_OP_RELU			   14
#define NETRA_OP_RELU6			   15

/*
 * NetraLoad -- parse a .nnb image and allocate its arena
 * @return the network, NULL if the image is not valid
 */
NetraNet* NetraLoad(const void* image, size_t size);

/* NetraFree -- release the arena and the network (not the image) */
void NetraFree(NetraNet* net);

/*
 * NetraInput / NetraOutput -- a model input or output tensor; shape (4
 * ints, rank padded at the front with 1) may be NULL
 */
float* NetraInput(NetraNet* net, int index, int* shape);
const float* NetraOutput(NetraNet* net, int index, int* shape);
int NetraInputCount(NetraNet* net);
int NetraOutputCount(NetraNet* net);

/*
 * NetraSetThreads -- run convolutions on up to n threads. The caller
 * provides the thread runner: run(job, arg, n) must call job(arg, i, n)
 * for i in 0..n-1, concurrently, and return when all are done.
 */
typedef void (*NetraJob)(void* arg, int index, int count);
typedef void (*NetraRunner)(NetraJob job, void* arg, int count);
void NetraSetThreads(NetraNet* net, int n, NetraRunner runner);

/* NetraRun -- run the network once; 0 on success */
int NetraRun(NetraNet* net);

/*
 * Profiling: with a clock (microseconds) set, NetraRun adds the time of
 * every operator to its type's total. NetraProfile copies the totals
 * (indexed by NETRA_OP_*, NETRA_OP_COUNT entries) and clears them.
 */
#define NETRA_OP_COUNT 16
typedef uint64_t (*NetraClock)(void);
void NetraSetClock(NetraNet* net, NetraClock clock);
void NetraProfile(NetraNet* net, uint64_t* us_per_type);

#ifdef __cplusplus
}
#endif

#endif
