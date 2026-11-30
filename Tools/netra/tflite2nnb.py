#!/usr/bin/env python3
# BSD 2-Clause License
#
# Copyright (c) 2022-2026, Manas Kamal Choudhury
# All rights reserved.
#
# Redistribution and use in source and binary forms, with or without
# modification, are permitted provided that the following conditions are met:
#
# 1. Redistributions of source code must retain the above copyright notice, this
#    list of conditions and the following disclaimer.
#
# 2. Redistributions in binary form must reproduce the above copyright notice,
#    this list of conditions and the following disclaimer in the documentation
#    and/or other materials provided with the distribution.
#
# THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
# AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
# IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
# DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE
# FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
# DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
# SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
# CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
# OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
# OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
"""
tflite2nnb -- convert a TensorFlow Lite model into a Netra network (.nnb).

    tflite2nnb.py model.tflite model.nnb

Netra (Libs/Netra) runs small float convolutional networks on XenevaOS. This
tool reads the .tflite flatbuffer directly (no TensorFlow needed), folds
fp16 weights and DEQUANTIZE ops into fp32 constants, lays weights out the
way the kernels read them, and plans one activation arena in which tensors
whose lifetimes do not overlap share memory.

Supported operators: CONV_2D, DEPTHWISE_CONV_2D, FULLY_CONNECTED, ADD,
PRELU, MAX_POOL_2D, AVERAGE_POOL_2D, PAD, RESIZE_BILINEAR, RESHAPE,
CONCATENATION, MEAN (spatial), LOGISTIC, RELU, RELU6. Activations are NHWC,
batch 1.

File layout (little endian):
    header   "NETRANN1", u32 version, ntensors, nops, ninputs, noutputs,
             u32 arena_bytes, u32 weight_bytes
    inputs   u32 tensor ids, outputs likewise
    tensors  per tensor: i32 shape[4] (rank padded at the front with 1),
             u32 kind (0 arena, 1 weights), u32 offset, u32 bytes
    ops      per op: u32 type, i32 in[4] (-1 unused), i32 out,
             i32 param[12]
    weights  fp32 data, 64 byte aligned
"""

import struct
import sys

# ---------------------------------------------------------------------------
# flatbuffer reading
# ---------------------------------------------------------------------------


class FB:
    def __init__(self, b):
        self.b = b

    def u8(self, o):
        return self.b[o]

    def u32(self, o):
        return struct.unpack_from('<I', self.b, o)[0]

    def i32(self, o):
        return struct.unpack_from('<i', self.b, o)[0]

    def ref(self, o):
        return o + self.u32(o)

    def table(self, o):
        vt = o - self.i32(o)
        vlen = struct.unpack_from('<H', self.b, vt)[0]

        def field(i):
            if 4 + 2 * i >= vlen:
                return None
            off = struct.unpack_from('<H', self.b, vt + 4 + 2 * i)[0]
            return o + off if off else None
        return field

    def vec(self, o):
        o = self.ref(o)
        return o + 4, self.u32(o)

    def ivec(self, o):
        if o is None:
            return []
        p, n = self.vec(o)
        return [self.i32(p + 4 * i) for i in range(n)]

    def tables(self, o):
        if o is None:
            return []
        p, n = self.vec(o)
        return [self.table(self.ref(p + 4 * i)) for i in range(n)]

    def string(self, o):
        if o is None:
            return ''
        p, n = self.vec(o)
        return self.b[p:p + n].decode(errors='replace')


def fint(fb, t, i, default=0):
    o = t(i)
    return fb.i32(o) if o is not None else default


def fbyte(fb, t, i, default=0):
    o = t(i)
    return fb.u8(o) if o is not None else default


# TFLite builtin operators
TFL = {0: 'ADD', 1: 'AVERAGE_POOL_2D', 2: 'CONCATENATION', 3: 'CONV_2D',
       4: 'DEPTHWISE_CONV_2D', 6: 'DEQUANTIZE', 9: 'FULLY_CONNECTED',
       14: 'LOGISTIC', 17: 'MAX_POOL_2D', 19: 'RELU', 21: 'RELU6',
       22: 'RESHAPE', 23: 'RESIZE_BILINEAR', 34: 'PAD', 40: 'MEAN', 54: 'PRELU'}

# Netra operators (Libs/Netra/netra.h)
NN = {'CONV_2D': 1, 'DEPTHWISE_CONV_2D': 2, 'FULLY_CONNECTED': 3, 'ADD': 4,
      'PRELU': 5, 'MAX_POOL_2D': 6, 'AVERAGE_POOL_2D': 7, 'PAD': 8,
      'RESIZE_BILINEAR': 9, 'RESHAPE': 10, 'CONCATENATION': 11, 'MEAN': 12,
      'LOGISTIC': 13, 'RELU': 14, 'RELU6': 15}

# fused activation: TFLite NONE 0, RELU 1, RELU_N1_TO_1 2, RELU6 3
ACT_OK = {0, 1, 3}


def half_to_float(raw):
    n = len(raw) // 2
    return list(struct.unpack('<%de' % n, raw))


def main():
    if len(sys.argv) != 3:
        sys.exit('usage: tflite2nnb.py model.tflite model.nnb')
    b = open(sys.argv[1], 'rb').read()
    fb = FB(b)
    model = fb.table(fb.ref(0))

    codes = []
    for t in fb.tables(model(1)):
        dep = fbyte(fb, t, 0)
        codes.append(max(dep, fint(fb, t, 3)))
    buffers = []
    for t in fb.tables(model(4)):
        o = t(0)
        if o is None:
            buffers.append(b'')
        else:
            p, n = fb.vec(o)
            buffers.append(b[p:p + n])

    subgraphs = fb.tables(model(2))
    if len(subgraphs) != 1:
        sys.exit('one subgraph expected')
    sg = subgraphs[0]

    # tensors
    T = []
    for t in fb.tables(sg(0)):
        shape = fb.ivec(t(0))
        T.append({'shape': shape, 'type': fbyte(fb, t, 1), 'buf': fint(fb, t, 2),
                  'name': fb.string(t(3))})
    sg_in = fb.ivec(sg(1))
    sg_out = fb.ivec(sg(2))

    def const_f32(i):
        t = T[i]
        raw = buffers[t['buf']] if t['buf'] < len(buffers) else b''
        if 'f32' in t:
            return t['f32']
        if not raw:
            return None
        if t['type'] == 0:
            return list(struct.unpack('<%df' % (len(raw) // 4), raw))
        if t['type'] == 1:
            return half_to_float(raw)
        if t['type'] == 2:
            return list(struct.unpack('<%di' % (len(raw) // 4), raw))
        sys.exit('tensor %s: type %d not supported' % (t['name'], t['type']))

    def count(shape):
        n = 1
        for d in shape:
            n *= d
        return n

    # operators; DEQUANTIZE turns into a constant
    ops = []
    for o in fb.tables(sg(3)):
        code = codes[fint(fb, o, 0)]
        name = TFL.get(code)
        if name is None:
            sys.exit('operator %d not supported' % code)
        ins = fb.ivec(o(1))
        outs = fb.ivec(o(2))
        opt = None
        if o(4) is not None:
            opt = fb.table(fb.ref(o(4)))
        if name == 'DEQUANTIZE':
            T[outs[0]]['f32'] = const_f32(ins[0])
            continue
        ops.append((name, ins, outs, opt))

    for t in T:
        if 'f32' not in t and t['buf'] < len(buffers) and buffers[t['buf']]:
            t['f32'] = const_f32(T.index(t))

    def is_const(i):
        return i >= 0 and 'f32' in T[i]

    # emitted tensors: activations get arena slots, constants weight slots
    weights = bytearray()
    out_tensors = []
    tmap = {}

    def pad4(shape):
        s = list(shape)
        if len(s) > 4:
            sys.exit('rank > 4')
        return [1] * (4 - len(s)) + s

    def add_weight(values, shape):
        while len(weights) % 64:
            weights.append(0)
        off = len(weights)
        weights.extend(struct.pack('<%df' % len(values), *values))
        idx = len(out_tensors)
        out_tensors.append({'shape': pad4(shape), 'kind': 1, 'off': off,
                            'bytes': 4 * len(values)})
        return idx

    def act(i):
        if i in tmap:
            return tmap[i]
        idx = len(out_tensors)
        shape = T[i]['shape']
        out_tensors.append({'shape': pad4(shape), 'kind': 0, 'off': 0,
                            'bytes': 4 * count(shape), 'src': i})
        tmap[i] = idx
        return idx

    def chk_act(a, what):
        if a not in ACT_OK:
            sys.exit('%s: fused activation %d not supported' % (what, a))

    nops = []
    for name, ins, outs, opt in ops:
        p = [0] * 12
        nin = [-1, -1, -1, -1]
        if name == 'CONV_2D':
            w = T[ins[1]]['shape']             # OHWI
            co, kh, kw, ci = w
            wv = T[ins[1]]['f32']
            hwio = [0.0] * len(wv)
            for o_ in range(co):
                for y in range(kh):
                    for x in range(kw):
                        for i_ in range(ci):
                            hwio[((y * kw + x) * ci + i_) * co + o_] = \
                                wv[((o_ * kh + y) * kw + x) * ci + i_]
            nin[0] = act(ins[0])
            nin[1] = add_weight(hwio, [kh, kw, ci, co])
            bias = T[ins[2]]['f32'] if len(ins) > 2 and ins[2] >= 0 else [0.0] * co
            nin[2] = add_weight(bias, [co])
            pad_same = fint(fb, opt, 0) == 0
            p[0:7] = [kh, kw, fint(fb, opt, 2, 1), fint(fb, opt, 1, 1),
                      int(pad_same), fbyte(fb, opt, 3), 0]
            chk_act(p[5], name)
            if fint(fb, opt, 4, 1) != 1 or fint(fb, opt, 5, 1) != 1:
                sys.exit('dilated convolution not supported')
        elif name == 'DEPTHWISE_CONV_2D':
            w = T[ins[1]]['shape']             # 1 H W C
            _, kh, kw, c = w
            if fint(fb, opt, 3, 1) != 1 and T[ins[0]]['shape'][3] != c:
                sys.exit('depth multiplier != 1 not supported')
            nin[0] = act(ins[0])
            nin[1] = add_weight(T[ins[1]]['f32'], [kh, kw, c])
            bias = T[ins[2]]['f32'] if len(ins) > 2 and ins[2] >= 0 else [0.0] * c
            nin[2] = add_weight(bias, [c])
            pad_same = fint(fb, opt, 0) == 0
            p[0:6] = [kh, kw, fint(fb, opt, 2, 1), fint(fb, opt, 1, 1),
                      int(pad_same), fbyte(fb, opt, 4)]
            chk_act(p[5], name)
            if fint(fb, opt, 5, 1) != 1 or fint(fb, opt, 6, 1) != 1:
                sys.exit('dilated depthwise convolution not supported')
        elif name == 'FULLY_CONNECTED':
            w = T[ins[1]]['shape']             # out, in
            nin[0] = act(ins[0])
            nin[1] = add_weight(T[ins[1]]['f32'], w)
            bias = T[ins[2]]['f32'] if len(ins) > 2 and ins[2] >= 0 else [0.0] * w[0]
            nin[2] = add_weight(bias, [w[0]])
            p[0] = w[1]
            p[1] = w[0]
            p[5] = fbyte(fb, opt, 0)
            chk_act(p[5], name)
        elif name == 'ADD':
            for k in range(2):
                nin[k] = add_weight(T[ins[k]]['f32'], T[ins[k]]['shape']) \
                    if is_const(ins[k]) else act(ins[k])
            p[5] = fbyte(fb, opt, 0) if opt else 0
            chk_act(p[5], name)
        elif name == 'PRELU':
            nin[0] = act(ins[0])
            alpha = T[ins[1]]['f32']
            nin[1] = add_weight(alpha, [len(alpha)])
            c = T[ins[0]]['shape'][-1]
            if len(alpha) != c:
                sys.exit('PRELU: per channel alpha expected (%d vs %d)' % (len(alpha), c))
        elif name in ('MAX_POOL_2D', 'AVERAGE_POOL_2D'):
            nin[0] = act(ins[0])
            p[0:6] = [fint(fb, opt, 4, 1), fint(fb, opt, 3, 1), fint(fb, opt, 2, 1),
                      fint(fb, opt, 1, 1), int(fint(fb, opt, 0) == 0), fbyte(fb, opt, 5)]
            chk_act(p[5], name)
        elif name == 'PAD':
            nin[0] = act(ins[0])
            pads = const_f32(ins[1])           # [rank][2] int32
            rank = len(T[ins[0]]['shape'])
            pads = [0, 0] * (4 - rank) + [int(v) for v in pads]
            p[0:8] = pads
        elif name == 'RESIZE_BILINEAR':
            nin[0] = act(ins[0])
            p[0] = fbyte(fb, opt, 2) if opt else 0   # align corners
            p[1] = fbyte(fb, opt, 3) if opt else 0   # half pixel centers
        elif name in ('RESHAPE', 'LOGISTIC', 'RELU', 'RELU6'):
            nin[0] = act(ins[0])
        elif name == 'CONCATENATION':
            for k, i in enumerate(ins):
                if k >= 4:
                    sys.exit('CONCATENATION of more than 4 tensors')
                nin[k] = act(i)
            rank = len(T[outs[0]]['shape'])
            axis = fint(fb, opt, 0)
            if axis < 0:
                axis += rank
            p[0] = axis + (4 - rank)
            p[1] = len(ins)
            p[5] = fbyte(fb, opt, 1)
            chk_act(p[5], name)
        elif name == 'MEAN':
            nin[0] = act(ins[0])
            axes = sorted(int(v) for v in const_f32(ins[1]))
            if axes != [1, 2] or len(T[ins[0]]['shape']) != 4:
                sys.exit('MEAN over axes %s not supported' % axes)
        out = act(outs[0])
        nops.append((NN[name], nin, out, p))

    # arena: first and last use of every activation, then first fit
    first, last = {}, {}
    for k, (_, nin, out, _) in enumerate(nops):
        for t in nin + [out]:
            if t >= 0 and out_tensors[t]['kind'] == 0:
                first.setdefault(t, k)
                last[t] = k
    # model inputs stay intact for the whole run (a network can be run again
    # on the same input), outputs until the caller reads them
    for i in sg_in:
        first[act(i)] = -1
        last[act(i)] = len(nops)
    for i in sg_out:
        last[act(i)] = len(nops)
    placed = []        # (start, end, first, last)
    arena = 0
    for t in sorted(first, key=lambda t: -out_tensors[t]['bytes']):
        size = (out_tensors[t]['bytes'] + 63) & ~63
        busy = sorted((s, e) for s, e, f, l in placed
                      if not (l < first[t] or f > last[t]))
        off = 0
        for s, e in busy:
            if off + size <= s:
                break
            off = max(off, e)
        out_tensors[t]['off'] = off
        placed.append((off, off + size, first[t], last[t]))
        arena = max(arena, off + size)

    with open(sys.argv[2], 'wb') as f:
        ins_ = [act(i) for i in sg_in]
        outs_ = [act(i) for i in sg_out]
        f.write(b'NETRANN1')
        f.write(struct.pack('<7I', 1, len(out_tensors), len(nops), len(ins_), len(outs_),
                            arena, len(weights)))
        f.write(struct.pack('<%dI' % len(ins_), *ins_))
        f.write(struct.pack('<%dI' % len(outs_), *outs_))
        for t in out_tensors:
            f.write(struct.pack('<4i3I', *t['shape'], t['kind'], t['off'], t['bytes']))
        for typ, nin, out, p in nops:
            f.write(struct.pack('<I4ii12i', typ, *nin, out, *p))
        pos = f.tell()
        f.write(b'\0' * ((64 - pos % 64) % 64))
        f.write(weights)

    print('%s: %d ops, %d tensors, arena %.2f MB, weights %.2f MB' %
          (sys.argv[2], len(nops), len(out_tensors), arena / 1048576.0,
           len(weights) / 1048576.0))
    for i in sg_in:
        print('  input  %s %s' % (T[i]['name'], T[i]['shape']))
    for i in sg_out:
        print('  output %s %s' % (T[i]['name'], T[i]['shape']))


if __name__ == '__main__':
    main()
